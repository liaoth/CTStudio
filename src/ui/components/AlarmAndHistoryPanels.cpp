#include "AppSettings.h"
#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QLineEdit>
#include <QDesktopServices>
#include <QFileDialog>
#include <QThreadPool>
#include <QPointer>
#include <QMessageBox>
#include <QUrl>
#include <QCoreApplication>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>
#include <cmath>

namespace ct {

// ===========================================================================
// AlarmPanel (Section 11: Acknowledge != Hardware Reset!)
// ===========================================================================

AlarmPanel::AlarmPanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    ui::bindStandardLayout(layout);

    auto *topRow = new QHBoxLayout;
    countLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Active Alarms: %1").arg(0), this);
    countLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    auto *ackBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Acknowledge"), this);
    ackBtn->setProperty("variant", QStringLiteral("secondary"));
    resetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Reset Fault"), this);
    resetBtn_->setProperty("variant", QStringLiteral("secondary"));
    auto *clearHistBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Clear Cleared History"), this);
    clearHistBtn->setProperty("variant", QStringLiteral("secondary"));
    clearHistBtn->setToolTip(QCoreApplication::translate("CtStudio", "Clears resolved alarm history only; active hardware faults remain latched (T23)"));

    topRow->addWidget(countLabel_);
    topRow->addStretch(1);
    topRow->addWidget(ackBtn);
    topRow->addWidget(resetBtn_);
    topRow->addWidget(clearHistBtn);
    layout->addLayout(topRow);

    table_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "ID"),
         QCoreApplication::translate("CtStudio", "Time"),
         QCoreApplication::translate("CtStudio", "Severity"),
         QCoreApplication::translate("CtStudio", "Device"),
         QCoreApplication::translate("CtStudio", "Count"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Alarm Details")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    detail::panels::bindScaledTableColumns(table_, {56, 76, 60, 84, 52, 118}, this);
    layout->addWidget(table_, 1);

    connect(ackBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int row = table_->currentRow();
        if (row < 0) return;
        const auto id = table_->item(row, 0)->text().toULongLong();
        runtime_->alarms().acknowledgeAlarm(id, runtime_->devices().currentUserId());
        refreshFromRuntime();
    });

    connect(resetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        if (opInFlight_.exchange(true, std::memory_order_acq_rel)) return;
        if (opWorker_.joinable()) {
            opWorker_.join();
        }
        ui::setEnabledIfChanged(resetBtn_, false);
        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        opWorker_ = std::thread([this, alive, rt]() {
            const auto res = rt->devices().resetDeviceFaultsAndRecover();
            opInFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        ui::setEnabledIfChanged(resetBtn_, true);
                        if (onStatusFeedback) {
                            onStatusFeedback(
                                res.ok() ? QCoreApplication::translate("CtStudio", "Hardware fault reset completed")
                                         : QString::fromStdString(res.error.message),
                                !res.ok());
                        }
                        refreshFromRuntime();
                    },
                    Qt::QueuedConnection);
            }
        });
    });

    connect(clearHistBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runtime_->alarms().clearInactiveHistory();
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

AlarmPanel::~AlarmPanel() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
}

void AlarmPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto list = runtime_->alarms().alarms();
    const auto activeCnt = runtime_->alarms().activeAlarmCount();
    ui::setTextIfChanged(
        countLabel_,
        QCoreApplication::translate("CtStudio", "Active Alarms: %1 · Total History: %2")
            .arg(activeCnt)
            .arg(list.size()));

    const int n = static_cast<int>(list.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &a = list[list.size() - 1 - static_cast<std::size_t>(i)];
        const QString sev = a.severity == acq::AlarmSeverity::Critical
                                ? QCoreApplication::translate("CtStudio", "Critical")
                                : a.severity == acq::AlarmSeverity::Error
                                      ? QCoreApplication::translate("CtStudio", "Error")
                                      : a.severity == acq::AlarmSeverity::Warning
                                            ? QCoreApplication::translate("CtStudio", "Warning")
                                            : QCoreApplication::translate("CtStudio", "Info");
        const QString state =
            QStringLiteral("%1 · %2")
                .arg(a.active ? QCoreApplication::translate("CtStudio", "Active")
                              : QCoreApplication::translate("CtStudio", "Cleared"),
                     a.acknowledged ? QCoreApplication::translate("CtStudio", "Acknowledged")
                                    : QCoreApplication::translate("CtStudio", "Unacknowledged"));
        ui::setCellTextIfChanged(table_, i, 0, QString::number(a.alarmId));
        ui::setCellTextIfChanged(table_, i, 1, detail::panels::formatEpochTime(a.lastSeen));
        ui::setCellTextIfChanged(table_, i, 2, sev);
        ui::setCellTextIfChanged(table_, i, 3, QString::fromStdString(a.deviceId));
        ui::setCellTextIfChanged(table_, i, 4, QString::number(a.occurrences));
        ui::setCellTextIfChanged(table_, i, 5, state);
        ui::setCellTextIfChanged(table_, i, 6, QString::fromStdString(a.message));
    }
}

