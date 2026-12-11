#include "DiffSession.h"

#include <algorithm>
#include <QHash>
#include <QTemporaryDir>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QSqlRecord>
#include <QUuid>

namespace {

bool containsKind(const QVector<DiffKind>& kinds, DiffKind kind)
{
    return kinds.isEmpty() || std::find(kinds.cbegin(), kinds.cend(), kind) != kinds.cend();
}

const SnapshotEntry* findByName(const QVector<SnapshotEntry>& entries, const QString& name)
{
    for (const SnapshotEntry& entry : entries) {
        if (QString::compare(entry.name, name, Qt::CaseInsensitive) == 0) return &entry;
    }
    return nullptr;
}

bool matchesFilters(const DiffNode& node, const DiffQuery& query)
{
    const quint64 magnitude = node.delta < 0
        ? static_cast<quint64>(-(node.delta + 1)) + 1
        : static_cast<quint64>(node.delta);
    if (magnitude < static_cast<quint64>(std::max<qint64>(0, query.minimumDelta))) return false;
    if (query.maximumDelta >= 0 && magnitude > static_cast<quint64>(query.maximumDelta)) return false;
    if (!query.nameMatch.pattern().isEmpty() && !query.nameMatch.match(node.name).hasMatch()) return false;
    if (!query.nameExclude.pattern().isEmpty() && query.nameExclude.match(node.name).hasMatch()) return false;
    return true;
}

QString queryCacheKey(const DiffQuery& query)
{
    QStringList kindKeys;
    for (DiffKind kind : query.kinds) kindKeys.append(QString::number(static_cast<int>(kind)));
    kindKeys.sort();
    return query.text.toCaseFolded() + QLatin1Char('\n') + kindKeys.join(',')
        + QLatin1Char('\n') + QString::number(static_cast<int>(query.sort))
        + QLatin1Char('\n') + QString::number(query.minimumDelta)
        + QLatin1Char('\n') + QString::number(query.maximumDelta)
        + QLatin1Char('\n') + query.nameMatch.pattern() + QLatin1Char('\n')
        + query.nameExclude.pattern();
}

bool filterChangeRows(QSqlDatabase database, const DiffQuery& query, bool keepUnchanged,
                      QString* error, const std::function<bool()>& cancelled = {})
{
    if (query.minimumDelta <= 0 && query.maximumDelta < 0
        && query.nameMatch.pattern().isEmpty() && query.nameExclude.pattern().isEmpty())
        return true;

    if ((!query.nameMatch.pattern().isEmpty() && !query.nameMatch.isValid())
        || (!query.nameExclude.pattern().isEmpty() && !query.nameExclude.isValid())) {
        if (error) *error = QStringLiteral("invalid name regular expression");
        return false;
    }

    QSqlQuery rows(database);
    const QString select = QStringLiteral(
        "SELECT path,name,dir,old_size,new_size,kind,old_mtime,new_mtime,children,sort_name FROM changes");
    if (!rows.exec(select)) {
        if (error) *error = rows.lastError().text();
        return false;
    }
    QSqlQuery setup(database);
    if (!setup.exec(QStringLiteral("DROP TABLE IF EXISTS filtered_changes"))
        || !setup.exec(QStringLiteral("DROP TABLE IF EXISTS matched_changes"))
        || !setup.exec(QStringLiteral("CREATE TABLE filtered_changes AS SELECT * FROM changes WHERE 0"))
        || !setup.exec(QStringLiteral("CREATE TABLE matched_changes (path TEXT PRIMARY KEY)"))) {
        if (error) *error = QStringLiteral("cannot prepare filtered comparison results");
        return false;
    }
    QSqlQuery keep(database);
    keep.prepare(QStringLiteral("INSERT INTO filtered_changes VALUES (?,?,?,?,?,?,?,?,?,?)"));
    QSqlQuery matched(database);
    matched.prepare(QStringLiteral("INSERT INTO matched_changes VALUES (?)"));
    while (rows.next()) {
        if (cancelled && cancelled()) {
            if (error) *error = QStringLiteral("comparison cancelled");
            return false;
        }
        const QString name = rows.value(1).toString();
        const quint64 oldSize = rows.value(3).toULongLong();
        const quint64 newSize = rows.value(4).toULongLong();
        const qint64 delta = static_cast<qint64>(newSize) - static_cast<qint64>(oldSize);
        const DiffKind kind = static_cast<DiffKind>(rows.value(5).toInt());
        const DiffNode node {rows.value(0).toString(), name, rows.value(2).toBool(), oldSize,
                             newSize, delta, kind};
        const bool matches = matchesFilters(node, query);
        const bool contextDirectory = keepUnchanged && rows.value(2).toBool()
            && rows.value(8).toBool();
        if (!matches && !contextDirectory) continue;
        for (int column = 0; column < 10; ++column)
            keep.bindValue(column, rows.value(column));
        if (!keep.exec()) {
            if (error) *error = keep.lastError().text();
            return false;
        }
        keep.finish();
        if (matches && kind != DiffKind::Unchanged) {
            matched.bindValue(0, node.path);
            if (!matched.exec()) {
                if (error) *error = matched.lastError().text();
                return false;
            }
            matched.finish();
        }
    }
    rows.finish();
    QSqlQuery replace(database);
    if (!replace.exec(QStringLiteral("DROP TABLE changes"))
        || !replace.exec(QStringLiteral("ALTER TABLE filtered_changes RENAME TO changes"))) {
        if (error) *error = replace.lastError().text();
        return false;
    }
    return true;
}

} // namespace

