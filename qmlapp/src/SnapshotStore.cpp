#include "SnapshotStore.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QVariant>

#include <atomic>
#include <limits>

namespace {

constexpr int kSnapshotFormatVersion = 1;
std::atomic<quint64> g_connectionCounter {0};

QString sqlError(const QSqlQuery& query)
{
    return query.lastError().text();
}

QString sqlError(const QSqlDatabase& database)
{
    return database.lastError().text();
}

void setError(QString* error, const QString& message)
{
    if (error) *error = message;
}

bool execute(QSqlQuery& query, const QString& statement, QString* error)
{
    if (query.exec(statement)) return true;
    setError(error, sqlError(query));
    return false;
}

QJsonArray toJson(const QStringList& values)
{
    QJsonArray array;
    for (const QString& value : values) array.append(value);
    return array;
}

QStringList fromJson(const QString& value)
{
    const QJsonDocument document = QJsonDocument::fromJson(value.toUtf8());
    if (!document.isArray()) return {};
    QStringList result;
    for (const QJsonValue& item : document.array()) {
        if (item.isString()) result.append(item.toString());
    }
    return result;
}

bool validTree(const FlatTree& tree)
{
    const int count = tree.names.size();
    return count > 0
        && tree.parents.size() == count
        && tree.sizes.size() == count
        && tree.modified.size() == count
        && tree.attributes.size() == count
        && tree.flags.size() == count;
}

QString entryQuery(bool all)
{
    return all
        ? QStringLiteral("SELECT id, parent_id, name, size, is_dir, mtime, attributes "
                         "FROM entries ORDER BY id")
        : QStringLiteral("SELECT id, parent_id, name, size, is_dir, mtime, attributes, "
                         "EXISTS(SELECT 1 FROM entries child WHERE child.parent_id = entries.id) "
                         "FROM entries WHERE parent_id = ? ORDER BY id");
}

SnapshotEntry readEntry(const QSqlQuery& query)
{
    SnapshotEntry entry;
    entry.id = query.value(0).toLongLong();
    entry.parentId = query.value(1).toLongLong();
    entry.name = query.value(2).toString();
    entry.size = query.value(3).toULongLong();
    entry.isDirectory = query.value(4).toInt() != 0;
    entry.modified = query.value(5).toUInt();
    entry.attributes = query.value(6).toUInt();
    entry.hasChildren = query.record().count() > 7 && query.value(7).toBool();
    return entry;
}

} // namespace

SnapshotReader::SnapshotReader(QString path, QString connectionName)
    : m_path(std::move(path)), m_connectionName(std::move(connectionName))
{
}

SnapshotReader::~SnapshotReader()
{
    if (!QSqlDatabase::contains(m_connectionName)) return;
    {
        QSqlDatabase database = QSqlDatabase::database(m_connectionName, false);
        if (database.isValid()) database.close();
    }
    QSqlDatabase::removeDatabase(m_connectionName);
}

QVector<SnapshotEntry> SnapshotReader::children(qint64 parentId, QString* error,
                                                const std::function<bool()>& cancelled) const
{
    QVector<SnapshotEntry> result;
    if (!QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return result;
    }
    QSqlQuery query(QSqlDatabase::database(m_connectionName));
    query.prepare(entryQuery(false));
    query.addBindValue(parentId);
    if (!query.exec()) {
        setError(error, sqlError(query));
        return result;
    }
    while (query.next()) {
        if (cancelled && cancelled()) {
            setError(error, QStringLiteral("snapshot loading cancelled"));
            return {};
        }
        result.append(readEntry(query));
    }
    return result;
}

bool SnapshotReader::forEachChild(qint64 parentId,
                                  const std::function<bool(const SnapshotEntry&)>& visitor,
                                  QString* error, const std::function<bool()>& cancelled) const
{
    setError(error, {});
    if (!QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return false;
    }
    QSqlQuery query(QSqlDatabase::database(m_connectionName));
    query.setForwardOnly(true);
    query.prepare(entryQuery(false));
    query.addBindValue(parentId);
    if (!query.exec()) {
        setError(error, sqlError(query));
        return false;
    }
    while (query.next()) {
        if (cancelled && cancelled()) {
            setError(error, QStringLiteral("snapshot loading cancelled"));
            return false;
        }
        if (!visitor(readEntry(query))) return true;
    }
    return true;
}