// ===========================================================================
// TaskQueuePanel (Live Run Execution & History — No Static DEMO Rows!)
// ===========================================================================

TaskQueuePanel::TaskQueuePanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    ui::bindStandardLayout(layout);

    summaryLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Acquisition History"), this);
    summaryLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    auto *actions=new QHBoxLayout;
    actions->addWidget(summaryLabel_,1);
    auto *open=new QPushButton(QCoreApplication::translate("CtStudio","Open capture folder"),this);
    auto *recover=new QPushButton(QCoreApplication::translate("CtStudio","Retry export"),this);
    actions->addWidget(open);
    actions->addWidget(recover);
    layout->addLayout(actions);
    connect(open,&QPushButton::clicked,this,[this] {
        const auto *item=table_->item(table_->currentRow(),5);
        const auto path=item?item->data(Qt::UserRole).toString():QString();
        auto out=AppSettings::instance().captureOptions();
        if(!path.isEmpty() && QDir(path).exists()) QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        else if(out.prepare()) QDesktopServices::openUrl(QUrl::fromLocalFile(out.root));
    });
    connect(recover,&QPushButton::clicked,this,[this,recover] {
        const auto out=AppSettings::instance().captureOptions();
        const auto folder=QFileDialog::getExistingDirectory(this,
            QCoreApplication::translate("CtStudio","Choose interrupted export folder"),out.root);
        if(folder.isEmpty()) return;
        recover->setEnabled(false);
        QThreadPool::globalInstance()->start([out,folder,button=QPointer<QPushButton>(recover)]{
            QString dest,error;
            try { error=acq::recoverCapture(folder,out,dest); }
            catch(...) {error=QCoreApplication::translate("CtStudio","Export failed");}
            QMetaObject::invokeMethod(QCoreApplication::instance(),[button,dest,error] {
                if(!button) return;
                button->setEnabled(true);
                if(!error.isEmpty()) QMessageBox::warning(button,button->text(),error);
                else QDesktopServices::openUrl(QUrl::fromLocalFile(dest));
            },Qt::QueuedConnection);
        });
    });

    table_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Run ID"),
         QCoreApplication::translate("CtStudio", "Pair"),
         QCoreApplication::translate("CtStudio", "Flow"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Saved / Planned"),
         QCoreApplication::translate("CtStudio", "Path / Termination Reason")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    detail::panels::bindScaledTableColumns(table_, {170, 96, 126, 86, 112}, this);
    layout->addWidget(table_, 1);

    refreshFromRuntime();
}

void TaskQueuePanel::refreshFromRuntime() {
    if (!runtime_) return;
    std::vector<acq::RunSummary> rows;
    if (const auto active = runtime_->acquisition().activeRunSummary()) {
        rows.push_back(*active);
    }
    const auto hist = runtime_->acquisition().runHistory();
    rows.reserve(rows.size() + hist.size());
    for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
        rows.push_back(*it);
    }

    ui::setTextIfChanged(
        summaryLabel_,
        rows.empty()
            ? QCoreApplication::translate("CtStudio", "No acquisition runs")
            : QCoreApplication::translate("CtStudio", "%1 acquisition run(s)").arg(rows.size()));
    ui::setToolTipIfChanged(
        summaryLabel_,
        QString::fromStdWString(runtime_->acquisition().defaultProjectRoot().wstring()));

    const int n = static_cast<int>(rows.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &r = rows[static_cast<std::size_t>(i)];
        ui::setCellTextIfChanged(table_, i, 0, QString::fromStdString(r.runId));
        ui::setCellTextIfChanged(table_, i, 1, detail::panels::friendlyPairName(r.pair));
        ui::setCellTextIfChanged(table_, i, 2, detail::panels::friendlyScanKind(r.kind));
        ui::setCellTextIfChanged(table_, i, 3, detail::panels::friendlyRunState(r.state));
        ui::setCellTextIfChanged(
            table_, i, 4,
            r.kind == acq::ScanKind::AreaPreview && !r.counts.plannedSamples
                ? QCoreApplication::translate("CtStudio", "Live preview · %1 frames").arg(r.counts.receivedSamples)
                : QStringLiteral("%1 / %2")
                .arg(r.counts.persistedSamples)
                .arg(r.counts.plannedSamples));
        const QString tail =
            r.terminationReason.empty()
                ? QString::fromStdWString(r.runDirectory.wstring())
                : QStringLiteral("%1 · %2")
                      .arg(QString::fromStdString(r.terminationReason),
                           QString::fromStdWString(r.runDirectory.wstring()));
        ui::setCellTextIfChanged(table_, i, 5, tail);
        if(auto *item=table_->item(i,5))
            item->setData(Qt::UserRole,QString::fromStdWString(r.runDirectory.wstring()));
    }
}

} // namespace ct
