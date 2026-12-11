#include "HistoryService.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QMetaObject>
#include <QThread>

#include <windows.h>

#include <algorithm>
#include <utility>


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

quint64 allocatedBytes(const QString& path)
{
    DWORD high = 0;
    ::SetLastError(NO_ERROR);
    const DWORD low = ::GetCompressedFileSizeW(reinterpret_cast<LPCWSTR>(path.utf16()), &high);
    if (low == INVALID_FILE_SIZE && ::GetLastError() != NO_ERROR) return 0;
    return (static_cast<quint64>(high) << 32) | low;
}

QString volumeRoot(QString root)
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

} // namespace

namespace {

class ComparisonWorker : public QObject {
    Q_OBJECT

public slots:
    void compare(const QString& baseline, const QString& current, const QString& filter,
                 const QString& parentPath, int page, int pageCount,
                 quint64 requestId, const std::shared_ptr<std::atomic_bool>& cancel)
    {
        if (m_baseline != baseline || m_current != current) {
            m_diff.close();
            m_baseline.clear();
            m_current.clear();
            QString openError;
            if (!m_diff.open(baseline, current, &openError)) {
                emit completed(requestId, {}, openError, 0, 0, 0, 0, 0, 0, false);
                return;
            }
            m_baseline = baseline;
            m_current = current;
        }

        QString error;
        DiffQuery query;
        query.text = filter;
        query.kinds = {DiffKind::Added, DiffKind::Removed, DiffKind::Grew, DiffKind::Shrank};
        DiffPage differences;
        int rowCount = 0;
        if (parentPath.isEmpty() && !filter.isEmpty()) {
            differences = m_diff.searchPage(filter, query,
                static_cast<qint64>(page) * pageCount, pageCount, &error,
                [cancel] { return cancel->load(); });
            rowCount = static_cast<int>(differences.totalCount);
        } else {
            const QVector<DiffNode> nodes = m_diff.children(parentPath, query, &error,
                [cancel] { return cancel->load(); });
            rowCount = nodes.size();
            for (const DiffNode& node : nodes) {
                switch (node.kind) {
                case DiffKind::Added: ++differences.added; ++differences.totalCount; break;
                case DiffKind::Removed: ++differences.removed; ++differences.totalCount; break;
                case DiffKind::Grew: ++differences.grew; ++differences.totalCount; break;
                case DiffKind::Shrank: ++differences.shrank; ++differences.totalCount; break;
                default: break;
                }
            }
            const qsizetype offset = std::min<qsizetype>(
                static_cast<qsizetype>(page) * pageCount, nodes.size());
            differences.rows = nodes.mid(offset, pageCount);
        }

        QVariantList rows;
        if (error.isEmpty() && !cancel->load()) {
            const QString oldRoot = m_diff.oldInfo().root;
            const QString newRoot = m_diff.newInfo().root;
            rows.reserve(differences.rows.size());
            for (const DiffNode& row : differences.rows) {
                QVariantMap map = HistoryService::diffMap(row);
                const QString root = row.kind == DiffKind::Removed ? oldRoot : newRoot;
                map.insert(QStringLiteral("deletePath"),
                           QDir::cleanPath(root + QStringLiteral("\\") + row.path));
                rows.append(map);
            }
        }
        emit completed(requestId, std::move(rows), error, static_cast<int>(differences.totalCount),
                       rowCount, static_cast<int>(differences.added),
                       static_cast<int>(differences.removed), static_cast<int>(differences.grew),
                       static_cast<int>(differences.shrank), error.isEmpty());
    }

    void closeSession()
    {
        m_diff.close();
        m_baseline.clear();
        m_current.clear();
    }

signals:
    void completed(quint64 requestId, QVariantList rows, QString error, int totalCount, int rowCount,
                   int added, int removed, int grew, int shrank, bool ready);

private:
    DiffSession m_diff;
    QString m_baseline;
    QString m_current;
};

} // namespace

