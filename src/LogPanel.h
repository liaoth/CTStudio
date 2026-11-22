#pragma once

// Live spdlog feed for the bottom "采集日志" dock. Logging can happen on any
// thread; the sink emits a signal and Qt queues it onto the GUI thread.

#include "Logging.h"

#include <QVector>
#include <QWidget>

#include <atomic>
#include <cstddef>
#include <memory>

class QComboBox;
class QLabel;
class QPlainTextEdit;

namespace ct {

class LogPanel final : public QWidget {
    Q_OBJECT
public:
    explicit LogPanel(QWidget *parent = nullptr);
    ~LogPanel() override;

    void setMinimumLevel(ct::logging::Level level);
    ct::logging::Level minimumLevel() const { return minimum_; }
    void clearLog() { clearEntries(); }

signals:
    void entryArrived(int level, const QString &timestamp,
                      const QString &category, const QString &message);

private slots:
    void appendEntry(int level, const QString &timestamp,
                     const QString &category, const QString &message);
    void clearEntries();
    void rebuildView();

private:
    void buildUi();
    bool passesFilter(ct::logging::Level level) const;
    void updateCountLabel();

    QPlainTextEdit *view_ = nullptr;
    QComboBox *levelCombo_ = nullptr;
    QLabel *countLabel_ = nullptr;
    QLabel *fileLabel_ = nullptr;
    QVector<ct::logging::Entry> entries_;
    std::size_t sinkId_ = 0;
    std::shared_ptr<std::atomic_bool> alive_;
    ct::logging::Level minimum_ = ct::logging::Level::Info;
};

} // namespace ct
