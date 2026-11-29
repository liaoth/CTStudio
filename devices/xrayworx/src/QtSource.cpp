#include <xrayworx/QtSource.h>

#include <QPointer>
#include <QThread>
#include <QTimer>
#include <deque>
#include <utility>

namespace xrayworx {

struct QtSource::Impl {
    struct Pending {
        quint64 id = 0;
        std::future<Result> future;
    };

    explicit Impl(std::unique_ptr<Backend> backend) : core(std::move(backend)) {}

    Source core;
    QTimer *timer = nullptr;
    quint64 nextId = 0;
    std::deque<Pending> pending;
};

QtSource::QtSource(std::unique_ptr<Backend> backend, QObject *parent)
    : QObject(parent), impl_(std::make_unique<Impl>(std::move(backend))) {
    qRegisterMetaType<Result>();
    qRegisterMetaType<State>();
    qRegisterMetaType<Telemetry>();
    qRegisterMetaType<MaintenanceProgress>();

    impl_->timer = new QTimer(this);
    impl_->timer->setInterval(10);
    connect(impl_->timer, &QTimer::timeout, this, &QtSource::poll);
    impl_->timer->start();
}

QtSource::~QtSource() {
    if (impl_ && impl_->timer) {
        impl_->timer->stop();
    }
}

bool QtSource::onOwnerThread() const {
    return QThread::currentThread() == thread();
}

quint64 QtSource::submit(std::future<Result> future) {
    const auto id = ++impl_->nextId;
    impl_->pending.push_back({id, std::move(future)});
    return id;
}

quint64 QtSource::connectDevice(ConnectionOptions options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.connect(std::move(options)));
}

quint64 QtSource::disconnectDevice() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.disconnect());
}

quint64 QtSource::query() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.query());
}

quint64 QtSource::setParameters(DemandParameters params) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.setParameters(params));
}

quint64 QtSource::runMaintenance(MaintenanceOptions options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.runMaintenance(options));
}

quint64 QtSource::cancelMaintenance() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.cancelMaintenance());
}

quint64 QtSource::requestXRayOn() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.requestXRayOn());
}

quint64 QtSource::requestXRayOff() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.requestXRayOff());
}

quint64 QtSource::resetFault() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.resetFault());
}

Snapshot QtSource::snapshot() const {
    return impl_->core.snapshot();
}

void QtSource::poll() {
    QPointer<QtSource> guard(this);
    std::deque<std::pair<quint64, Result>> completed;
    for (auto it = impl_->pending.begin(); it != impl_->pending.end();) {
        if (it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        Result result;
        try {
            result = it->future.get();
        } catch (const std::exception &ex) {
            result = Result::failure(ErrorCode::InternalError, "command", ex.what());
        }
        completed.emplace_back(it->id, std::move(result));
        it = impl_->pending.erase(it);
    }

    for (const auto &[id, result] : completed) {
        emit commandFinished(id, result);
        if (!guard) return;
    }

    for (int i = 0; i < 32; ++i) {
        auto ev = impl_->core.tryPopEvent();
        if (!ev) break;
        switch (ev->kind) {
        case EventKind::StateChanged:
            emit stateChanged(ev->state);
            break;
        case EventKind::TelemetryUpdated:
            emit telemetryUpdated(impl_->core.snapshot().telemetry);
            break;
        case EventKind::MaintenanceProgress:
            emit maintenanceProgress(ev->maintenance);
            break;
        case EventKind::Flashover: {
            const auto snap = impl_->core.snapshot();
            emit flashoverDetected(snap.telemetry.flashoverCount,
                                   snap.telemetry.isLockingXray);
            break;
        }
        case EventKind::Error:
            emit errorOccurred(ev->result);
            break;
        }
        if (!guard) return;
    }
}

} // namespace xrayworx