HistoryService::HistoryService(QString snapshotDirectory, QObject* parent)
    : QObject(parent), m_store(snapshotDirectory.isEmpty()
          ? QDir(dataDirectory()).filePath(QStringLiteral("snapshots")) : std::move(snapshotDirectory))
{
    auto* thread = new QThread(this);
    auto* worker = new ComparisonWorker;
    worker->moveToThread(thread);
    connect(thread, &QThread::finished, worker, &QObject::deleteLater);
    connect(worker, &ComparisonWorker::completed, this,
            [this](quint64 requestId, QVariantList rows, const QString& error, int totalCount, int rowCount,
                   int added, int removed, int grew, int shrank, bool ready) {
        if (requestId != m_compareRequestId) return;
        if (m_compareCancel && m_compareCancel->load()) {
            m_compareInFlight = false;
            m_compareCancel.reset();
            emit diffChanged();
            return;
        }
        m_diffRows = std::move(rows);
        m_diffTotalCount = totalCount;
        m_diffRowCount = error.isEmpty() ? rowCount : 0;
        m_diffCountAdded = added;
        m_diffCountRemoved = removed;
        m_diffCountGrew = grew;
        m_diffCountShrank = shrank;
        m_compareReady = ready;
        m_compareInFlight = false;
        m_compareCancel.reset();
        emit diffChanged();
        setError(error);
    });
    m_compareThread = thread;
    m_compareWorker = worker;
    thread->start();
    refresh();
}

HistoryService::~HistoryService()
{
    cancelCompare();
    if (m_compareThread) {
        resetCompareSession();
        m_compareThread->quit();
        m_compareThread->wait();
        delete m_compareThread;
        m_compareThread = nullptr;
        m_compareWorker = nullptr;
    }
}

void HistoryService::setError(const QString& error)
{
    if (m_errorText == error) return;
    m_errorText = error;
    emit errorChanged();
}

QString HistoryService::storageSizeText() const
{
    return readableSize(m_snapshotStorageBytes);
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
    const quint64 databaseBytes = allocatedBytes(info.path);
    return {
        {QStringLiteral("path"), info.path},
        {QStringLiteral("root"), info.root},
        {QStringLiteral("volume"), volumeRoot(info.root)},
        {QStringLiteral("selectorText"), QStringLiteral("%1  ·  %2")
             .arg(info.root, QDateTime::fromSecsSinceEpoch(info.scannedAt).toString(Qt::ISODate))},
        {QStringLiteral("scannedAt"), info.scannedAt},
        {QStringLiteral("scannedAtText"), QDateTime::fromSecsSinceEpoch(info.scannedAt).toString(Qt::ISODate)},
        {QStringLiteral("totalSize"), QVariant::fromValue(info.totalSize)},
        {QStringLiteral("sizeText"), readableSize(info.totalSize)},
        {QStringLiteral("databaseBytes"), QVariant::fromValue(databaseBytes)},
        {QStringLiteral("databaseSizeText"), readableSize(databaseBytes)},
        {QStringLiteral("fileCount"), QVariant::fromValue(info.fileCount)},
        {QStringLiteral("dirCount"), QVariant::fromValue(info.dirCount)},
        {QStringLiteral("fastScan"), info.fastScan},
    };
}

QVariantMap HistoryService::diffMap(const DiffNode& node)
{
    const QString kind = kindText(node.kind);
    const quint64 deltaBytes = node.delta < 0
        ? static_cast<quint64>(-(node.delta + 1)) + 1
        : static_cast<quint64>(node.delta);
    const QString deltaSize = readableSize(deltaBytes);
    const QString deltaDisplay = node.kind == DiffKind::Added
        ? QStringLiteral("新增 %1").arg(readableSize(node.newSize))
        : node.kind == DiffKind::Removed
            ? QStringLiteral("移除 %1").arg(readableSize(node.oldSize))
            : node.delta > 0 ? QStringLiteral("增加 %1").arg(deltaSize)
            : node.delta < 0 ? QStringLiteral("减少 %1").arg(deltaSize)
            : QStringLiteral("无变化");
    return {
        {QStringLiteral("path"), node.path},
        {QStringLiteral("name"), node.name},
        {QStringLiteral("isDirectory"), node.isDirectory},
        {QStringLiteral("oldSize"), QVariant::fromValue(node.oldSize)},
        {QStringLiteral("newSize"), QVariant::fromValue(node.newSize)},
        {QStringLiteral("delta"), node.delta},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("kindText"), kind == QStringLiteral("grew") ? QStringLiteral("增长")
                              : kind == QStringLiteral("shrank") ? QStringLiteral("缩小")
                              : kind == QStringLiteral("added") ? QStringLiteral("新增")
                              : kind == QStringLiteral("removed") ? QStringLiteral("移除")
                              : QStringLiteral("未变化")},
        {QStringLiteral("deltaText"), node.delta > 0
              ? QStringLiteral("+%1").arg(node.delta) : QString::number(node.delta)},
        {QStringLiteral("oldSizeText"), readableSize(node.oldSize)},
        {QStringLiteral("newSizeText"), readableSize(node.newSize)},
        {QStringLiteral("deltaDisplayText"), deltaDisplay},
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
    m_snapshotStorageBytes = 0;
    for (const SnapshotInfo& info : infos) {
        m_snapshots.append(snapshotMap(info));
        m_snapshotStorageBytes += allocatedBytes(info.path);
    }
    emit snapshotsChanged();
    setError({});
    return true;
}