QString DiffSession::normalizeRoot(QString root)
{
    root.replace('/', '\\');
    if (root.size() >= 2 && root.at(1) == QLatin1Char(':'))
        return root.left(2).toCaseFolded();
    if (root.startsWith(QStringLiteral("\\\\"))) {
        const QStringList parts = root.mid(2).split('\\', Qt::SkipEmptyParts);
        if (parts.size() >= 2)
            return QStringLiteral("\\\\%1\\%2").arg(parts.at(0), parts.at(1)).toCaseFolded();
    }
    while (root.size() > 1 && root.endsWith('\\')) root.chop(1);
    return root.toCaseFolded();
}

QString DiffSession::normalizePath(QString path)
{
    path.replace('\\', '/');
    while (path.startsWith('/')) path.remove(0, 1);
    while (path.endsWith('/')) path.chop(1);
    return path;
}

QString DiffSession::childPath(const QString& parent, const QString& name)
{
    return parent.isEmpty() ? name : parent + QStringLiteral("/") + name;
}

bool DiffSession::open(const QString& oldPath, const QString& newPath, QString* error)
{
    close();
    SnapshotStore store {QString()};
    if (!store.readInfo(oldPath, &m_oldInfo, error)) return false;
    if (!store.readInfo(newPath, &m_newInfo, error)) return false;
    if (normalizeRoot(m_oldInfo.root) != normalizeRoot(m_newInfo.root)) {
        if (error) *error = QStringLiteral("snapshot roots do not match");
        return false;
    }
    if (!store.ensureChildIndex(oldPath, error)
        || !store.ensureChildIndex(newPath, error)) {
        m_oldInfo = {};
        m_newInfo = {};
        return false;
    }
    m_old = store.open(oldPath, error);
    if (!m_old) return false;
    m_new = store.open(newPath, error);
    if (!m_new) {
        close();
        return false;
    }
    if (error) error->clear();
    return true;
}

void DiffSession::close()
{
    closePageWorkspace();
    m_old.reset();
    m_new.reset();
    m_oldInfo = {};
    m_newInfo = {};
}

void DiffSession::closePageWorkspace() const
{
    if (m_pageDatabase.isValid()) m_pageDatabase.close();
    m_pageDatabase = {};
    if (!m_pageConnection.isEmpty() && QSqlDatabase::contains(m_pageConnection))
        QSqlDatabase::removeDatabase(m_pageConnection);
    m_pageConnection.clear();
    m_pageCacheKey.clear();
    m_pageTemporary.reset();
}

DiffKind DiffSession::classify(quint64 oldSize, quint64 newSize, bool oldExists, bool newExists)
{
    if (!oldExists && newExists) return DiffKind::Added;
    if (oldExists && !newExists) return DiffKind::Removed;
    if (oldSize < newSize) return DiffKind::Grew;
    if (oldSize > newSize) return DiffKind::Shrank;
    return DiffKind::Unchanged;
}

DiffNode DiffSession::makeNode(const QString& path, const QString& name,
                               const SnapshotEntry* oldEntry, const SnapshotEntry* newEntry)
{
    DiffNode node;
    node.path = path;
    node.name = name;
    node.isDirectory = (newEntry ? newEntry : oldEntry)->isDirectory;
    node.oldSize = oldEntry ? oldEntry->size : 0;
    node.newSize = newEntry ? newEntry->size : 0;
    node.delta = static_cast<qint64>(node.newSize) - static_cast<qint64>(node.oldSize);
    node.kind = classify(node.oldSize, node.newSize, oldEntry != nullptr, newEntry != nullptr);
    node.oldModified = oldEntry ? oldEntry->modified : 0;
    node.newModified = newEntry ? newEntry->modified : 0;
    node.hasChildren = node.isDirectory && ((oldEntry && oldEntry->hasChildren)
                                             || (newEntry && newEntry->hasChildren));
    return node;
}

bool DiffSession::matches(const DiffNode& node, const DiffQuery& query)
{
    if (!containsKind(query.kinds, node.kind)) return false;
    if (!query.text.isEmpty()
        && !node.path.contains(query.text, Qt::CaseInsensitive)
        && !node.name.contains(query.text, Qt::CaseInsensitive)) return false;
    return matchesFilters(node, query);
}

