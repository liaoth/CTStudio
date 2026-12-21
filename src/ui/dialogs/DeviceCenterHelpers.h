#pragma once

#include "acquisition/AcquisitionErrors.h"

#include <QCloseEvent>
#include <QCoreApplication>
#include <QDialog>
#include <QFrame>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QString>
#include <QVBoxLayout>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace ct::ui::device_center {

inline QFrame *makeMetricTile(const QString &caption,
                              QLabel **outValue,
                              QLabel **outSub,
                              QWidget *parent) {
    auto *tile = new QFrame(parent);
    tile->setObjectName(QStringLiteral("MetricTile"));
    auto *col = new QVBoxLayout(tile);
    col->setContentsMargins(12, 10, 12, 10);
    col->setSpacing(3);
    auto *lbl = new QLabel(caption, tile);
    lbl->setObjectName(QStringLiteral("MetricTileLabel"));
    auto *val = new QLabel(QStringLiteral("—"), tile);
    val->setObjectName(QStringLiteral("MetricTileValue"));
    auto *sub = new QLabel(QStringLiteral("—"), tile);
    sub->setObjectName(QStringLiteral("MetricTileSub"));
    col->addWidget(lbl);
    col->addWidget(val);
    col->addWidget(sub);
    if (outValue) *outValue = val;
    if (outSub) *outSub = sub;
    return tile;
}

inline QFrame *makeStepPill(const QString &title,
                            const QString &desc,
                            QWidget *parent) {
    auto *pill = new QFrame(parent);
    pill->setObjectName(QStringLiteral("StepPill"));
    auto *col = new QVBoxLayout(pill);
    col->setContentsMargins(10, 7, 10, 7);
    col->setSpacing(2);
    auto *t = new QLabel(title, pill);
    t->setObjectName(QStringLiteral("StepPillTitle"));
    auto *d = new QLabel(desc, pill);
    d->setObjectName(QStringLiteral("StepPillDesc"));
    col->addWidget(t);
    col->addWidget(d);
    return pill;
}

// Shared closeEvent guard for device management centers when an async
// operation, maintenance workflow, or calibration is active.
inline bool confirmCloseWhileBusy(QDialog *dialog,
                                  bool busy,
                                  const QString &title,
                                  const QString &message,
                                  QCloseEvent *event) {
    if (!busy) return true;
    const auto ans = QMessageBox::question(
        dialog,
        title,
        message,
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (ans != QMessageBox::Yes) {
        if (event) event->ignore();
        return false;
    }
    return true;
}

// Unified single-flight async hardware command runner for device panels
// (SourceControlPanel, DetectorAuxPanel, and future S600/DLine panels).
inline void runSingleFlightAsyncOp(std::atomic<bool> &opInFlight,
                                   std::thread &opWorker,
                                   const std::shared_ptr<std::atomic<bool>> &alive,
                                   const QString &alreadyBusyMessage,
                                   const QString &busyMessage,
                                   std::function<acq::CommandResult()> work,
                                   const QString &successMessage,
                                   const std::function<void(const QString &, bool)> &onFeedback,
                                   std::function<void()> onRefreshUi,
                                   std::atomic<bool> *secondaryFlag = nullptr) {
    if (opInFlight.exchange(true, std::memory_order_acq_rel)) {
        if (onFeedback && !alreadyBusyMessage.isEmpty()) {
            onFeedback(alreadyBusyMessage, true);
        }
        return;
    }
    if (opWorker.joinable()) {
        opWorker.join();
    }
    if (secondaryFlag) {
        secondaryFlag->store(true, std::memory_order_release);
    }
    if (onFeedback && !busyMessage.isEmpty()) {
        onFeedback(busyMessage, false);
    }
    if (onRefreshUi) {
        onRefreshUi();
    }

    opWorker = std::thread([alive,
                            &opInFlight,
                            secondaryFlag,
                            work = std::move(work),
                            successMessage,
                            onFeedback,
                            onRefreshUi = std::move(onRefreshUi)]() mutable {
        const auto res = work();
        if (secondaryFlag) {
            secondaryFlag->store(false, std::memory_order_release);
        }
        opInFlight.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [alive, res, successMessage, onFeedback, onRefreshUi = std::move(onRefreshUi)]() {
                    if (!alive || !alive->load(std::memory_order_acquire)) return;
                    if (onFeedback) {
                        onFeedback(
                            res.ok() ? successMessage : QString::fromStdString(res.error.message),
                            !res.ok());
                    }
                    if (onRefreshUi) {
                        onRefreshUi();
                    }
                },
                Qt::QueuedConnection);
        }
    });
}

} // namespace ct::ui::device_center