bool HistoryService::removeSnapshot(const QString& path)
{
    QString error;
    if (m_baselinePath == path || m_currentPath == path) {
        cancelCompare();
        resetCompareSession();
    }
    if (!m_store.remove(path, &error)) {
        setError(error);
        return false;
    }
    if (m_baselinePath == path) m_baselinePath.clear();
    if (m_currentPath == path) m_currentPath.clear();
    m_diffRows.clear();
    m_diffCountAdded = m_diffCountRemoved = m_diffCountGrew = m_diffCountShrank = 0;
    m_diffPage = 0;
    m_diffTotalCount = 0;
    m_diffRowCount = 0;
    m_compareReady = false;
    emit selectionChanged();
    emit diffChanged();
    return refresh();
}

void HistoryService::setBaseline(const QString& path)
{
    if (m_baselinePath == path) return;
    cancelCompare();
    resetCompareSession();
    m_compareReady = false;
    m_diffRows.clear();
    m_diffCountAdded = m_diffCountRemoved = m_diffCountGrew = m_diffCountShrank = 0;
    m_diffTotalCount = 0;
    m_diffRowCount = 0;
    m_diffPage = 0;
    m_baselinePath = path;
    emit selectionChanged();
    emit diffChanged();
}

void HistoryService::setCurrent(const QString& path)
{
    if (m_currentPath == path) return;
    cancelCompare();
    resetCompareSession();
    m_compareReady = false;
    m_diffRows.clear();
    m_diffCountAdded = m_diffCountRemoved = m_diffCountGrew = m_diffCountShrank = 0;
    m_diffTotalCount = 0;
    m_diffRowCount = 0;
    m_diffPage = 0;
    m_currentPath = path;
    emit selectionChanged();
    emit diffChanged();
}

bool HistoryService::compare(const QString& filter, const QString& parentPath, int page)
{
    if (m_compareInFlight || m_baselinePath.isEmpty() || m_currentPath.isEmpty()) return false;
    m_diffRows.clear();
    m_diffCountAdded = m_diffCountRemoved = m_diffCountGrew = m_diffCountShrank = 0;
    m_diffTotalCount = 0;
    m_diffRowCount = 0;
    m_diffDirectory = parentPath;
    m_diffPage = std::max(0, page);
    m_compareReady = false;
    setError({});
    const QString baseline = m_baselinePath;
    const QString current = m_currentPath;
    const auto cancel = std::make_shared<std::atomic_bool>(false);
    m_compareCancel = cancel;
    const int requestedPage = m_diffPage;
    const int pageCount = m_diffPageCount;
    m_compareInFlight = true;
    const quint64 requestId = ++m_compareRequestId;
    auto* worker = static_cast<ComparisonWorker*>(m_compareWorker);
    QMetaObject::invokeMethod(worker,
        [worker, baseline, current, filter, parentPath, requestedPage, pageCount, requestId, cancel] {
            worker->compare(baseline, current, filter, parentPath, requestedPage, pageCount,
                            requestId, cancel);
        }, Qt::QueuedConnection);
    emit diffChanged();
    return true;
}

void HistoryService::cancelCompare()
{
    if (!m_compareInFlight) return;
    if (m_compareCancel) m_compareCancel->store(true);
}

void HistoryService::resetCompareSession()
{
    if (!m_compareWorker) return;
    if (m_compareInFlight) cancelCompare();
    ++m_compareRequestId;
    auto* worker = static_cast<ComparisonWorker*>(m_compareWorker);
    QMetaObject::invokeMethod(worker, [worker] { worker->closeSession(); },
                              Qt::BlockingQueuedConnection);
    m_compareInFlight = false;
    m_compareCancel.reset();
    m_compareReady = false;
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

#include "HistoryService.moc"
