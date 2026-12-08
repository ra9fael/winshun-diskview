#include "PendingDeleteQueue.h"

#include <algorithm>

bool PendingDeleteQueue::add(PendingDeleteItem item)
{
    if (item.path.trimmed().isEmpty()) return false;
    const auto duplicate = std::find_if(m_items.cbegin(), m_items.cend(), [&item](const PendingDeleteItem& existing) {
        return QString::compare(existing.path, item.path, Qt::CaseInsensitive) == 0;
    });
    if (duplicate != m_items.cend()) return false;
    item.error.clear();
    m_items.append(std::move(item));
    return true;
}

bool PendingDeleteQueue::remove(const QString& path)
{
    const auto it = std::find_if(m_items.begin(), m_items.end(), [&path](const PendingDeleteItem& item) {
        return QString::compare(item.path, path, Qt::CaseInsensitive) == 0;
    });
    if (it == m_items.end()) return false;
    m_items.erase(it);
    return true;
}

quint64 PendingDeleteQueue::totalBytes() const
{
    quint64 total = 0;
    for (const PendingDeleteItem& item : m_items) total += item.size;
    return total;
}

DeleteBatchResult PendingDeleteQueue::execute(
    const std::function<DeleteOutcome(const PendingDeleteItem&)>& operation)
{
    DeleteBatchResult result;
    QVector<PendingDeleteItem> remaining;
    remaining.reserve(m_items.size());
    for (PendingDeleteItem& item : m_items) {
        const DeleteOutcome outcome = operation(item);
        if (outcome.success) {
            ++result.succeeded;
        } else {
            ++result.failed;
            item.error = outcome.error;
            remaining.append(std::move(item));
        }
    }
    m_items = std::move(remaining);
    return result;
}
