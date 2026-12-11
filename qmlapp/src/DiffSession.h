#pragma once

#include "SnapshotStore.h"

#include <QVector>
#include <QSqlDatabase>
#include <QTemporaryDir>
#include <QRegularExpression>

#include <memory>
#include <functional>

enum class DiffKind {
    Grew,
    Shrank,
    Added,
    Removed,
    Unchanged,
    Incomparable,
};

enum class DiffSort {
    DeltaDescending,
    SizeDescending,
    NameAscending,
};

struct DiffNode {
    QString path;
    QString name;
    bool isDirectory = false;
    quint64 oldSize = 0;
    quint64 newSize = 0;
    qint64 delta = 0;
    DiffKind kind = DiffKind::Unchanged;
    bool hasChildren = false;
    quint32 oldModified = 0;
    quint32 newModified = 0;
};

struct DiffQuery {
    QVector<DiffKind> kinds;
    DiffSort sort = DiffSort::DeltaDescending;
    QString text;
    qint64 minimumDelta = 0;
    qint64 maximumDelta = -1;
    QRegularExpression nameMatch;
    QRegularExpression nameExclude;
};

struct DiffPage {
    QVector<DiffNode> rows;
    qint64 totalCount = 0;
    qint64 rowCount = 0;
    qint64 added = 0;
    qint64 removed = 0;
    qint64 grew = 0;
    qint64 shrank = 0;
};

class DiffSession {
public:
    DiffSession() = default;

    bool open(const QString& oldPath, const QString& newPath, QString* error = nullptr);
    void close();
    bool isOpen() const { return m_old && m_new; }

    QVector<DiffNode> children(const QString& parentPath, const DiffQuery& query = {},
                               QString* error = nullptr,
                               const std::function<bool()>& cancelled = {}) const;
    DiffPage childrenPage(const QString& parentPath, const DiffQuery& query, qint64 offset,
                          int limit, QString* error = nullptr,
                          const std::function<bool()>& cancelled = {}) const;
    DiffPage searchPage(const QString& text, const DiffQuery& query, qint64 offset,
                        int limit, QString* error = nullptr,
                        const std::function<bool()>& cancelled = {}) const;
    QVector<DiffNode> search(const QString& text, const DiffQuery& query = {},
                             QString* error = nullptr,
                             const std::function<bool()>& cancelled = {}) const;

    const SnapshotInfo& oldInfo() const { return m_oldInfo; }
    const SnapshotInfo& newInfo() const { return m_newInfo; }

private:
    struct SideEntry {
        SnapshotEntry entry;
        QString path;
    };

    static QString normalizeRoot(QString root);
    static QString normalizePath(QString path);
    static QString childPath(const QString& parent, const QString& name);
    static bool matches(const DiffNode& node, const DiffQuery& query);
    static void sortNodes(QVector<DiffNode>& nodes, DiffSort sort);
    static DiffKind classify(quint64 oldSize, quint64 newSize, bool oldExists, bool newExists);
    static DiffNode makeNode(const QString& path, const QString& name,
                             const SnapshotEntry* oldEntry, const SnapshotEntry* newEntry);
    qint64 findDirectory(const SnapshotReader& reader, const QString& path,
                         QString* error, const std::function<bool()>& cancelled) const;
    QVector<DiffNode> compareEntries(const QVector<SnapshotEntry>& oldEntries,
                                      const QVector<SnapshotEntry>& newEntries,
                                      const QString& parentPath, const DiffQuery& query,
                                      QString* error, const std::function<bool()>& cancelled) const;
    void closePageWorkspace() const;

    SnapshotInfo m_oldInfo;
    SnapshotInfo m_newInfo;
    std::unique_ptr<SnapshotReader> m_old;
    std::unique_ptr<SnapshotReader> m_new;
    mutable std::unique_ptr<QTemporaryDir> m_pageTemporary;
    mutable QSqlDatabase m_pageDatabase;
    mutable QString m_pageConnection;
    mutable QString m_pageCacheKey;
};
