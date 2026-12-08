#include "HistoryService.h"
#include "ScanTree.h"
#include "SnapshotStore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int failures = 0;

void check(bool condition, const char* message)
{
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", message);
    }
}

FlatTree tree(qint64 size)
{
    FlatTree result;
    result.names.append(QStringLiteral("D:\\"));
    result.parents.append(-1);
    result.sizes.append(size);
    result.allocs.append(size);
    result.modified.append(1);
    result.attributes.append(0x10);
    result.fileCounts.append(1);
    result.dirCounts.append(0);
    result.flags.append(1);
    result.names.append(QStringLiteral("file.txt"));
    result.parents.append(0);
    result.sizes.append(size);
    result.allocs.append(size);
    result.modified.append(1);
    result.attributes.append(0x20);
    result.fileCounts.append(1);
    result.dirCounts.append(0);
    result.flags.append(0);
    return result;
}

QString save(SnapshotStore& store, const FlatTree& value, qint64 stamp)
{
    SnapshotWriteInfo info;
    info.root = QStringLiteral("D:\\");
    info.scannedAt = stamp;
    info.totalSize = value.sizes.first();
    info.fileCount = 1;
    QString error;
    const QString path = store.save(value, info, &error);
    check(!path.isEmpty() && error.isEmpty(), "service fixture snapshot is written");
    return path;
}

void testService()
{
    QTemporaryDir data;
    check(data.isValid(), "service data directory is available");
    if (!data.isValid()) return;
    qputenv("WS_DATA_DIR", data.path().toUtf8());
    SnapshotStore store(QDir(data.path()).filePath(QStringLiteral("snapshots")));
    const QString oldPath = save(store, tree(10), 1);
    const QString newPath = save(store, tree(20), 2);

    HistoryService service(QDir(data.path()).filePath(QStringLiteral("snapshots")));
    check(service.snapshots().size() == 2, "service lists snapshots newest first");
    check(service.refresh() && service.snapshots().size() == 2,
          "refresh keeps snapshots from the configured data directory");
    service.setBaseline(oldPath);
    service.setCurrent(newPath);
    check(service.compare(), "service opens the selected comparison");
    check(service.diffRows().size() == 1, "service exposes matching changed rows");
    if (service.diffRows().size() == 1)
        check(service.diffRows().first().toMap().value(QStringLiteral("kind")) == QStringLiteral("grew"),
              "service exposes the change kind");

    const QString file = QDir(data.path()).filePath(QStringLiteral("remove.txt"));
    QFile create(file);
    check(create.open(QIODevice::WriteOnly), "pending delete fixture can be created");
    create.close();
    check(service.addPendingDelete(file, false, 4), "service adds a pending delete");
    check(!service.addPendingDelete(file, false, 4), "service deduplicates pending deletes");
    check(service.executePendingDeletes(), "service executes pending deletes");
    check(service.pendingDeletes().isEmpty() && !QFileInfo::exists(file),
          "successful deletion leaves no pending item");
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    testService();
    if (failures == 0) {
        std::printf("history service tests: PASS\n");
        return 0;
    }
    std::printf("history service tests: %d FAILURES\n", failures);
    return 1;
}
