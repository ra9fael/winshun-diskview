// First-version history contract tests.
//
// These tests describe the persistent scan -> compare -> pending-delete flow
// through the public data contracts, independently of QML presentation.

#include "DiffSession.h"
#include "PendingDeleteQueue.h"
#include "SnapshotStore.h"

#include "ScanTree.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QUuid>

#include <algorithm>
#include <cstdio>

namespace {

int g_failures = 0;

void check(bool condition, const char* what)
{
    if (condition) {
        std::printf("  ok   %s\n", what);
        return;
    }
    std::printf("  FAIL %s\n", what);
    ++g_failures;
}

struct TreeBuilder {
    FlatTree tree;

    int add(const QString& name, int parent, qint64 size, bool directory)
    {
        tree.names.append(name);
        tree.parents.append(parent);
        tree.sizes.append(size);
        tree.allocs.append(size);
        tree.modified.append(1'700'000'000u + static_cast<quint32>(tree.names.size()));
        tree.attributes.append(directory ? 0x10u : 0x20u);
        tree.fileCounts.append(directory ? 1u : 0u);
        tree.dirCounts.append(0u);
        tree.flags.append(directory ? 1u : 0u);
        return tree.names.size() - 1;
    }
};

SnapshotWriteInfo metadata(const QString& root, qint64 scannedAt, quint64 total,
                           quint64 files, quint64 dirs)
{
    SnapshotWriteInfo info;
    info.root = root;
    info.scannedAt = scannedAt;
    info.totalSize = total;
    info.fileCount = files;
    info.dirCount = dirs;
    info.skippedPaths = {root + QStringLiteral("System Volume Information")};
    info.fastScan = true;
    return info;
}

FlatTree oldTree()
{
    TreeBuilder b;
    const int root = b.add(QStringLiteral("C:\\"), -1, 1110, true);
    const int growing = b.add(QStringLiteral("growing"), root, 600, true);
    b.add(QStringLiteral("nested.bin"), growing, 600, false);
    const int shrinking = b.add(QStringLiteral("shrinking"), root, 400, true);
    b.add(QStringLiteral("cache.dat"), shrinking, 400, false);
    b.add(QStringLiteral("removed.txt"), root, 100, false);
    b.add(QStringLiteral("same.txt"), root, 10, false);
    return std::move(b.tree);
}

FlatTree newTree()
{
    TreeBuilder b;
    const int root = b.add(QStringLiteral("C:\\"), -1, 1260, true);
    const int growing = b.add(QStringLiteral("growing"), root, 900, true);
    b.add(QStringLiteral("nested.bin"), growing, 900, false);
    const int shrinking = b.add(QStringLiteral("shrinking"), root, 100, true);
    b.add(QStringLiteral("cache.dat"), shrinking, 100, false);
    b.add(QStringLiteral("added.txt"), root, 250, false);
    b.add(QStringLiteral("same.txt"), root, 10, false);
    return std::move(b.tree);
}

QString saveSnapshot(SnapshotStore& store, const FlatTree& tree, const SnapshotWriteInfo& info)
{
    QString error;
    const QString path = store.save(tree, info, &error);
    check(!path.isEmpty(), "a snapshot is written");
    check(error.isEmpty(), "a successful snapshot write has no error");
    return path;
}

void testSnapshotRoundTrip()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-roundtrip-XXXXXX")));
    check(dir.isValid(), "the snapshot test directory is usable");
    if (!dir.isValid()) return;

    SnapshotStore store(dir.path());
    const QString root = QStringLiteral("C:\\工作\\项目");
    const QString path = saveSnapshot(store, oldTree(), metadata(root, 100, 1110, 4, 2));

    SnapshotInfo info;
    QString error;
    check(store.readInfo(path, &info, &error), "a snapshot summary can be read after writing");
    check(error.isEmpty(), "reading a snapshot summary has no error");
    check(info.root == root, "the Unicode scan root survives the round trip");
    check(info.totalSize == 1110 && info.fileCount == 4 && info.dirCount == 2,
          "snapshot totals survive the round trip");
    check(info.skippedPaths.size() == 1 && info.fastScan,
          "snapshot scan metadata survives the round trip");

    auto reader = store.open(path, &error);
    check(reader != nullptr && error.isEmpty(), "a snapshot can be reopened as a reader");
    if (!reader) return;

