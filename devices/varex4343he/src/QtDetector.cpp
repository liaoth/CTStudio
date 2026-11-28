#include <varex4343he/QtDetector.h>

#include <QPointer>
#include <QThread>
#include <QTimer>
#include <deque>
#include <utility>

namespace varex4343he {
struct QtDetector::Impl {
    struct Pending { quint64 id; std::future<Result> future; bool clearFrames = false; };
    explicit Impl(std::unique_ptr<Backend> backend) : core(std::move(backend)) {}
    Detector core;
    QTimer *timer = nullptr;
    quint64 nextId = 0;
    std::deque<Pending> pending;
    std::optional<Frame> frame;
};

QtDetector::QtDetector(std::unique_ptr<Backend> backend, QObject *parent)
    : QObject(parent), impl_(std::make_unique<Impl>(std::move(backend))) {
    qRegisterMetaType<Result>();
    qRegisterMetaType<State>();
    qRegisterMetaType<CalibrationProgress>();
    impl_->timer = new QTimer(this);
    impl_->timer->setInterval(10);
    connect(impl_->timer, &QTimer::timeout, this, &QtDetector::poll);
    impl_->timer->start();
}

QtDetector::~QtDetector() { impl_->timer->stop(); }

bool QtDetector::onOwnerThread() const {
    return QThread::currentThread() == thread();
}

quint64 QtDetector::submit(std::future<Result> future, bool clearFrames) {
    const auto id = ++impl_->nextId;
    impl_->pending.push_back({id, std::move(future), clearFrames});
    return id;
}

quint64 QtDetector::connectDevice(ConnectionOptions options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.connect(std::move(options)));
}
quint64 QtDetector::disconnectDevice() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.disconnect(), true);
}
quint64 QtDetector::query() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.query());
}
quint64 QtDetector::configure(AcquisitionOptions options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.configure(options));
}
quint64 QtDetector::setCorrections(Corrections options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.setCorrections(options));
}
quint64 QtDetector::start() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.start(), true);
}
quint64 QtDetector::trigger() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.trigger());
}
quint64 QtDetector::stop() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.stop());
}
quint64 QtDetector::calibrate(CalibrationOptions options) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.calibrate(options));
}
quint64 QtDetector::confirmXRay(bool enabled) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.confirmXRay(enabled));
}
quint64 QtDetector::cancel() {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.cancel());
}
quint64 QtDetector::exportTemplate(TemplateKind kind, std::filesystem::path package) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.exportTemplate(kind, std::move(package)));
}
quint64 QtDetector::importTemplate(TemplateKind kind, std::filesystem::path package) {
    if (!onOwnerThread()) return 0;
    return submit(impl_->core.importTemplate(kind, std::move(package)));
}
Snapshot QtDetector::snapshot() const { return impl_->core.snapshot(); }

std::optional<Frame> QtDetector::takeLatestFrame() {
    if (!onOwnerThread()) return {};
    return std::exchange(impl_->frame, {});
}

void QtDetector::poll() {
    QPointer<QtDetector> guard(this);
    // Move ready entries before emitting: client slots may submit new commands.
    std::deque<std::pair<quint64, Result>> completed;
    for (auto it = impl_->pending.begin(); it != impl_->pending.end();) {
        if (it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        Result result;
        try { result = it->future.get(); }
        catch (const std::exception &error) {
            result = Result::failure(ErrorCode::InternalError, "command", error.what());
        }
        if (result && it->clearFrames) impl_->frame.reset();
        completed.emplace_back(it->id, std::move(result));
        it = impl_->pending.erase(it);
    }
    for (const auto &[id, result] : completed) {
        emit commandFinished(id, result);
        if (!guard) return;
    }
    for (int count = 0; count < 32; ++count) {
        auto event = impl_->core.waitEvent(std::chrono::milliseconds(0));
        if (!event) break;
        switch (event->kind) {
        case EventKind::StateChanged: emit stateChanged(event->state); break;
        case EventKind::CalibrationProgress: emit calibrationProgress(event->calibration); break;
        case EventKind::Error: emit errorOccurred(event->result); break;
        }
        if (!guard) return;
    }
    if (!impl_->frame) {
        impl_->frame = impl_->core.waitFrame(std::chrono::milliseconds(0));
        if (impl_->frame) emit frameAvailable();
    }
}
} // namespace varex4343he