void DiffSession::sortNodes(QVector<DiffNode>& nodes, DiffSort sort)
{
    std::stable_sort(nodes.begin(), nodes.end(), [sort](const DiffNode& left, const DiffNode& right) {
        if (sort == DiffSort::NameAscending) {
            return QString::compare(left.name, right.name, Qt::CaseInsensitive) < 0;
        }
        if (sort == DiffSort::SizeDescending) {
            if (left.newSize != right.newSize) return left.newSize > right.newSize;
        } else if (left.delta != right.delta) {
            return left.delta > right.delta;
        }
        return QString::compare(left.name, right.name, Qt::CaseInsensitive) < 0;
    });
}

qint64 DiffSession::findDirectory(const SnapshotReader& reader, const QString& path,
                                  QString* error, const std::function<bool()>& cancelled) const
{
    qint64 parentId = 1;
    const QString normalized = normalizePath(path);
    if (normalized.isEmpty()) return parentId;
    for (const QString& part : normalized.split('/', Qt::SkipEmptyParts)) {
        qint64 childId = -1;
        bool found = false;
        const bool ok = reader.forEachChild(parentId, [&](const SnapshotEntry& entry) {
            if (QString::compare(entry.name, part, Qt::CaseInsensitive) != 0) return true;
            found = entry.isDirectory;
            childId = entry.id;
            return false;
        }, error, cancelled);
        if (!ok) return -1;
        if (!found) {
            if (error) *error = QStringLiteral("comparison directory was not found: %1").arg(path);
            return -1;
        }
        parentId = childId;
    }
    return parentId;
}

QVector<DiffNode> DiffSession::compareEntries(const QVector<SnapshotEntry>& oldEntries,
                                              const QVector<SnapshotEntry>& newEntries,
                                              const QString& parentPath, const DiffQuery& query,
                                              QString* error, const std::function<bool()>& cancelled) const
{
    QHash<QString, const SnapshotEntry*> newByName;
    newByName.reserve(newEntries.size());
    for (const SnapshotEntry& entry : newEntries)
        newByName.insert(entry.name.toCaseFolded(), &entry);

    QHash<QString, bool> oldNames;
    oldNames.reserve(oldEntries.size());
    QVector<DiffNode> nodes;
    nodes.reserve(oldEntries.size() + newEntries.size());
    for (const SnapshotEntry& oldEntry : oldEntries) {
        if (cancelled && cancelled()) {
            if (error) *error = QStringLiteral("comparison cancelled");
            return {};
        }
        const QString nameKey = oldEntry.name.toCaseFolded();
        oldNames.insert(nameKey, true);
        const SnapshotEntry* newEntry = newByName.value(nameKey, nullptr);
        SnapshotEntry oldCopy = oldEntry;
        if (newEntry) {
            SnapshotEntry newCopy = *newEntry;
            DiffNode node = makeNode(childPath(parentPath, oldEntry.name), oldEntry.name,
                                     &oldCopy, &newCopy);
            if (matches(node, query) || (node.isDirectory && node.hasChildren
                                         && node.kind == DiffKind::Unchanged))
                nodes.append(std::move(node));
        } else {
            DiffNode node = makeNode(childPath(parentPath, oldEntry.name), oldEntry.name,
                                     &oldCopy, nullptr);
            if (matches(node, query)) nodes.append(std::move(node));
        }
    }
    for (const SnapshotEntry& newEntry : newEntries) {
        if (cancelled && cancelled()) {
            if (error) *error = QStringLiteral("comparison cancelled");
            return {};
        }
        if (oldNames.contains(newEntry.name.toCaseFolded())) continue;
        SnapshotEntry newCopy = newEntry;
        DiffNode node = makeNode(childPath(parentPath, newEntry.name), newEntry.name,
                                 nullptr, &newCopy);
        if (matches(node, query)) nodes.append(std::move(node));
    }
    sortNodes(nodes, query.sort);
    return nodes;
}

QVector<DiffNode> DiffSession::children(const QString& parentPath, const DiffQuery& query,
                                         QString* error, const std::function<bool()>& cancelled) const
{
    if (error) error->clear();
    if (!isOpen()) {
        if (error) *error = QStringLiteral("comparison is not open");
        return {};
    }
    const qint64 oldId = findDirectory(*m_old, parentPath, error, cancelled);
    if (oldId < 0 && !parentPath.isEmpty()) {
        if (error) error->clear();
    }
    const qint64 newId = findDirectory(*m_new, parentPath, error, cancelled);
    if (newId < 0 && !parentPath.isEmpty()) {
        if (error) error->clear();
    }
    const QVector<SnapshotEntry> oldEntries = oldId >= 0
        ? m_old->children(oldId, error, cancelled) : QVector<SnapshotEntry>{};
    if (error && !error->isEmpty()) return {};
    const QVector<SnapshotEntry> newEntries = newId >= 0
        ? m_new->children(newId, error, cancelled) : QVector<SnapshotEntry>{};
    if (error && !error->isEmpty()) return {};
    return compareEntries(oldEntries, newEntries, normalizePath(parentPath), query, error, cancelled);
}

