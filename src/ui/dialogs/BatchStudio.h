#pragma once
#include <QRect>
#include <QString>
#include <QStringList>
#include <functional>

class QWidget;
namespace ct::proc {
struct BatchProcessingPlan;
}
namespace ct {

struct BatchTaskHooks {
    std::function<int(const QString &title, int initialPercent, std::function<void()> onCancel)> beginTask;
    std::function<void(int taskId, int percent, const QString &detail)> updateTask;
    std::function<void(int taskId)> finishTask;
    std::function<void(const QString &path)> openInMainWindow;
};

void showBatchStudio(QWidget *parent,
                     int tab,
                     const QStringList &files = {},
                     QRect roi = {},
                     BatchTaskHooks hooks = {});

void showBatchStudioWithPlan(QWidget *parent,
                             int tab,
                             const proc::BatchProcessingPlan &presetPlan,
                             BatchTaskHooks hooks = {});

} // namespace ct