bool SnapshotReader::hasChildren(qint64 parentId, QString* error) const
{
    if (!QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return false;
    }
    QSqlQuery query(QSqlDatabase::database(m_connectionName));
    query.prepare(QStringLiteral("SELECT 1 FROM entries WHERE parent_id = ? LIMIT 1"));
    query.addBindValue(parentId);
    if (!query.exec()) {
        setError(error, sqlError(query));
        return false;
    }
    return query.next();
}

QVector<SnapshotEntry> SnapshotReader::allEntries(QString* error,
                                                   const std::function<bool()>& cancelled) const
{
    QVector<SnapshotEntry> result;
    if (!QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return result;
    }
    QSqlQuery query(QSqlDatabase::database(m_connectionName));
    if (!query.exec(entryQuery(true))) {
        setError(error, sqlError(query));
        return result;
    }
    while (query.next()) {
        if (cancelled && cancelled()) {
            setError(error, QStringLiteral("snapshot loading cancelled"));
            return {};
        }
        result.append(readEntry(query));
    }
    return result;
}

bool SnapshotReader::forEachEntry(const std::function<bool(const SnapshotEntry&)>& visitor,
                                  QString* error, const std::function<bool()>& cancelled) const
{
    setError(error, {});
    if (!QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return false;
    }
    QSqlQuery query(QSqlDatabase::database(m_connectionName));
    query.setForwardOnly(true);
    if (!query.exec(entryQuery(true))) {
        setError(error, sqlError(query));
        return false;
    }
    while (query.next()) {
        if (cancelled && cancelled()) {
            setError(error, QStringLiteral("snapshot loading cancelled"));
            return false;
        }
        if (!visitor(readEntry(query))) return true;
    }
    return true;
}

bool SnapshotReader::loadFlat(FlatTree* tree, const std::function<bool()>& cancelled,
                              QString* error, qint64 maximumEntries, qint64* actualEntries) const
{
    setError(error, {});
    if (!tree || !QSqlDatabase::contains(m_connectionName)) {
        setError(error, QStringLiteral("snapshot connection is closed"));
        return false;
    }
    const QSqlDatabase database = QSqlDatabase::database(m_connectionName);
    QSqlQuery countQuery(database);
    if (!countQuery.exec(QStringLiteral("SELECT COUNT(*), COALESCE(SUM(LENGTH(name)), 0) FROM entries"))
        || !countQuery.next()) {
        setError(error, sqlError(countQuery));
        return false;
    }
    const qint64 rowCount = countQuery.value(0).toLongLong();
    const qint64 nameChars = countQuery.value(1).toLongLong();
    countQuery.finish();
    if (actualEntries) *actualEntries = rowCount;
    if (rowCount > maximumEntries) {
        setError(error, QStringLiteral("snapshot has %1 entries; the display limit is %2")
                             .arg(rowCount).arg(maximumEntries));
        return false;
    }
    if (rowCount <= 0 || rowCount > std::numeric_limits<int>::max()) {
        setError(error, QStringLiteral("snapshot has an invalid entry count"));
        return false;
    }

    FlatTree result;
    const int capacity = static_cast<int>(rowCount);
    result.names.reserve(capacity);
    result.names.reserveChars(nameChars);
    result.parents.reserve(capacity);
    result.sizes.reserve(capacity);
    result.allocs.reserve(capacity);
    result.modified.reserve(capacity);
    result.attributes.reserve(capacity);
    result.flags.reserve(capacity);
    result.fileCounts.resize(capacity);
    result.dirCounts.resize(capacity);

    QSqlQuery query(database);
    query.setForwardOnly(true);
    if (!query.exec(entryQuery(true))) {
        setError(error, sqlError(query));
        return false;
    }
    qint64 expectedId = 1;
    while (query.next()) {
        if (cancelled && cancelled()) {
            setError(error, QStringLiteral("snapshot loading cancelled"));
            return false;
        }
        const qint64 id = query.value(0).toLongLong();
        const qint64 parentId = query.value(1).toLongLong();
        if (id != expectedId || (expectedId == 1 && parentId != 0)
            || (expectedId > 1 && (parentId <= 0 || parentId >= id))) {
            setError(error, QStringLiteral("snapshot entries are not a valid tree"));
            return false;
        }
        result.names.append(query.value(2).toString());
        result.parents.append(parentId > 0 ? static_cast<int>(parentId - 1) : -1);
        result.sizes.append(static_cast<qint64>(query.value(3).toULongLong()));
        result.allocs.append(0);
        const quint32 modified = query.value(5).toUInt();
        result.modified.append(modified);
        result.attributes.append(query.value(6).toUInt());
        result.flags.append(static_cast<quint8>((query.value(4).toInt() != 0 ? 1 : 0)
                                                 | (modified ? 2 : 0)));
        ++expectedId;
    }
    if (expectedId != rowCount + 1) {
        setError(error, QStringLiteral("snapshot entry count changed while loading"));
        return false;
    }

    for (int index = result.count() - 1; index >= 0; --index) {
        const int parent = result.parents.at(index);
        if (parent < 0) continue;
        if ((result.flags.at(index) & 1) != 0) {
            result.dirCounts[parent] += 1u + result.dirCounts.at(index);
            result.fileCounts[parent] += result.fileCounts.at(index);
        } else {
            result.fileCounts[parent] += 1u;
        }
    }
    *tree = std::move(result);
    return true;
}