    const QVector<SnapshotEntry> children = reader->children(1, &error);
    check(error.isEmpty(), "reading snapshot children has no error");
    check(children.size() == 4, "the reader returns only the root's direct children");
    check(std::any_of(children.cbegin(), children.cend(), [](const SnapshotEntry& entry) {
              return entry.name == QStringLiteral("growing") && entry.isDirectory;
          }), "directory entries retain their type");
    check(std::any_of(children.cbegin(), children.cend(), [](const SnapshotEntry& entry) {
              return entry.name == QStringLiteral("same.txt") && entry.size == 10;
           }), "file entries retain their logical size");

    FlatTree restored;
    SnapshotInfo restoredInfo;
    check(store.load(path, &restored, &restoredInfo, &error),
          "a snapshot can be restored as a display tree");
    check(error.isEmpty() && restoredInfo.root == root && restored.count() == 7,
          "restored tree keeps its metadata and every entry");
    if (!restored.isEmpty()) {
        check(restored.names.at(0) == QStringLiteral("C:\\")
                  && restored.parents.at(1) == 0
                  && restored.sizes.at(2) == 600,
              "restored tree keeps names, hierarchy and logical sizes");
        check(restored.fileCounts.at(0) == 4 && restored.dirCounts.at(0) == 2,
              "restored tree rebuilds directory totals");
    }

    FlatTree cancelled;
    check(!store.load(path, &cancelled, nullptr, &error, [] { return true; }),
          "a cancelled snapshot restore stops before materializing the tree");
    check(cancelled.isEmpty() && error == QStringLiteral("snapshot loading cancelled"),
          "a cancelled restore leaves no partial tree allocated in the caller");

    FlatTree limited;
    qint64 actualEntries = 0;
    check(!store.load(path, &limited, nullptr, &error, {}, 1, &actualEntries),
          "a snapshot above the display limit is not materialized");
    check(limited.isEmpty() && actualEntries == 7
              && error.contains(QStringLiteral("display limit")),
          "the restore limit reports the entry count without allocating the tree");
}

void testSnapshotListAndCorruption()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-list-XXXXXX")));
    check(dir.isValid(), "the snapshot list directory is usable");
    if (!dir.isValid()) return;

    SnapshotStore store(dir.path());
    const QString root = QStringLiteral("D:\\");
    const QString first = saveSnapshot(store, oldTree(), metadata(root, 100, 1110, 4, 2));
    const QString second = saveSnapshot(store, newTree(), metadata(root, 200, 1260, 4, 2));
    check(first != second, "two scans get distinct snapshot paths");

    QString error;
    const QVector<SnapshotInfo> listed = store.list(&error);
    check(error.isEmpty(), "listing snapshots has no error");
    check(listed.size() == 2, "the snapshot list contains both scans");
    check(listed.size() == 2 && listed[0].scannedAt != listed[1].scannedAt,
          "the snapshot list preserves distinct scan times");

    const QString broken = QDir(dir.path()).filePath(QStringLiteral("broken.db"));
    QFile file(broken);
    check(file.open(QIODevice::WriteOnly), "a corrupt snapshot fixture can be written");
    file.write("not a sqlite database");
    file.close();
    SnapshotInfo ignored;
    check(!store.readInfo(broken, &ignored, &error),
          "a corrupt snapshot is rejected instead of looking empty");
    check(!error.isEmpty(), "a corrupt snapshot reports an error");
}

