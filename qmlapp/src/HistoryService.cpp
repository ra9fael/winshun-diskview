#include "HistoryService.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>

namespace {

QString dataDirectory()
{
    const QByteArray configured = qgetenv("WS_DATA_DIR");
    return configured.isEmpty()
        ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
        : QString::fromUtf8(configured);
}

QString readableSize(quint64 bytes)
{
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024) return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    if (bytes < 1024 * 1024 * 1024) return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
}

} // namespace

HistoryService::HistoryService(QString snapshotDirectory, QObject* parent)
    : QObject(parent), m_store(snapshotDirectory.isEmpty()
          ? QDir(dataDirectory()).filePath(QStringLiteral("snapshots")) : std::move(snapshotDirectory))
{
    refresh();
}

void HistoryService::setError(const QString& error)
{
    if (m_errorText == error) return;
    m_errorText = error;
    emit errorChanged();
}

QString HistoryService::kindText(DiffKind kind)
{
    switch (kind) {
    case DiffKind::Grew: return QStringLiteral("grew");
    case DiffKind::Shrank: return QStringLiteral("shrank");
    case DiffKind::Added: return QStringLiteral("added");
    case DiffKind::Removed: return QStringLiteral("removed");
    case DiffKind::Unchanged: return QStringLiteral("unchanged");
    case DiffKind::Incomparable: return QStringLiteral("incomparable");
    }
    return {};
}

QVariantMap HistoryService::snapshotMap(const SnapshotInfo& info)
{
    return {
        {QStringLiteral("path"), info.path},
        {QStringLiteral("root"), info.root},
        {QStringLiteral("scannedAt"), info.scannedAt},
        {QStringLiteral("scannedAtText"), QDateTime::fromSecsSinceEpoch(info.scannedAt).toString(Qt::ISODate)},
        {QStringLiteral("totalSize"), QVariant::fromValue(info.totalSize)},
        {QStringLiteral("sizeText"), readableSize(info.totalSize)},
        {QStringLiteral("fileCount"), QVariant::fromValue(info.fileCount)},
        {QStringLiteral("dirCount"), QVariant::fromValue(info.dirCount)},
        {QStringLiteral("fastScan"), info.fastScan},
    };
}

QVariantMap HistoryService::diffMap(const DiffNode& node)
{
    return {
        {QStringLiteral("path"), node.path},
        {QStringLiteral("name"), node.name},
        {QStringLiteral("isDirectory"), node.isDirectory},
        {QStringLiteral("oldSize"), QVariant::fromValue(node.oldSize)},
        {QStringLiteral("newSize"), QVariant::fromValue(node.newSize)},
        {QStringLiteral("delta"), node.delta},
        {QStringLiteral("kind"), kindText(node.kind)},
        {QStringLiteral("hasChildren"), node.hasChildren},
    };
}

QVariantMap HistoryService::pendingMap(const PendingDeleteItem& item)
{
    return {
        {QStringLiteral("path"), item.path},
        {QStringLiteral("isDirectory"), item.isDirectory},
        {QStringLiteral("size"), QVariant::fromValue(item.size)},
        {QStringLiteral("sizeText"), readableSize(item.size)},
        {QStringLiteral("error"), item.error},
    };
}

QVariantList HistoryService::pendingDeletes() const
{
    QVariantList result;
    for (const PendingDeleteItem& item : m_pending.items()) result.append(pendingMap(item));
    return result;
}

bool HistoryService::refresh()
{
    QString error;
    const QVector<SnapshotInfo> infos = m_store.list(&error);
    if (!error.isEmpty()) {
        setError(error);
        return false;
    }
    m_snapshots.clear();
    for (const SnapshotInfo& info : infos) m_snapshots.append(snapshotMap(info));
    emit snapshotsChanged();
    setError({});
    return true;
}

bool HistoryService::removeSnapshot(const QString& path)
{
    QString error;
    if (m_baselinePath == path || m_currentPath == path) m_diff.close();
    if (!m_store.remove(path, &error)) {
        setError(error);
        return false;
    }
    if (m_baselinePath == path) m_baselinePath.clear();
    if (m_currentPath == path) m_currentPath.clear();
    m_diff.close();
    m_diffRows.clear();
    emit selectionChanged();
    emit diffChanged();
    return refresh();
}

void HistoryService::setBaseline(const QString& path)
{
    if (m_baselinePath == path) return;
    m_baselinePath = path;
    emit selectionChanged();
}

void HistoryService::setCurrent(const QString& path)
{
    if (m_currentPath == path) return;
    m_currentPath = path;
    emit selectionChanged();
}

bool HistoryService::compare(const QString& filter)
{
    QString error;
    if (!m_diff.open(m_baselinePath, m_currentPath, &error)) {
        m_diffRows.clear();
        emit diffChanged();
        setError(error);
        return false;
    }
    DiffQuery query;
    query.text = filter;
    const QVector<DiffNode> rows = m_diff.search(filter, query, &error);
    if (!error.isEmpty()) {
        m_diffRows.clear();
        emit diffChanged();
        setError(error);
        return false;
    }
    m_diffRows.clear();
    for (const DiffNode& row : rows) m_diffRows.append(diffMap(row));
    const QString oldRoot = m_diff.oldInfo().root;
    const QString newRoot = m_diff.newInfo().root;
    for (int i = 0; i < m_diffRows.size(); ++i) {
        QVariantMap map = m_diffRows.at(i).toMap();
        const QString root = map.value(QStringLiteral("kind")).toString() == QStringLiteral("removed")
            ? oldRoot : newRoot;
        map.insert(QStringLiteral("deletePath"), QDir::cleanPath(root + QStringLiteral("\\")
                                                                  + map.value(QStringLiteral("path")).toString()));
        m_diffRows[i] = map;
    }
    emit diffChanged();
    setError({});
    return true;
}

bool HistoryService::addPendingDelete(const QString& path, bool isDirectory, quint64 size)
{
    const bool added = m_pending.add({path, isDirectory, size, {}});
    if (added) emit pendingChanged();
    return added;
}

bool HistoryService::removePendingDelete(const QString& path)
{
    const bool removed = m_pending.remove(path);
    if (removed) emit pendingChanged();
    return removed;
}

bool HistoryService::executePendingDeletes()
{
    const DeleteBatchResult result = m_pending.execute([](const PendingDeleteItem& item) {
        const bool ok = item.isDirectory ? QDir(item.path).removeRecursively() : QFile::remove(item.path);
        return ok ? DeleteOutcome::Success()
                  : DeleteOutcome::Failure(QStringLiteral("删除失败：%1").arg(item.path));
    });
    emit pendingChanged();
    if (result.failed > 0) {
        setError(QStringLiteral("%1 项删除失败，仍保留在待删除列表").arg(result.failed));
        return false;
    }
    setError({});
    return true;
}