SnapshotStore::SnapshotStore(QString directory)
    : m_directory(QDir::cleanPath(std::move(directory)))
{
}

QString SnapshotStore::connectionName()
{
    return QStringLiteral("diskview_snapshot_%1")
        .arg(g_connectionCounter.fetch_add(1, std::memory_order_relaxed));
}

QString SnapshotStore::rootLabel(const QString& root)
{
    QString label = root;
    label.replace('\\', '_');
    label.replace('/', '_');
    label.replace(':', '_');
    while (label.contains(QStringLiteral("__"))) label.replace(QStringLiteral("__"), QStringLiteral("_"));
    label = label.trimmed();
    if (label.isEmpty()) label = QStringLiteral("root");
    return label.left(80);
}

QString SnapshotStore::save(const FlatTree& tree, const SnapshotWriteInfo& info, QString* error,
                            const std::function<void(qint64, qint64)>& progress)
{
    setError(error, {});
    if (!validTree(tree) || info.root.trimmed().isEmpty()) {
        setError(error, QStringLiteral("invalid snapshot input"));
        return {};
    }
    QDir directory(m_directory);
    if (!directory.mkpath(QStringLiteral("."))) {
        setError(error, QStringLiteral("cannot create snapshot directory"));
        return {};
    }

    const QString stamp = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    QString path = directory.filePath(rootLabel(info.root) + QStringLiteral("_") + stamp + QStringLiteral(".db"));
    for (int suffix = 1; QFileInfo::exists(path); ++suffix) {
        path = directory.filePath(rootLabel(info.root) + QStringLiteral("_") + stamp
                                   + QStringLiteral("_%1.db").arg(suffix));
    }

    const QString connection = connectionName();
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(path);
    if (!database.open()) {
        setError(error, sqlError(database));
        QSqlDatabase::removeDatabase(connection);
        return {};
    }

    bool ok = true;
    QSqlQuery query(database);
    ok = execute(query, QStringLiteral("PRAGMA journal_mode = OFF"), error);
    ok = ok && execute(query, QStringLiteral("PRAGMA synchronous = OFF"), error);
    ok = ok && execute(query, QStringLiteral("CREATE TABLE entries ("
                                               "id INTEGER PRIMARY KEY, parent_id INTEGER, name TEXT NOT NULL, "
                                               "size INTEGER NOT NULL, is_dir INTEGER NOT NULL, "
                                                "mtime INTEGER NOT NULL, attributes INTEGER NOT NULL)"), error);
    ok = ok && execute(query, QStringLiteral("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)"), error);
    if (ok && !database.transaction()) {
        setError(error, sqlError(database));
        ok = false;
    }
    if (ok) {
        query.prepare(QStringLiteral("INSERT INTO entries "
                                     "(id, parent_id, name, size, is_dir, mtime, attributes) "
                                     "VALUES (?, ?, ?, ?, ?, ?, ?)"));
        for (int i = 0; i < tree.names.size() && ok; ++i) {
            query.bindValue(0, i + 1);
            query.bindValue(1, tree.parents.at(i) < 0 ? QVariant() : QVariant(tree.parents.at(i) + 1));
            query.bindValue(2, tree.names.at(i));
            query.bindValue(3, tree.sizes.at(i));
            query.bindValue(4, (tree.flags.at(i) & 1) != 0 ? 1 : 0);
            query.bindValue(5, tree.modified.at(i));
            query.bindValue(6, tree.attributes.at(i));
            if (!query.exec()) {
                setError(error, sqlError(query));
                ok = false;
            }
            if (progress && ((i + 1) % 10000 == 0 || i + 1 == tree.names.size())) {
                progress(i + 1, tree.names.size());
            }
        }
    }
    if (ok) {
        ok = execute(query, QStringLiteral("CREATE INDEX entries_parent_id ON entries(parent_id, id)"), error);
    }
    if (ok) {
        query.prepare(QStringLiteral("INSERT INTO meta (key, value) VALUES (?, ?)"));
        const QList<QPair<QString, QString>> values {
            {QStringLiteral("format_version"), QString::number(kSnapshotFormatVersion)},
            {QStringLiteral("root"), info.root},
            {QStringLiteral("scanned_at"), QString::number(info.scannedAt)},
            {QStringLiteral("total_size"), QString::number(info.totalSize)},
            {QStringLiteral("file_count"), QString::number(info.fileCount)},
            {QStringLiteral("dir_count"), QString::number(info.dirCount)},
            {QStringLiteral("skipped_paths"), QString::fromUtf8(QJsonDocument(toJson(info.skippedPaths)).toJson(QJsonDocument::Compact))},
            {QStringLiteral("fast_scan"), info.fastScan ? QStringLiteral("1") : QStringLiteral("0")},
        };
        for (const auto& value : values) {
            query.addBindValue(value.first);
            query.addBindValue(value.second);
            if (!query.exec()) {
                setError(error, sqlError(query));
                ok = false;
                break;
            }
            query.finish();
        }
    }
    if (ok) ok = database.commit();
    if (!ok && database.isOpen()) database.rollback();
    database.close();
    QSqlDatabase::removeDatabase(connection);
    if (!ok) {
        QFile::remove(path);
        return {};
    }
    return path;
}

