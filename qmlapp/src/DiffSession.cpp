#include "DiffSession.h"

#include <algorithm>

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

} // namespace

QString DiffSession::normalizeRoot(QString root)
{
    root.replace('/', '\\');
    while (root.size() > 3 && root.endsWith('\\')) root.chop(1);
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
    m_old.reset();
    m_new.reset();
    m_oldInfo = {};
    m_newInfo = {};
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
    return true;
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
                                  QString* error) const
{
    qint64 parentId = 1;
    const QString normalized = normalizePath(path);
    if (normalized.isEmpty()) return parentId;
    for (const QString& part : normalized.split('/', Qt::SkipEmptyParts)) {
        const QVector<SnapshotEntry> entries = reader.children(parentId, error);
        const SnapshotEntry* entry = findByName(entries, part);
        if (!entry || !entry->isDirectory) {
            if (error) *error = QStringLiteral("comparison directory was not found: %1").arg(path);
            return -1;
        }
        parentId = entry->id;
    }
    return parentId;
}

QVector<DiffNode> DiffSession::compareEntries(const QVector<SnapshotEntry>& oldEntries,
                                              const QVector<SnapshotEntry>& newEntries,
                                              const QString& parentPath, const DiffQuery& query,
                                              QString* error) const
{
    QVector<DiffNode> nodes;
    for (const SnapshotEntry& oldEntry : oldEntries) {
        const SnapshotEntry* newEntry = findByName(newEntries, oldEntry.name);
        SnapshotEntry oldCopy = oldEntry;
        oldCopy.hasChildren = oldEntry.isDirectory && m_old->hasChildren(oldEntry.id, error);
        if (error && !error->isEmpty()) return {};
        if (newEntry) {
            SnapshotEntry newCopy = *newEntry;
            newCopy.hasChildren = newEntry->isDirectory && m_new->hasChildren(newEntry->id, error);
            if (error && !error->isEmpty()) return {};
            DiffNode node = makeNode(childPath(parentPath, oldEntry.name), oldEntry.name,
                                     &oldCopy, &newCopy);
            if (matches(node, query)) nodes.append(std::move(node));
        } else {
            DiffNode node = makeNode(childPath(parentPath, oldEntry.name), oldEntry.name,
                                     &oldCopy, nullptr);
            if (matches(node, query)) nodes.append(std::move(node));
        }
    }
    for (const SnapshotEntry& newEntry : newEntries) {
        if (findByName(oldEntries, newEntry.name)) continue;
        SnapshotEntry newCopy = newEntry;
        newCopy.hasChildren = newEntry.isDirectory && m_new->hasChildren(newEntry.id, error);
        if (error && !error->isEmpty()) return {};
        DiffNode node = makeNode(childPath(parentPath, newEntry.name), newEntry.name,
                                 nullptr, &newCopy);
        if (matches(node, query)) nodes.append(std::move(node));
    }
    sortNodes(nodes, query.sort);
    return nodes;
}

QVector<DiffNode> DiffSession::children(const QString& parentPath, const DiffQuery& query,
                                        QString* error) const
{
    if (error) error->clear();
    if (!isOpen()) {
        if (error) *error = QStringLiteral("comparison is not open");
        return {};
    }
    const qint64 oldId = findDirectory(*m_old, parentPath, error);
    if (oldId < 0 && !parentPath.isEmpty()) {
        if (error) error->clear();
    }
    const qint64 newId = findDirectory(*m_new, parentPath, error);
    if (newId < 0 && !parentPath.isEmpty()) {
        if (error) error->clear();
    }
    const QVector<SnapshotEntry> oldEntries = oldId >= 0 ? m_old->children(oldId, error) : QVector<SnapshotEntry>{};
    if (error && !error->isEmpty()) return {};
    const QVector<SnapshotEntry> newEntries = newId >= 0 ? m_new->children(newId, error) : QVector<SnapshotEntry>{};
    if (error && !error->isEmpty()) return {};
    return compareEntries(oldEntries, newEntries, normalizePath(parentPath), query, error);
}

QVector<DiffNode> DiffSession::search(const QString& text, const DiffQuery& query,
                                      QString* error) const
{
    if (error) error->clear();
    if (!isOpen()) {
        if (error) *error = QStringLiteral("comparison is not open");
        return {};
    }
    const QVector<SnapshotEntry> oldEntries = m_old->allEntries(error);
    if (error && !error->isEmpty()) return {};
    const QVector<SnapshotEntry> newEntries = m_new->allEntries(error);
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
    QVector<DiffNode> result;
    for (const SnapshotEntry& oldEntry : oldEntries) {
        if (oldEntry.id == 1) continue;
        const int oldIndex = static_cast<int>(oldEntry.id - 1);
        const QString path = oldPaths.value(oldIndex);
        const SnapshotEntry* newEntry = nullptr;
        for (const SnapshotEntry& candidate : newEntries) {
            const int index = static_cast<int>(candidate.id - 1);
            if (index >= 0 && index < newPaths.size() && QString::compare(newPaths.at(index), path, Qt::CaseInsensitive) == 0) {
                newEntry = &candidate;
                break;
            }
        }
        DiffNode node = makeNode(path, oldEntry.name, &oldEntry, newEntry);
        if (matches(node, DiffQuery {query.kinds, query.sort, text})) result.append(std::move(node));
    }
    for (const SnapshotEntry& newEntry : newEntries) {
        if (newEntry.id == 1) continue;
        const int newIndex = static_cast<int>(newEntry.id - 1);
        const QString path = newPaths.value(newIndex);
        bool exists = false;
        for (const SnapshotEntry& oldEntry : oldEntries) {
            const int index = static_cast<int>(oldEntry.id - 1);
            if (index >= 0 && index < oldPaths.size() && QString::compare(oldPaths.at(index), path, Qt::CaseInsensitive) == 0) {
                exists = true;
                break;
            }
        }
        if (exists) continue;
        DiffNode node = makeNode(path, newEntry.name, nullptr, &newEntry);
        if (matches(node, DiffQuery {query.kinds, query.sort, text})) result.append(std::move(node));
    }
    sortNodes(result, query.sort);
    return result;
}
