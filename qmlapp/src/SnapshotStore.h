#pragma once

#include "ScanTree.h"

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <functional>
#include <limits>

struct SnapshotWriteInfo {
    QString root;
    qint64 scannedAt = 0;
    quint64 totalSize = 0;
    quint64 fileCount = 0;
    quint64 dirCount = 0;
    QStringList skippedPaths;
    bool fastScan = false;
};

struct SnapshotInfo {
    QString path;
    QString root;
    qint64 scannedAt = 0;
    quint64 totalSize = 0;
    quint64 fileCount = 0;
    quint64 dirCount = 0;
    QStringList skippedPaths;
    bool fastScan = false;
    int formatVersion = 1;
};

struct SnapshotEntry {
    qint64 id = 0;
    qint64 parentId = 0;
    QString name;
    quint64 size = 0;
    bool isDirectory = false;
    quint32 modified = 0;
    quint32 attributes = 0;
    bool hasChildren = false;
};

class SnapshotReader {
public:
    ~SnapshotReader();

    SnapshotReader(const SnapshotReader&) = delete;
    SnapshotReader& operator=(const SnapshotReader&) = delete;

    QVector<SnapshotEntry> children(qint64 parentId, QString* error = nullptr,
                                    const std::function<bool()>& cancelled = {}) const;
    bool forEachChild(qint64 parentId, const std::function<bool(const SnapshotEntry&)>& visitor,
                      QString* error = nullptr,
                      const std::function<bool()>& cancelled = {}) const;
    bool hasChildren(qint64 parentId, QString* error = nullptr) const;
    QVector<SnapshotEntry> allEntries(QString* error = nullptr,
                                      const std::function<bool()>& cancelled = {}) const;
    bool forEachEntry(const std::function<bool(const SnapshotEntry&)>& visitor,
                      QString* error = nullptr,
                      const std::function<bool()>& cancelled = {}) const;
    bool loadFlat(FlatTree* tree, const std::function<bool()>& cancelled = {},
                  QString* error = nullptr, qint64 maximumEntries = std::numeric_limits<qint64>::max(),
                  qint64* actualEntries = nullptr) const;

private:
    friend class SnapshotStore;
    SnapshotReader(QString path, QString connectionName);

    QString m_path;
    QString m_connectionName;
};

class SnapshotStore {
public:
    explicit SnapshotStore(QString directory);

    QString save(const FlatTree& tree, const SnapshotWriteInfo& info, QString* error = nullptr,
                 const std::function<void(qint64, qint64)>& progress = {});
    bool load(const QString& path, FlatTree* tree, SnapshotInfo* info = nullptr,
              QString* error = nullptr, const std::function<bool()>& cancelled = {},
              qint64 maximumEntries = std::numeric_limits<qint64>::max(),
              qint64* actualEntries = nullptr) const;
    bool readInfo(const QString& path, SnapshotInfo* info, QString* error = nullptr) const;
    bool ensureChildIndex(const QString& path, QString* error = nullptr) const;
    std::unique_ptr<SnapshotReader> open(const QString& path, QString* error = nullptr) const;
    QVector<SnapshotInfo> list(QString* error = nullptr) const;
    bool remove(const QString& path, QString* error = nullptr) const;

    QString directory() const { return m_directory; }

private:
    static QString connectionName();
    static QString rootLabel(const QString& root);
    static bool readInfoFromDatabase(const QString& path, SnapshotInfo* info, QString* error);

    QString m_directory;
};