bool SnapshotStore::readInfoFromDatabase(const QString& path, SnapshotInfo* info, QString* error)
{
    if (!info || !QFileInfo(path).isFile()) {
        setError(error, QStringLiteral("snapshot file does not exist"));
        return false;
    }
    const QString connection = connectionName();
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(path);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (!database.open()) {
        setError(error, sqlError(database));
        QSqlDatabase::removeDatabase(connection);
        return false;
    }
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral("SELECT key, value FROM meta"))) {
        setError(error, sqlError(query));
        database.close();
        QSqlDatabase::removeDatabase(connection);
        return false;
    }
    SnapshotInfo result;
    result.path = QFileInfo(path).absoluteFilePath();
    while (query.next()) {
        const QString key = query.value(0).toString();
        const QString value = query.value(1).toString();
        if (key == QStringLiteral("format_version")) result.formatVersion = value.toInt();
        else if (key == QStringLiteral("root")) result.root = value;
        else if (key == QStringLiteral("scanned_at")) result.scannedAt = value.toLongLong();
        else if (key == QStringLiteral("total_size")) result.totalSize = value.toULongLong();
        else if (key == QStringLiteral("file_count")) result.fileCount = value.toULongLong();
        else if (key == QStringLiteral("dir_count")) result.dirCount = value.toULongLong();
        else if (key == QStringLiteral("skipped_paths")) result.skippedPaths = fromJson(value);
        else if (key == QStringLiteral("fast_scan")) result.fastScan = value == QStringLiteral("1");
    }
    database.close();
    QSqlDatabase::removeDatabase(connection);
    if (result.root.isEmpty()) {
        setError(error, QStringLiteral("snapshot metadata is incomplete"));
        return false;
    }
    *info = std::move(result);
    return true;
}

