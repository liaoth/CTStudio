#pragma once

// Read-only side/bottom panels required by the shell:
//   右侧：射线源、探测器、运动控制
//   底部：设备告警、任务队列（采集日志由 LogPanel 提供）
//
// There is no device backend in this standalone demo. The panels therefore show
// explicit "未接入 / 演示" placeholders instead of inventing device state.

#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

class QLabel;
class QTableWidget;

namespace ct {

class DeviceStatusPanel final : public QWidget {
public:
    DeviceStatusPanel(const QString &title, const QString &subtitle,
                      const QStringList &fields, QWidget *parent = nullptr);

    void setFieldValue(int index, const QString &value);
    void refresh();

private:
    QLabel *lastRefresh_ = nullptr;
    QList<QLabel *> values_;
};

class MotionStatusPanel final : public QWidget {
public:
    explicit MotionStatusPanel(QWidget *parent = nullptr);
    void refresh();

private:
    QLabel *lastRefresh_ = nullptr;
    QTableWidget *axes_ = nullptr;
};

class AlarmPanel final : public QWidget {
public:
    explicit AlarmPanel(QWidget *parent = nullptr);
    void addAlarm(const QString &time, const QString &level, const QString &code,
                  const QString &message);
    void clearAlarms();

private:
    QTableWidget *table_ = nullptr;
    QLabel *emptyLabel_ = nullptr;
    QLabel *countLabel_ = nullptr;
};

class TaskQueuePanel final : public QWidget {
public:
    explicit TaskQueuePanel(QWidget *parent = nullptr);

private:
    QTableWidget *table_ = nullptr;
};

} // namespace ct
