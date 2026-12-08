#pragma once

#include "DiffSession.h"
#include "PendingDeleteQueue.h"
#include "SnapshotStore.h"

#include <QObject>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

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

public:
    explicit HistoryService(QString snapshotDirectory, QObject* parent = nullptr);

    QVariantList snapshots() const { return m_snapshots; }
    QVariantList diffRows() const { return m_diffRows; }
    QVariantList pendingDeletes() const;
    QString baselinePath() const { return m_baselinePath; }
    QString currentPath() const { return m_currentPath; }
    QString errorText() const { return m_errorText; }
    bool compareReady() const { return m_diff.isOpen(); }
    quint64 pendingBytes() const { return m_pending.totalBytes(); }

    Q_INVOKABLE bool refresh();
    Q_INVOKABLE bool removeSnapshot(const QString& path);
    Q_INVOKABLE void setBaseline(const QString& path);
    Q_INVOKABLE void setCurrent(const QString& path);
    Q_INVOKABLE bool compare(const QString& filter = {});
    Q_INVOKABLE bool addPendingDelete(const QString& path, bool isDirectory = false, quint64 size = 0);
    Q_INVOKABLE bool removePendingDelete(const QString& path);
    Q_INVOKABLE bool executePendingDeletes();

signals:
    void snapshotsChanged();
    void selectionChanged();
    void diffChanged();
    void pendingChanged();
    void errorChanged();

private:
    void setError(const QString& error);
    static QString kindText(DiffKind kind);
    static QVariantMap snapshotMap(const SnapshotInfo& info);
    static QVariantMap diffMap(const DiffNode& node);
    static QVariantMap pendingMap(const PendingDeleteItem& item);

    SnapshotStore m_store;
    DiffSession m_diff;
    PendingDeleteQueue m_pending;
    QVariantList m_snapshots;
    QVariantList m_diffRows;
    QString m_baselinePath;
    QString m_currentPath;
    QString m_errorText;
};