void testDiffClassifiesAndLoadsLazily()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-diff-XXXXXX")));
    check(dir.isValid(), "the diff directory is usable");
    if (!dir.isValid()) return;

    SnapshotStore store(dir.path());
    const QString root = QStringLiteral("D:\\数据");
    const QString oldPath = saveSnapshot(store, oldTree(), metadata(root, 100, 1110, 4, 2));
    const QString newPath = saveSnapshot(store, newTree(), metadata(root, 200, 1260, 4, 2));

    DiffSession diff;
    QString error;
    check(diff.open(oldPath, newPath, &error), "a pair of matching roots opens for comparison");
    check(error.isEmpty(), "opening a comparison has no error");

    const QVector<DiffNode> top = diff.children(QString(), {}, &error);
    check(error.isEmpty(), "reading comparison children has no error");
    check(top.size() == 5, "the comparison returns only direct top-level entries");
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("growing") && node.kind == DiffKind::Grew
                     && node.delta == 300 && node.hasChildren;
          }), "a larger directory is classified as grew");
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("shrinking") && node.kind == DiffKind::Shrank
                     && node.delta == -300;
          }), "a smaller directory is classified as shrank");
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("removed.txt") && node.kind == DiffKind::Removed
                     && node.oldSize == 100 && node.newSize == 0;
          }), "an old-only file is classified as removed");
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("added.txt") && node.kind == DiffKind::Added
                     && node.oldSize == 0 && node.newSize == 250;
          }), "a new-only file is classified as added");
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("same.txt") && node.kind == DiffKind::Unchanged;
          }), "an equal file is classified as unchanged");

    const QVector<DiffNode> nested = diff.children(QStringLiteral("growing"), {}, &error);
    check(error.isEmpty() && nested.size() == 1,
          "a directory's children are loaded only when that directory is opened");
    check(nested.first().name == QStringLiteral("nested.bin") && nested.first().delta == 300,
          "the lazily loaded child carries its own change");

    DiffQuery grew;
    grew.kinds = {DiffKind::Grew};
    grew.sort = DiffSort::DeltaDescending;
    const QVector<DiffNode> filtered = diff.children(QString(), grew, &error);
    check(error.isEmpty(), "filtered comparison children have no error");
    check(!filtered.isEmpty()
              && std::all_of(filtered.cbegin(), filtered.cend(), [](const DiffNode& node) {
                     return node.kind == DiffKind::Grew;
                  }), "comparison filtering keeps only the requested change kind");

    DiffQuery sizeAndName;
    sizeAndName.kinds = {DiffKind::Added, DiffKind::Removed, DiffKind::Grew, DiffKind::Shrank};
    sizeAndName.minimumDelta = 275;
    sizeAndName.nameMatch = QRegularExpression(QStringLiteral("^(growing|shrinking)$"));
    const DiffPage matchingPage = diff.childrenPage({}, sizeAndName, 0, 200, &error);
    check(error.isEmpty() && matchingPage.totalCount == 2 && matchingPage.rows.size() == 2,
          "size and name regular-expression filters apply before paging and totals");
    sizeAndName.nameExclude = QRegularExpression(QStringLiteral("shrinking"));
    const DiffPage excludingPage = diff.childrenPage({}, sizeAndName, 0, 200, &error);
    check(error.isEmpty() && excludingPage.totalCount == 1
              && std::any_of(excludingPage.rows.cbegin(), excludingPage.rows.cend(), [](const DiffNode& node) {
                     return node.name == QStringLiteral("growing") && node.kind == DiffKind::Grew;
                 }),
          "name exclusion regular expressions filter the matching change count");
    sizeAndName.nameMatch = QRegularExpression(QStringLiteral("["));
    check(diff.childrenPage({}, sizeAndName, 0, 200, &error).rows.isEmpty() && !error.isEmpty(),
          "an invalid name regular expression reports a comparison error");

    const QVector<DiffNode> searched = diff.search(QStringLiteral("added"), {}, &error);
    check(error.isEmpty() && searched.size() == 1 && searched.first().name == QStringLiteral("added.txt"),
          "comparison search finds a matching path");
}

void testDiffKeepsUnchangedDirectoriesWithChangedChildren()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-tree-XXXXXX")));
    check(dir.isValid(), "the unchanged-directory comparison directory is usable");
    if (!dir.isValid()) return;

    TreeBuilder oldBuilder;
    TreeBuilder newBuilder;
    const int oldRoot = oldBuilder.add(QStringLiteral("D:\\"), -1, 100, true);
    const int newRoot = newBuilder.add(QStringLiteral("D:\\"), -1, 100, true);
    const int oldFolder = oldBuilder.add(QStringLiteral("folder"), oldRoot, 50, true);
    const int newFolder = newBuilder.add(QStringLiteral("folder"), newRoot, 50, true);
    oldBuilder.add(QStringLiteral("before.bin"), oldFolder, 50, false);
    newBuilder.add(QStringLiteral("after.bin"), newFolder, 50, false);

    SnapshotStore store(dir.path());
    const QString oldPath = saveSnapshot(store, oldBuilder.tree,
        metadata(QStringLiteral("D:\\"), 100, 100, 1, 1));
    const QString newPath = saveSnapshot(store, newBuilder.tree,
        metadata(QStringLiteral("D:\\"), 200, 100, 1, 1));
    DiffSession diff;
    QString error;
    check(diff.open(oldPath, newPath, &error), "snapshots for unchanged-directory testing open");
    const QVector<DiffNode> top = diff.children({}, {}, &error);
    check(std::any_of(top.cbegin(), top.cend(), [](const DiffNode& node) {
              return node.name == QStringLiteral("folder") && node.kind == DiffKind::Unchanged
                  && node.hasChildren;
          }), "an unchanged directory remains available as a tree parent");
    const QVector<DiffNode> nested = diff.children(QStringLiteral("folder"), {}, &error);
    check(error.isEmpty() && nested.size() == 2,
          "the unchanged directory can be expanded to show its changed children");
    const DiffPage page = diff.childrenPage({}, {}, 0, 200, &error);
    check(error.isEmpty() && page.rowCount == 1 && page.totalCount == 0
              && page.rows.size() == 1 && page.rows.first().kind == DiffKind::Unchanged,
          "paged comparison retains expandable unchanged directories outside change totals");
}