DiffPage DiffSession::childrenPage(const QString& parentPath, const DiffQuery& query,
                                   qint64 offset, int limit, QString* error,
                                   const std::function<bool()>& cancelled) const
{
    DiffPage page;
    if (error) error->clear();
    if (!isOpen() || limit <= 0) {
        if (error) *error = isOpen() ? QStringLiteral("invalid page size")
                                     : QStringLiteral("comparison is not open");
        return page;
    }
    const QString cacheKey = normalizePath(parentPath).toCaseFolded() + QLatin1Char('\n')
        + queryCacheKey(query);
    const bool rebuild = m_pageCacheKey != cacheKey;
    if (rebuild) closePageWorkspace();
    if (!m_pageDatabase.isValid()) {
        m_pageTemporary = std::make_unique<QTemporaryDir>();
        if (!m_pageTemporary->isValid()) {
            m_pageTemporary.reset();
            if (error) *error = QStringLiteral("cannot create comparison workspace");
            return page;
        }
        m_pageConnection = QStringLiteral("diff_page_%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        m_pageDatabase = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_pageConnection);
        m_pageDatabase.setDatabaseName(m_pageTemporary->filePath(QStringLiteral("results.db")));
        if (!m_pageDatabase.open()) {
            if (error) *error = m_pageDatabase.lastError().text();
            closePageWorkspace();
            return page;
        }
    }
    QSqlDatabase database = m_pageDatabase;
    QSqlQuery sql(database);
    auto fail = [&](const QString& message) {
        sql.exec(QStringLiteral("ROLLBACK"));
        if (error) *error = message;
        m_pageCacheKey.clear();
        return page;
    };
    if (rebuild) {
    const QStringList oldTables {
            QStringLiteral("DROP TABLE IF EXISTS old_entries"),
            QStringLiteral("DROP TABLE IF EXISTS new_entries"),
            QStringLiteral("DROP TABLE IF EXISTS changes"),
            QStringLiteral("DROP TABLE IF EXISTS matched_changes"),
        };
        for (const QString& statement : oldTables)
            if (!sql.exec(statement)) return fail(sql.lastError().text());
        const QStringList schema {
            QStringLiteral("PRAGMA temp_store=FILE"),
            QStringLiteral("CREATE TABLE old_entries (key TEXT PRIMARY KEY, name TEXT, size INTEGER, dir INTEGER, mtime INTEGER, children INTEGER)"),
            QStringLiteral("CREATE TABLE new_entries (key TEXT PRIMARY KEY, name TEXT, size INTEGER, dir INTEGER, mtime INTEGER, children INTEGER)"),
            QStringLiteral("CREATE TABLE changes (path TEXT, name TEXT, dir INTEGER, old_size INTEGER, new_size INTEGER, kind INTEGER, old_mtime INTEGER, new_mtime INTEGER, children INTEGER, sort_name TEXT)"),
        };
        for (const QString& statement : schema)
            if (!sql.exec(statement)) return fail(sql.lastError().text());
    }

    if (rebuild) {
        QString readError;
        if (!sql.exec(QStringLiteral("BEGIN"))) return fail(sql.lastError().text());
        qint64 oldId = findDirectory(*m_old, parentPath, &readError, cancelled);
        if (oldId < 0) {
            if (readError == QStringLiteral("comparison cancelled")
                || readError == QStringLiteral("snapshot loading cancelled")) return fail(readError);
            if (readError != QStringLiteral("comparison directory was not found: %1").arg(parentPath))
                return fail(readError);
            readError.clear();
        }
        const qint64 newId = findDirectory(*m_new, parentPath, &readError, cancelled);
        if (newId < 0) {
            if (readError == QStringLiteral("comparison cancelled")
                || readError == QStringLiteral("snapshot loading cancelled")) return fail(readError);
            if (readError != QStringLiteral("comparison directory was not found: %1").arg(parentPath))
                return fail(readError);
            readError.clear();
        }
        auto loadSide = [&](const SnapshotReader& reader, qint64 id, const QString& table) {
        if (id < 0) return true;
        QSqlQuery insert(database);
        insert.prepare(QStringLiteral("INSERT INTO %1 VALUES (?, ?, ?, ?, ?, ?)").arg(table));
        const bool ok = reader.forEachChild(id, [&](const SnapshotEntry& entry) {
            if (cancelled && cancelled()) return false;
            insert.addBindValue(entry.name.toCaseFolded());
            insert.addBindValue(entry.name);
            insert.addBindValue(entry.size);
            insert.addBindValue(entry.isDirectory ? 1 : 0);
            insert.addBindValue(entry.modified);
            insert.addBindValue(entry.hasChildren ? 1 : 0);
            if (!insert.exec()) { readError = insert.lastError().text(); return false; }
            insert.finish();
            return true;
        }, &readError, cancelled);
        return ok && readError.isEmpty();
    };
        if (!loadSide(*m_old, oldId, QStringLiteral("old_entries"))
            || !loadSide(*m_new, newId, QStringLiteral("new_entries"))) {
            sql.exec(QStringLiteral("ROLLBACK"));
            return fail(readError);
        }

        const QString normalizedParent = normalizePath(parentPath);
    const QString baseSelect = QStringLiteral(
        "SELECT ? || COALESCE(o.name,n.name), COALESCE(o.name,n.name), COALESCE(n.dir,o.dir), COALESCE(o.size,0), COALESCE(n.size,0), "
        "CASE WHEN o.key IS NULL THEN 2 WHEN n.key IS NULL THEN 3 WHEN n.size>o.size THEN 0 "
        "WHEN n.size<o.size THEN 1 ELSE 4 END, "
        "COALESCE(o.mtime,0), COALESCE(n.mtime,0), COALESCE(n.children,o.children), "
        "COALESCE(o.name,n.name) FROM old_entries o LEFT JOIN new_entries n ON n.key=o.key "
        "WHERE n.key IS NULL OR o.size<>n.size "
        "OR (COALESCE(n.dir,o.dir)=1 AND COALESCE(n.children,o.children)=1)");
    const QString addSelect = QStringLiteral(
        "SELECT ? || n.name,n.name,n.dir,0,n.size,2,0,n.mtime,n.children,n.name FROM new_entries n "
        "WHERE NOT EXISTS(SELECT 1 FROM old_entries o WHERE o.key=n.key)");
        QSqlQuery changed(database);
    const QStringList changeQueries {baseSelect, addSelect};
        for (int side = 0; side < changeQueries.size(); ++side) {
        if (cancelled && cancelled()) return fail(QStringLiteral("comparison cancelled"));
        QString statement = changeQueries.at(side);
        if (!query.text.isEmpty()) {
            statement += side == 0
                ? QStringLiteral(" AND (instr(? || o.key,?)>0 OR instr(? || n.key,?)>0)")
                : QStringLiteral(" AND instr(? || n.key,?)>0");
        }
        if (!changed.prepare(QStringLiteral("INSERT INTO changes ") + statement)) return fail(changed.lastError().text());
        changed.addBindValue(normalizedParent.isEmpty() ? QString() : normalizedParent + QLatin1Char('/'));
        if (!query.text.isEmpty()) {
            const QString foldedText = query.text.toCaseFolded();
            const QString foldedPrefix = (normalizedParent.isEmpty()
                                               ? QString()
                                               : normalizedParent + QLatin1Char('/')).toCaseFolded();
            changed.addBindValue(foldedPrefix);
            changed.addBindValue(foldedText);
            if (side == 0) {
                changed.addBindValue(foldedPrefix);
                changed.addBindValue(foldedText);
            }
        }
        if (!changed.exec()) return fail(changed.lastError().text());
        changed.finish();
    }
    if (!query.kinds.isEmpty()) {
        QStringList allowed;
        for (DiffKind kind : query.kinds) allowed.append(QString::number(static_cast<int>(kind)));
        if (!sql.exec(QStringLiteral(
                "DELETE FROM changes WHERE kind NOT IN (%1) AND NOT (kind=4 AND dir=1 AND children=1)")
                .arg(allowed.join(','))))
            return fail(sql.lastError().text());
    }
        if (!filterChangeRows(database, query, true, error, cancelled))
            return fail(error ? *error : QStringLiteral("comparison filter failed"));
        if (!sql.exec(QStringLiteral("COMMIT"))) return fail(sql.lastError().text());
    }

    const bool hasFilters = query.minimumDelta > 0 || query.maximumDelta >= 0
        || !query.nameMatch.pattern().isEmpty() || !query.nameExclude.pattern().isEmpty();
    QSqlQuery counts(database);
    const QString countQuery = hasFilters
        ? QStringLiteral(
            "SELECT COUNT(*),(SELECT COUNT(*) FROM matched_changes), "
            "(SELECT COUNT(*) FROM changes c JOIN matched_changes m ON m.path=c.path WHERE c.kind=2), "
            "(SELECT COUNT(*) FROM changes c JOIN matched_changes m ON m.path=c.path WHERE c.kind=3), "
            "(SELECT COUNT(*) FROM changes c JOIN matched_changes m ON m.path=c.path WHERE c.kind=0), "
            "(SELECT COUNT(*) FROM changes c JOIN matched_changes m ON m.path=c.path WHERE c.kind=1) FROM changes")
        : QStringLiteral(
            "SELECT COUNT(*), SUM(kind<>4), SUM(kind=2), SUM(kind=3), SUM(kind=0), SUM(kind=1) FROM changes");
    if (!counts.exec(countQuery) || !counts.next()) return fail(counts.lastError().text());
    page.rowCount = counts.value(0).toLongLong();
    page.totalCount = counts.value(1).toLongLong();
    page.added = counts.value(2).toLongLong(); page.removed = counts.value(3).toLongLong();
    page.grew = counts.value(4).toLongLong(); page.shrank = counts.value(5).toLongLong();
    const QString normalizedParent = normalizePath(parentPath);
    QString order = query.sort == DiffSort::NameAscending
        ? QStringLiteral("sort_name ASC, name ASC")
        : query.sort == DiffSort::SizeDescending
            ? QStringLiteral("new_size DESC, sort_name ASC, name ASC")
            : QStringLiteral("(new_size-old_size) DESC, sort_name ASC, name ASC");
    QSqlQuery results(database);
    results.prepare(QStringLiteral("SELECT path,name,dir,old_size,new_size,kind,old_mtime,new_mtime,children FROM changes ORDER BY %1 LIMIT ? OFFSET ?").arg(order));
    results.addBindValue(limit); results.addBindValue(std::max<qint64>(0, offset));
    if (!results.exec()) return fail(results.lastError().text());
    while (results.next()) {
        DiffNode node;
        node.name = results.value(1).toString();
        node.path = childPath(normalizedParent, node.name);
        node.isDirectory = results.value(2).toBool(); node.oldSize = results.value(3).toULongLong();
        node.newSize = results.value(4).toULongLong(); node.delta = static_cast<qint64>(node.newSize)-static_cast<qint64>(node.oldSize);
        node.kind = static_cast<DiffKind>(results.value(5).toInt());
        node.oldModified = results.value(6).toUInt(); node.newModified = results.value(7).toUInt();
        node.hasChildren = node.isDirectory && results.value(8).toBool();
        page.rows.append(std::move(node));
    }
    results.finish(); counts.finish(); sql.finish();
    m_pageCacheKey = cacheKey;
    return page;
}

DiffPage DiffSession::searchPage(const QString& text, const DiffQuery& query, qint64 offset,
                                 int limit, QString* error,
                                 const std::function<bool()>& cancelled) const
{
    DiffPage page;
    if (error) error->clear();
    if (!isOpen() || limit <= 0) {
        if (error) *error = isOpen() ? QStringLiteral("invalid page size")
                                     : QStringLiteral("comparison is not open");
        return page;
    }
    if ((!query.nameMatch.pattern().isEmpty() && !query.nameMatch.isValid())
        || (!query.nameExclude.pattern().isEmpty() && !query.nameExclude.isValid())) {
        if (error) *error = QStringLiteral("invalid name regular expression");
        return page;
    }
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        if (error) *error = QStringLiteral("cannot create comparison workspace");
        return page;
    }
    const QString connection = QStringLiteral("diff_search_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(temporary.filePath(QStringLiteral("results.db")));
    struct ConnectionCleanup {
        QString name;
        QSqlDatabase* database;
        ~ConnectionCleanup() {
            if (database->isValid()) database->close();
            *database = {};
            if (QSqlDatabase::contains(name)) QSqlDatabase::removeDatabase(name);
        }
    } cleanup {connection, &database};
    auto fail = [&](const QString& message) { if (error) *error = message; return page; };
    if (!database.open()) return fail(database.lastError().text());
    QSqlQuery sql(database);
    const QStringList schema {
        QStringLiteral("PRAGMA temp_store=FILE"),
        QStringLiteral("CREATE TABLE entries (side INTEGER, id INTEGER, parent_id INTEGER, name TEXT, path TEXT, key TEXT, size INTEGER, dir INTEGER, mtime INTEGER, children INTEGER, PRIMARY KEY(side,id))"),
        QStringLiteral("CREATE INDEX entries_parent ON entries(side,parent_id)"),
        QStringLiteral("CREATE INDEX entries_path ON entries(side,key)"),
        QStringLiteral("CREATE TABLE changes (path TEXT, name TEXT, dir INTEGER, old_size INTEGER, new_size INTEGER, kind INTEGER, old_mtime INTEGER, new_mtime INTEGER, children INTEGER, sort_name TEXT)"),
    };
    for (const QString& statement : schema) if (!sql.exec(statement)) return fail(sql.lastError().text());
    QString readError;
    QSqlQuery insert(database);
    insert.prepare(QStringLiteral("INSERT INTO entries VALUES(?,?,?,?,?,?,?,?,?,?)"));
    if (!sql.exec(QStringLiteral("BEGIN"))) return fail(sql.lastError().text());
    auto loadSide = [&](const SnapshotReader& reader, int side) {
        return reader.forEachEntry([&](const SnapshotEntry& entry) {
            if (cancelled && cancelled()) { readError = QStringLiteral("comparison cancelled"); return false; }
            insert.bindValue(0, side); insert.bindValue(1, entry.id); insert.bindValue(2, entry.parentId);
            insert.bindValue(3, entry.name); insert.bindValue(4, QString()); insert.bindValue(5, QString());
            insert.bindValue(6, entry.size); insert.bindValue(7, entry.isDirectory ? 1 : 0);
            insert.bindValue(8, entry.modified); insert.bindValue(9, entry.hasChildren ? 1 : 0);
            if (!insert.exec()) { readError = insert.lastError().text(); return false; }
            insert.finish();
            return true;
        }, &readError, cancelled);
    };
    if (!loadSide(*m_old, 0) || !loadSide(*m_new, 1)) {
        sql.exec(QStringLiteral("ROLLBACK"));
        return fail(readError);
    }
    if (!sql.exec(QStringLiteral("COMMIT"))) return fail(sql.lastError().text());
    const QString buildPaths = QStringLiteral(
        "WITH RECURSIVE paths(side,id,path) AS ("
        "SELECT side,id,'' FROM entries WHERE id=1 UNION ALL "
        "SELECT e.side,e.id,CASE WHEN p.path='' THEN e.name ELSE p.path||'/'||e.name END "
        "FROM entries e JOIN paths p ON p.side=e.side AND p.id=e.parent_id) "
        "INSERT INTO computed_paths SELECT side,id,path FROM paths");
    if (!sql.exec(QStringLiteral("CREATE TABLE computed_paths (side INTEGER, id INTEGER, path TEXT, PRIMARY KEY(side,id))")))
        return fail(sql.lastError().text());
    if (!sql.exec(buildPaths)) return fail(sql.lastError().text());
    QSqlQuery paths(database);
    if (!paths.exec(QStringLiteral("SELECT side,id,path FROM computed_paths"))) return fail(paths.lastError().text());
    QSqlQuery updateKey(database);
    updateKey.prepare(QStringLiteral("UPDATE entries SET path=?,key=? WHERE side=? AND id=?"));
    if (!sql.exec(QStringLiteral("BEGIN"))) return fail(sql.lastError().text());
    while (paths.next()) {
        if (cancelled && cancelled()) return fail(QStringLiteral("comparison cancelled"));
        updateKey.addBindValue(paths.value(2).toString());
        updateKey.addBindValue(paths.value(2).toString().toCaseFolded());
        updateKey.addBindValue(paths.value(0));
        updateKey.addBindValue(paths.value(1));
        if (!updateKey.exec()) return fail(updateKey.lastError().text());
        updateKey.finish();
    }
    paths.finish();
    if (!sql.exec(QStringLiteral("COMMIT"))) return fail(sql.lastError().text());

    if (cancelled && cancelled()) return fail(QStringLiteral("comparison cancelled"));
    QString kindValues;
    if (!query.kinds.isEmpty()) {
        QStringList kinds;
        for (DiffKind kind : query.kinds) kinds.append(QString::number(static_cast<int>(kind)));
        kindValues = kinds.join(',');
    }
    const QString oldTextFilter = text.isEmpty() ? QString() : QStringLiteral(" AND instr(o.key,?)>0");
    const QString newTextFilter = text.isEmpty() ? QString() : QStringLiteral(" AND instr(n.key,?)>0");
    if (!sql.exec(QStringLiteral("BEGIN"))) return fail(sql.lastError().text());
    QSqlQuery add(database);
    const QString oldChanges = QStringLiteral(
        "INSERT INTO changes "
        "SELECT o.path,o.name,o.dir,o.size,COALESCE(n.size,0),"
        "CASE WHEN n.key IS NULL THEN 3 WHEN n.size>o.size THEN 0 ELSE 1 END,"
        "o.mtime,COALESCE(n.mtime,0),o.children,lower(o.name) "
        "FROM entries o LEFT JOIN entries n ON n.side=1 AND n.key=o.key "
        "WHERE o.side=0 AND o.id<>1 AND (n.key IS NULL OR o.size<>n.size)%1%2")
            .arg(oldTextFilter, kindValues.isEmpty() ? QString() : QStringLiteral(
                " AND (CASE WHEN n.key IS NULL THEN 3 WHEN n.size>o.size THEN 0 ELSE 1 END) IN (%1)").arg(kindValues));
    if (!add.prepare(oldChanges)) return fail(add.lastError().text());
    if (!text.isEmpty()) add.addBindValue(text.toCaseFolded());
    if (!add.exec()) return fail(add.lastError().text());
    add.finish();

    if (cancelled && cancelled()) return fail(QStringLiteral("comparison cancelled"));
    const QString newChanges = QStringLiteral(
        "INSERT INTO changes "
        "SELECT n.path,n.name,n.dir,0,n.size,2,0,n.mtime,n.children,lower(n.name) "
        "FROM entries n LEFT JOIN entries o ON o.side=0 AND o.key=n.key "
        "WHERE n.side=1 AND n.id<>1 AND o.key IS NULL%1%2")
            .arg(newTextFilter, kindValues.isEmpty() ? QString() : QStringLiteral(" AND 2 IN (%1)").arg(kindValues));
    if (!add.prepare(newChanges)) return fail(add.lastError().text());
    if (!text.isEmpty()) add.addBindValue(text.toCaseFolded());
    if (!add.exec()) return fail(add.lastError().text());
    add.finish();
    if (!filterChangeRows(database, query, false, error, cancelled)) {
        sql.exec(QStringLiteral("ROLLBACK"));
        return fail(error ? *error : QStringLiteral("comparison filter failed"));
    }
    if (!sql.exec(QStringLiteral("COMMIT"))) return fail(sql.lastError().text());
    QSqlQuery counts(database);
    if (!counts.exec(QStringLiteral("SELECT COUNT(*),SUM(kind=2),SUM(kind=3),SUM(kind=0),SUM(kind=1) FROM changes")) || !counts.next())
        return fail(counts.lastError().text());
    page.totalCount=counts.value(0).toLongLong();
    page.added=counts.value(1).toLongLong();
    page.removed=counts.value(2).toLongLong(); page.grew=counts.value(3).toLongLong(); page.shrank=counts.value(4).toLongLong();
    page.rowCount = page.totalCount;
    const QString order = query.sort == DiffSort::NameAscending ? QStringLiteral("sort_name,name")
        : query.sort == DiffSort::SizeDescending ? QStringLiteral("new_size DESC,sort_name,name")
        : QStringLiteral("(new_size-old_size) DESC,sort_name,name");
    QSqlQuery results(database);
    results.prepare(QStringLiteral("SELECT path,name,dir,old_size,new_size,kind,old_mtime,new_mtime,children FROM changes ORDER BY %1 LIMIT ? OFFSET ?").arg(order));
    results.addBindValue(limit); results.addBindValue(std::max<qint64>(0,offset));
    if (!results.exec()) return fail(results.lastError().text());
    while (results.next()) {
        DiffNode node; node.path=results.value(0).toString(); node.name=results.value(1).toString();
        node.isDirectory=results.value(2).toBool(); node.oldSize=results.value(3).toULongLong();
        node.newSize=results.value(4).toULongLong(); node.delta=static_cast<qint64>(node.newSize)-static_cast<qint64>(node.oldSize);
        node.kind=static_cast<DiffKind>(results.value(5).toInt()); node.oldModified=results.value(6).toUInt();
        node.newModified=results.value(7).toUInt(); node.hasChildren=node.isDirectory&&results.value(8).toBool();
        page.rows.append(std::move(node));
    }
    results.finish(); counts.finish(); add.finish(); updateKey.finish(); sql.finish();
    return page;
}

QVector<DiffNode> DiffSession::search(const QString& text, const DiffQuery& query,
                                      QString* error, const std::function<bool()>& cancelled) const
{
    if (error) error->clear();
    if (!isOpen()) {
        if (error) *error = QStringLiteral("comparison is not open");
        return {};
    }
    const QVector<SnapshotEntry> oldEntries = m_old->allEntries(error, cancelled);
    if (error && !error->isEmpty()) return {};
    const QVector<SnapshotEntry> newEntries = m_new->allEntries(error, cancelled);
    if (error && !error->isEmpty()) return {};

    auto buildPaths = [](const QVector<SnapshotEntry>& entries) {
        QVector<QString> paths(entries.size());
        for (const SnapshotEntry& entry : entries) {
            const int index = static_cast<int>(entry.id - 1);
            if (index < 0 || index >= paths.size()) continue;
            const int parentIndex = static_cast<int>(entry.parentId - 1);
            paths[index] = parentIndex >= 0 && parentIndex < paths.size()
                ? DiffSession::childPath(paths[parentIndex], entry.name)
                : QString();
        }
        return paths;
    };
    const QVector<QString> oldPaths = buildPaths(oldEntries);
    const QVector<QString> newPaths = buildPaths(newEntries);
    QHash<QString, const SnapshotEntry*> newByPath;
    newByPath.reserve(newEntries.size());
    for (const SnapshotEntry& entry : newEntries) {
        if (entry.id == 1) continue;
        const QString path = newPaths.value(static_cast<int>(entry.id - 1));
        newByPath.insert(path.toCaseFolded(), &entry);
    }

    QHash<QString, bool> oldPathsSet;
    oldPathsSet.reserve(oldEntries.size());
    QVector<DiffNode> result;
    DiffQuery effectiveQuery = query;
    effectiveQuery.text = text;
    for (const SnapshotEntry& oldEntry : oldEntries) {
        if (cancelled && cancelled()) {
            if (error) *error = QStringLiteral("comparison cancelled");
            return {};
        }
        if (oldEntry.id == 1) continue;
        const int oldIndex = static_cast<int>(oldEntry.id - 1);
        const QString path = oldPaths.value(oldIndex);
        const QString pathKey = path.toCaseFolded();
        oldPathsSet.insert(pathKey, true);
        const SnapshotEntry* newEntry = newByPath.value(pathKey, nullptr);
        DiffNode node = makeNode(path, oldEntry.name, &oldEntry, newEntry);
        if (node.kind != DiffKind::Unchanged
            && matches(node, effectiveQuery))
            result.append(std::move(node));
    }
    for (const SnapshotEntry& newEntry : newEntries) {
        if (cancelled && cancelled()) {
            if (error) *error = QStringLiteral("comparison cancelled");
            return {};
        }
        if (newEntry.id == 1) continue;
        const int newIndex = static_cast<int>(newEntry.id - 1);
        const QString path = newPaths.value(newIndex);
        if (oldPathsSet.contains(path.toCaseFolded())) continue;
        DiffNode node = makeNode(path, newEntry.name, nullptr, &newEntry);
        if (matches(node, effectiveQuery)) result.append(std::move(node));
    }
    sortNodes(result, query.sort);
    return result;
}
