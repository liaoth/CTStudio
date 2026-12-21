#pragma once

#include "acquisition/AcquisitionErrors.h"

#include <QCoreApplication>
#include <QMetaObject>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace ct::detail::panels {

// RAII single-flight async hardware command runner for device panels.
// - Enforces single-flight execution via atomic in-flight state.
// - Guarantees worker thread join on shutdown() and destruction (no detached UAF).
// - Keeps UI completion callbacks strictly on the GUI thread (never copied to or
//   destroyed on the worker thread, even if QCoreApplication is already tearing down).
class AsyncPanelCommand final {
public:
    AsyncPanelCommand() = default;
    ~AsyncPanelCommand() { shutdown(); }

    AsyncPanelCommand(const AsyncPanelCommand &) = delete;
    AsyncPanelCommand &operator=(const AsyncPanelCommand &) = delete;
    AsyncPanelCommand(AsyncPanelCommand &&) = delete;
    AsyncPanelCommand &operator=(AsyncPanelCommand &&) = delete;

    bool isInFlight() const noexcept {
        return inFlight_.load(std::memory_order_acquire);
    }

    bool isSecondaryActive() const noexcept {
        return secondaryActive_.load(std::memory_order_acquire);
    }

    std::shared_ptr<std::atomic<bool>> aliveToken() const noexcept {
        return alive_;
    }

    void requestStop() noexcept {
        alive_->store(false, std::memory_order_release);
    }

    void shutdown() {
        requestStop();
        if (worker_.joinable()) {
            worker_.join();
        }
        onFinishedOnUi_ = {};
        inFlight_.store(false, std::memory_order_release);
        secondaryActive_.store(false, std::memory_order_release);
    }

    // Returns false if another command is already in flight.
    bool start(std::function<acq::CommandResult()> work,
               std::function<void(const acq::CommandResult &)> onFinishedOnUi,
               bool markSecondary = false) {
        if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        alive_->store(true, std::memory_order_release);
        if (markSecondary) {
            secondaryActive_.store(true, std::memory_order_release);
        }
        onFinishedOnUi_ = std::move(onFinishedOnUi);

        auto alive = alive_;
        worker_ = std::thread([this, alive, work = std::move(work), markSecondary]() {
            const auto res = work ? work() : acq::CommandResult::success();
            if (markSecondary) {
                secondaryActive_.store(false, std::memory_order_release);
            }
            inFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        auto cb = std::move(onFinishedOnUi_);
                        onFinishedOnUi_ = {};
                        if (cb) cb(res);
                    },
                    Qt::QueuedConnection);
            }
        });
        return true;
    }

private:
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> inFlight_{false};
    std::atomic<bool> secondaryActive_{false};
    std::thread worker_;
    std::function<void(const acq::CommandResult &)> onFinishedOnUi_;
};

} // namespace ct::detail::panels