void testDiffAddsChildIndexToLegacySnapshots()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-index-XXXXXX")));
    check(dir.isValid(), "the legacy snapshot index directory is usable");
    if (!dir.isValid()) return;
    SnapshotStore store(dir.path());
    const QString path = saveSnapshot(store, oldTree(), metadata(QStringLiteral("D:\\"), 100, 1110, 4, 2));

    const QString connection = QStringLiteral("history_index_%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        database.setDatabaseName(path);
        check(database.open(), "the legacy snapshot opens for index fixture setup");
        QSqlQuery query(database);
        check(query.exec(QStringLiteral("DROP INDEX entries_parent_id")),
              "the fixture uses the pre-index snapshot schema");
        database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    DiffSession diff;
    QString error;
    check(diff.open(path, path, &error), "comparison opens a legacy snapshot without its child index");
    check(error.isEmpty(), "index upgrade does not report an error");

    const QString verifyConnection = QStringLiteral("history_verify_index_%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), verifyConnection);
        database.setDatabaseName(path);
        check(database.open(), "the upgraded snapshot can be inspected");
        QSqlQuery query(database);
        bool found = false;
        if (query.exec(QStringLiteral("PRAGMA index_list(entries)"))) {
            while (query.next())
                found = found || query.value(1).toString() == QStringLiteral("entries_parent_id");
        }
        check(found, "comparison adds the indexed parent lookup to legacy snapshots");
        database.close();
    }
    QSqlDatabase::removeDatabase(verifyConnection);
}

void testDiffRejectsDifferentRoots()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-roots-XXXXXX")));
    check(dir.isValid(), "the root mismatch directory is usable");
    if (!dir.isValid()) return;

    SnapshotStore store(dir.path());
    const QString oldPath = saveSnapshot(store, oldTree(), metadata(QStringLiteral("C:\\"), 100, 1110, 4, 2));
    const QString newPath = saveSnapshot(store, newTree(), metadata(QStringLiteral("D:\\"), 200, 1260, 4, 2));
    DiffSession diff;
    QString error;
    check(!diff.open(oldPath, newPath, &error), "different scan roots are rejected");
    check(!error.isEmpty(), "a root mismatch reports a useful error");
}

void testDiffAllowsDifferentDirectoriesOnSameDrive()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-volume-XXXXXX")));
    check(dir.isValid(), "the same-drive comparison directory is usable");
    if (!dir.isValid()) return;
    SnapshotStore store(dir.path());
    const QString oldPath = saveSnapshot(store, oldTree(), metadata(QStringLiteral("D:\\old"), 100, 1110, 4, 2));
    const QString newPath = saveSnapshot(store, newTree(), metadata(QStringLiteral("d:\\new"), 200, 1260, 4, 2));
    DiffSession diff;
    QString error;
    check(diff.open(oldPath, newPath, &error), "snapshots from different directories on one drive can be compared");
    check(error.isEmpty(), "same-drive comparison has no root mismatch error");
}