bool SnapshotStore::readInfo(const QString& path, SnapshotInfo* info, QString* error) const
{
    setError(error, {});
    return readInfoFromDatabase(QFileInfo(path).absoluteFilePath(), info, error);
}

bool SnapshotStore::ensureChildIndex(const QString& path, QString* error) const
{
    setError(error, {});
    const QString connection = connectionName();
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(QFileInfo(path).absoluteFilePath());
    if (!database.open()) {
        setError(error, sqlError(database));
        database = {};
        QSqlDatabase::removeDatabase(connection);
        return false;
    }

    bool ok = true;
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral("PRAGMA index_list(entries)"))) {
        setError(error, sqlError(query));
        ok = false;
    } else {
        bool found = false;
        while (query.next()) {
            if (query.value(1).toString() == QStringLiteral("entries_parent_id")) {
                found = true;
                break;
            }
        }
        query.finish();
        if (!found && !query.exec(QStringLiteral(
                "CREATE INDEX entries_parent_id ON entries(parent_id, id)"))) {
            setError(error, sqlError(query));
            ok = false;
        }
    }
    query.finish();
    database.close();
    database = {};
    QSqlDatabase::removeDatabase(connection);
    return ok;
}

bool SnapshotStore::load(const QString& path, FlatTree* tree, SnapshotInfo* info, QString* error,
                         const std::function<bool()>& cancelled, qint64 maximumEntries,
                         qint64* actualEntries) const
{
    setError(error, {});
    if (!tree) {
        setError(error, QStringLiteral("snapshot output is missing"));
        return false;
    }

    SnapshotInfo loadedInfo;
    if (!readInfo(path, &loadedInfo, error)) return false;
    const std::unique_ptr<SnapshotReader> reader = open(path, error);
    if (!reader) return false;
    if (!reader->loadFlat(tree, cancelled, error, maximumEntries, actualEntries)) return false;
    if (info) *info = std::move(loadedInfo);
    return true;
}

std::unique_ptr<SnapshotReader> SnapshotStore::open(const QString& path, QString* error) const
{
    setError(error, {});
    const QString absolute = QFileInfo(path).absoluteFilePath();
    SnapshotInfo ignored;
    if (!readInfoFromDatabase(absolute, &ignored, error)) return nullptr;

    const QString connection = connectionName();
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(absolute);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (!database.open()) {
        setError(error, sqlError(database));
        QSqlDatabase::removeDatabase(connection);
        return nullptr;
    }
    return std::unique_ptr<SnapshotReader>(new SnapshotReader(absolute, connection));
}

QVector<SnapshotInfo> SnapshotStore::list(QString* error) const
{
    setError(error, {});
    QVector<SnapshotInfo> result;
    const QDir directory(m_directory);
    const QFileInfoList files = directory.entryInfoList({QStringLiteral("*.db")}, QDir::Files, QDir::Time);
    for (const QFileInfo& file : files) {
        SnapshotInfo info;
        if (!readInfo(file.absoluteFilePath(), &info, error)) return {};
        result.append(std::move(info));
    }
    std::sort(result.begin(), result.end(), [](const SnapshotInfo& left, const SnapshotInfo& right) {
        return left.scannedAt > right.scannedAt;
    });
    return result;
}

bool SnapshotStore::remove(const QString& path, QString* error) const
{
    setError(error, {});
    if (QFile::remove(path)) return true;
    setError(error, QStringLiteral("cannot remove snapshot: %1").arg(path));
    return false;
}
