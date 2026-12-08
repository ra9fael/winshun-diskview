#pragma once

#include <QString>
#include <QVector>

#include <functional>

struct PendingDeleteItem {
    QString path;
    bool isDirectory = false;
    quint64 size = 0;
    QString error;
};

struct DeleteOutcome {
    bool success = false;
    QString error;

    static DeleteOutcome Success() { return {true, {}}; }
    static DeleteOutcome Failure(QString message) { return {false, std::move(message)}; }
};

struct DeleteBatchResult {
    int succeeded = 0;
    int failed = 0;
};

class PendingDeleteQueue {
public:
    bool add(PendingDeleteItem item);
    bool remove(const QString& path);
    void clear() { m_items.clear(); }

    quint64 totalBytes() const;
    const QVector<PendingDeleteItem>& items() const { return m_items; }

    DeleteBatchResult execute(const std::function<DeleteOutcome(const PendingDeleteItem&)>& operation);

private:
    QVector<PendingDeleteItem> m_items;
};