void testPagedDiffUsesExternalResults()
{
    QTemporaryDir dir(QDir::current().filePath(QStringLiteral("dv-history-pages-XXXXXX")));
    check(dir.isValid(), "the paged diff directory is usable");
    if (!dir.isValid()) return;
    SnapshotStore store(dir.path());
    TreeBuilder oldBuilder;
    TreeBuilder newBuilder;
    const int oldRoot = oldBuilder.add(QStringLiteral("D:\\"), -1, 0, true);
    const int newRoot = newBuilder.add(QStringLiteral("D:\\"), -1, 0, true);
    constexpr int entryCount = 20000;
    for (int index = 0; index < entryCount; ++index) {
        const QString name = QStringLiteral("file-%1.bin").arg(index, 5, 10, QLatin1Char('0'));
        oldBuilder.add(name, oldRoot, index, false);
        newBuilder.add(name, newRoot, index + 1, false);
    }
    const QString oldPath = saveSnapshot(store, oldBuilder.tree,
                                         metadata(QStringLiteral("D:\\"), 100, 0, entryCount, 0));
    const QString newPath = saveSnapshot(store, newBuilder.tree,
                                         metadata(QStringLiteral("D:\\"), 200, 0, entryCount, 0));
    DiffSession diff;
    QString error;
    check(diff.open(oldPath, newPath, &error), "large snapshots open for paged comparison");
    const DiffQuery changed {{DiffKind::Grew, DiffKind::Shrank, DiffKind::Added, DiffKind::Removed}};
    const DiffPage first = diff.childrenPage({}, changed, 0, 200, &error);
    check(error.isEmpty() && first.rows.size() == 200 && first.totalCount == entryCount,
          "the first page contains only its requested rows and reports the full count");
    check(first.grew == entryCount && first.removed == 0,
          "paged comparison aggregates change kinds across all results");
    const DiffPage last = diff.childrenPage({}, changed, entryCount - 25, 200, &error);
    check(error.isEmpty() && last.rows.size() == 25 && last.totalCount == entryCount,
          "the final page returns the remaining rows");
    check(!last.rows.isEmpty() && last.rows.first().path == QStringLiteral("file-19975.bin"),
          "paged comparison preserves deterministic sort order");
    const DiffPage search = diff.searchPage(QStringLiteral("file-04"), changed, 0, 10, &error);
    check(error.isEmpty() && search.totalCount == 1000 && search.rows.size() == 10,
          "full-snapshot search returns an exact count and a bounded page");
    check(!search.rows.isEmpty() && search.rows.first().path == QStringLiteral("file-04000.bin"),
          "full-snapshot search pages results in deterministic order");
    const DiffPage cancelled = diff.searchPage(QStringLiteral("file"), changed, 0, 10, &error,
                                                [] { return true; });
    check(cancelled.rows.isEmpty() && error == QStringLiteral("snapshot loading cancelled"),
          "full-snapshot search stops when cancelled during streaming");
}

void testPendingDeleteQueue()
{
    PendingDeleteQueue queue;
    const PendingDeleteItem file {QStringLiteral("D:\\added.txt"), false, 250};
    const PendingDeleteItem folder {QStringLiteral("D:\\growing"), true, 900};
    check(queue.add(file), "a file can be added to the pending-delete queue");
    check(queue.add(folder), "a directory can be added to the pending-delete queue");
    check(!queue.add(file), "the same path is added only once");
    check(queue.totalBytes() == 1150, "the pending queue totals selected bytes");

    QStringList attempted;
    const DeleteBatchResult result = queue.execute([&attempted](const PendingDeleteItem& item) {
        attempted.push_back(item.path);
        if (item.path.endsWith(QStringLiteral("added.txt"))) {
            return DeleteOutcome::Success();
        }
        return DeleteOutcome::Failure(QStringLiteral("access denied"));
    });
    check(result.succeeded == 1 && result.failed == 1,
          "batch deletion reports successful and failed items separately");
    check(attempted.size() == 2, "batch deletion attempts every queued item");
    check(queue.items().size() == 1 && queue.items().first().path == folder.path,
          "failed items remain queued for retry");
    check(queue.totalBytes() == 900, "the queue total excludes completed items");
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    testSnapshotRoundTrip();
    testSnapshotListAndCorruption();
    testDiffClassifiesAndLoadsLazily();
    testDiffKeepsUnchangedDirectoriesWithChangedChildren();
    testDiffAddsChildIndexToLegacySnapshots();
    testDiffRejectsDifferentRoots();
    testDiffAllowsDifferentDirectoriesOnSameDrive();
    testPagedDiffUsesExternalResults();
    testPendingDeleteQueue();
    if (g_failures == 0) {
        std::printf("history tests: PASS\n");
        return 0;
    }
    std::printf("history tests: %d FAILURES\n", g_failures);
    return 1;
}
