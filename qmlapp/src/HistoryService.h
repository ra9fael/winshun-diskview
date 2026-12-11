#pragma once

#include "DiffSession.h"
#include "PendingDeleteQueue.h"
#include "SnapshotStore.h"

#include <QObject>
#include <QVariantList>
#include <QThread>
#include <QtQml/qqmlregistration.h>

#include <atomic>
#include <memory>

class HistoryService : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QVariantList snapshots READ snapshots NOTIFY snapshotsChanged)
    Q_PROPERTY(QVariantList diffRows READ diffRows NOTIFY diffChanged)
    Q_PROPERTY(QVariantList pendingDeletes READ pendingDeletes NOTIFY pendingChanged)
    Q_PROPERTY(QString baselinePath READ baselinePath NOTIFY selectionChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY selectionChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(bool compareReady READ compareReady NOTIFY diffChanged)
    Q_PROPERTY(quint64 pendingBytes READ pendingBytes NOTIFY pendingChanged)
    Q_PROPERTY(quint64 snapshotStorageBytes READ snapshotStorageBytes NOTIFY snapshotsChanged)
    Q_PROPERTY(QString storageSizeText READ storageSizeText NOTIFY snapshotsChanged)
    Q_PROPERTY(bool compareBusy READ compareBusy NOTIFY diffChanged)
    Q_PROPERTY(int diffCountAdded READ diffCountAdded NOTIFY diffChanged)
    Q_PROPERTY(int diffCountRemoved READ diffCountRemoved NOTIFY diffChanged)
    Q_PROPERTY(int diffCountGrew READ diffCountGrew NOTIFY diffChanged)
    Q_PROPERTY(int diffCountShrank READ diffCountShrank NOTIFY diffChanged)
    Q_PROPERTY(QString diffDirectory READ diffDirectory NOTIFY diffChanged)
    Q_PROPERTY(int diffPage READ diffPage NOTIFY diffChanged)
    Q_PROPERTY(int diffPageCount READ diffPageCount NOTIFY diffChanged)
    Q_PROPERTY(int diffTotalCount READ diffTotalCount NOTIFY diffChanged)
    Q_PROPERTY(int diffRowCount READ diffRowCount NOTIFY diffChanged)

public:
    explicit HistoryService(QString snapshotDirectory, QObject* parent = nullptr);
    ~HistoryService() override;

    QVariantList snapshots() const { return m_snapshots; }
    QVariantList diffRows() const { return m_diffRows; }
    QVariantList pendingDeletes() const;
    QString baselinePath() const { return m_baselinePath; }
    QString currentPath() const { return m_currentPath; }
    QString errorText() const { return m_errorText; }
    bool compareReady() const { return m_compareReady; }
    quint64 pendingBytes() const { return m_pending.totalBytes(); }
    quint64 snapshotStorageBytes() const { return m_snapshotStorageBytes; }
    QString storageSizeText() const;
    bool compareBusy() const { return m_compareInFlight; }
    int diffCountAdded() const { return m_diffCountAdded; }
    int diffCountRemoved() const { return m_diffCountRemoved; }
    int diffCountGrew() const { return m_diffCountGrew; }
    int diffCountShrank() const { return m_diffCountShrank; }
    QString diffDirectory() const { return m_diffDirectory; }
    int diffPage() const { return m_diffPage; }
    int diffPageCount() const { return m_diffPageCount; }
    int diffTotalCount() const { return m_diffTotalCount; }
    int diffRowCount() const { return m_diffRowCount; }

    Q_INVOKABLE bool refresh();
    Q_INVOKABLE bool removeSnapshot(const QString& path);
    Q_INVOKABLE void setBaseline(const QString& path);
    Q_INVOKABLE void setCurrent(const QString& path);
    Q_INVOKABLE bool compare(const QString& filter = {}, const QString& parentPath = {}, int page = 0,
                             qint64 minimumDelta = 0, qint64 maximumDelta = -1,
                             const QString& nameMatch = {}, const QString& nameExclude = {});
    Q_INVOKABLE void cancelCompare();
    Q_INVOKABLE bool addPendingDelete(const QString& path, bool isDirectory = false, quint64 size = 0);
    Q_INVOKABLE bool removePendingDelete(const QString& path);
    Q_INVOKABLE bool executePendingDeletes();

    static QVariantMap diffMap(const DiffNode& node);

signals:
    void snapshotsChanged();
    void selectionChanged();
    void diffChanged();
    void pendingChanged();
    void errorChanged();

private:
    void setError(const QString& error);
    void resetCompareSession();
    static QString kindText(DiffKind kind);
    static QVariantMap snapshotMap(const SnapshotInfo& info);
    static QVariantMap pendingMap(const PendingDeleteItem& item);

    SnapshotStore m_store;
    PendingDeleteQueue m_pending;
    QVariantList m_snapshots;
    QVariantList m_diffRows;
    QString m_baselinePath;
    QString m_currentPath;
    QString m_errorText;
    quint64 m_snapshotStorageBytes = 0;
    QThread* m_compareThread = nullptr;
    QObject* m_compareWorker = nullptr;
    std::shared_ptr<std::atomic_bool> m_compareCancel;
    bool m_compareInFlight = false;
    bool m_compareReady = false;
    quint64 m_compareRequestId = 0;
    int m_diffCountAdded = 0;
    int m_diffCountRemoved = 0;
    int m_diffCountGrew = 0;
    int m_diffCountShrank = 0;
    QString m_diffDirectory;
    int m_diffPage = 0;
    int m_diffPageCount = 200;
    int m_diffTotalCount = 0;
    int m_diffRowCount = 0;
};
