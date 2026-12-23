#include <varex4343he/Detector.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <thread>
#include <limits>
#include <Windows.h>
#include <cwctype>

namespace varex4343he {
namespace {
using Clock = std::chrono::steady_clock;
Result failure(ErrorCode code, const char *operation, const std::string &message) {
    return Result::failure(code, operation, message);
}
std::filesystem::path uniqueDirectory(const std::filesystem::path &parent) {
    static std::atomic_uint64_t serial{0};
    std::filesystem::create_directories(parent);
    for (int i = 0; i < 100; ++i) {
        auto path = parent / ("varex-stage-" + std::to_string(Clock::now().time_since_epoch().count()) +
                             "-" + std::to_string(++serial));
        if (std::filesystem::create_directory(path)) return path;
    }
    throw std::runtime_error("cannot allocate staging directory");
}
struct ScratchDirectory {
    std::filesystem::path path;
    ~ScratchDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
Result prepareConfiguration(ConnectionOptions &options) {
    if (options.configurationDirectory.empty()) return {};
    const auto source = std::filesystem::canonical(options.configurationDirectory);
    if (options.workingDirectory.empty())
        return failure(ErrorCode::InvalidArgument, "connect", "working directory is required");
    const auto target = std::filesystem::weakly_canonical(options.workingDirectory);
    auto within = [](const auto &child, const auto &parent) {
        auto folded = [](const auto& path) {
            auto value = path.lexically_normal().generic_wstring();
            std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return std::towlower(c); });
            while (value.size() > 3 && value.back() == L'/') value.pop_back();
            return value;
        };
        const auto c = folded(child), p = folded(parent);
        return c == p || c.starts_with(p.back() == L'/' ? p : p + L'/');
    };
    if (within(target, source) || within(source, target))
        return failure(ErrorCode::InvalidArgument, "connect", "source and working directories must not overlap");
    if (!std::filesystem::is_regular_file(source / "HcpConfig.ini"))
        return failure(ErrorCode::InvalidArgument, "connect", "configuration is missing HcpConfig.ini");
    const auto marker = target / ".varex-config-source";
    const auto identity = source.generic_u8string();
    const std::string identityText(identity.begin(), identity.end());
    if (std::filesystem::exists(target) && !std::filesystem::is_empty(target)) {
        std::ifstream input(marker);
        std::string existing;
        std::getline(input, existing);
        if (!input || existing != identityText)
            return failure(ErrorCode::InvalidArgument, "connect", "working directory belongs to another configuration");
    }
    auto reparse = [](const auto& path) {
        const auto attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT);
    };
    // Refuse junctions as well as symbolic links, including existing working files.
    for (const auto& root : {source, target}) {
        if (!std::filesystem::exists(root)) continue;
        if (reparse(root)) return failure(ErrorCode::InvalidArgument, "connect", "configuration root is a reparse point");
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
            if (reparse(entry.path())) return failure(ErrorCode::InvalidArgument, "connect", "configuration contains reparse points");
    }
    for (const auto &entry : std::filesystem::recursive_directory_iterator(source))
        if (entry.is_symlink())
            return failure(ErrorCode::InvalidArgument, "connect", "configuration contains symbolic links");
    std::filesystem::create_directories(target);
    // Record ownership before copying so an interrupted copy can be retried.
    std::ofstream output(marker, std::ios::trunc);
    output << identityText << '\n';
    output.close();
    if (!output) return failure(ErrorCode::IoError, "connect", "cannot write configuration marker");
    std::filesystem::copy(source, target,
        std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing);
    options.workingDirectory = target;
    return {};
}
const ModeInfo *findMode(const DeviceInfo &device, int id) {
    const auto it = std::find_if(device.modes.begin(), device.modes.end(),
        [id](const ModeInfo &mode) { return mode.id == id; });
    return it == device.modes.end() ? nullptr : &*it;
}
}

struct Detector::Impl {
    struct Command { std::function<Result()> run; std::promise<Result> result; };
    std::unique_ptr<Backend> backend;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<Command> commands;
    std::deque<Frame> frames;
    std::deque<Event> events;
    Snapshot published;
    Snapshot current; // Only the worker accesses this.
    std::size_t queueBytes = 0;
    std::uint64_t delivered = 0, dropped = 0, lastSequence = 0;
    bool recording = false; // Protected by mutex, never calls the vendor SDK.
    bool shuttingDown = false;
    std::thread worker;
    Clock::time_point lastFrame;
    bool awaitingFrame = true;
    Clock::time_point calibrationDeadline;
    CalibrationOptions calibrationOptions;

    explicit Impl(std::unique_ptr<Backend> value) : backend(std::move(value)) {
        if (!backend) throw std::invalid_argument("backend is required");
        worker = std::thread([this] { loop(); });
    }
    ~Impl() {
        {
            std::lock_guard lock(mutex);
            shuttingDown = true;
        }
        changed.notify_all();
        worker.join();
    }
    std::future<Result> submit(std::function<Result()> action) {
        Command command{std::move(action), {}};
        auto result = command.result.get_future();
        {
            std::lock_guard lock(mutex);
            if (shuttingDown || commands.size() >= 128) {
                command.result.set_value(failure(ErrorCode::Busy, "submit", "command queue unavailable"));
                return result;
            }
            commands.push_back(std::move(command));
        }
        changed.notify_all();
        return result;
    }
    void enqueueLocked(Event event) {
        if (events.size() >= 128) events.pop_front();
        events.push_back(std::move(event));
    }
    void publish(std::optional<Event> event = {}, std::optional<Event> following = {}) {
        std::lock_guard lock(mutex);
        current.statistics.queuedFrames = frames.size();
        current.statistics.queuedBytes = queueBytes;
        current.statistics.lastSequence = lastSequence;
        current.statistics.recording = recording;
        current.statistics.deliveredFrames = delivered;
        current.statistics.droppedFrames = dropped;
        // A snapshot reader must never see a fault before both associated events are queued.
        if (event) enqueueLocked(std::move(*event));
        if (following) enqueueLocked(std::move(*following));
        published = current;
        changed.notify_all();
    }
    void state(State value, std::optional<Event> following = {}) {
        current.state = value;
        publish(Event{EventKind::StateChanged, value, current.calibration, {}}, std::move(following));
    }
    Result ready(const char *operation) const {
        return current.state == State::Ready ? Result{} :
            failure(ErrorCode::InvalidState, operation, "device must be connected and idle");
    }
    Result cleanup() {
        Result result;
        if (current.state == State::Acquiring) result = backend->stop();
        if (current.state == State::Calibrating) result = backend->cancelCalibration();
        return result;
    }
    void fault(Result result) {
        const auto cleanupResult = cleanup();
        if (!cleanupResult) result.message += "; cleanup native=" + std::to_string(cleanupResult.nativeCode) + " " + cleanupResult.message;
        // Only a local receive overflow with a verified stop and successful device
        // readback is recoverable. Keep the failure visible to the interrupted run.
        if (result.code == ErrorCode::BufferOverflow && cleanupResult &&
            current.state == State::Acquiring && current.acquisition.recoverReceiveOverflow) {
            auto info = current.device;
            const auto verified = backend->query(info);
            if (verified && info.identity == current.device.identity && info.selectedMode == current.device.selectedMode) {
                current.device = std::move(info);
                current.lastError = result;
                state(State::Ready, Event{EventKind::Error, State::Ready, current.calibration, result});
                return;
            }
            result.message += "; verify: " + verified.message;
        }
        current.lastError = result;
        if (current.state == State::Calibrating) current.calibration.stage = CalibrationStage::Failed;
        state(State::Faulted, Event{EventKind::Error, State::Faulted, current.calibration, result});
    }
    void tick() {
        if (current.state == State::Acquiring) {
            std::optional<Frame> frame;
            auto result = backend->pollFrame(frame);
            if (!result) { fault(result); return; }
            if (!frame) {
                if (awaitingFrame && Clock::now() - lastFrame > current.acquisition.frameTimeout)
                    fault(failure(ErrorCode::Timeout, "acquire", "no frame received before deadline"));
                return;
            }
            if (!frame->pixels || frame->width <= 0 || frame->height <= 0 ||
                frame->strideBytes < static_cast<std::size_t>(frame->width) * 2 ||
                frame->strideBytes % 2 != 0 || frame->validBits < 1 || frame->validBits > 16 ||
                frame->pixels->size() / (frame->strideBytes / 2) < static_cast<std::size_t>(frame->height)) {
                fault(failure(ErrorCode::SdkError, "acquire", "invalid frame buffer"));
                return;
            }
            if (frame->sequence <= lastSequence ||
                (current.acquisition.queuePolicy == QueuePolicy::Lossless && frame->sequence != lastSequence + 1)) {
                fault(failure(ErrorCode::FrameLost, "acquire", "non-consecutive frame sequence")); return;
            }
            lastFrame = Clock::now();
            if (current.acquisition.trigger == Trigger::Software) {
                awaitingFrame = false;
            }
            bool overflow = false;
            const auto bytes = frame->pixels->size() * sizeof(std::uint16_t);
            {
                std::lock_guard lock(mutex);
                dropped += frame->sequence - lastSequence - 1;
                lastSequence = frame->sequence;
                const auto &options = current.acquisition;
                if (options.switchablePreview && !recording) {
                    dropped += frames.size();
                    frames.clear();
                    queueBytes = 0;
                } else if (options.queuePolicy == QueuePolicy::LatestPreview && !recording) {
                    while (!frames.empty() && (frames.size() >= options.queueFrames ||
                           bytes > options.queueBytes - queueBytes)) {
                        queueBytes -= frames.front().pixels->size() * 2;
                        frames.pop_front();
                        ++dropped;
                    }
                }
                overflow = frames.size() >= options.queueFrames || bytes > options.queueBytes - queueBytes;
                if (!overflow) {
                    frames.push_back(std::move(*frame));
                    queueBytes += bytes;
                    current.statistics.peakQueuedFrames =
                        std::max(current.statistics.peakQueuedFrames, frames.size());
                } else if (recording && options.switchablePreview && !frames.empty()) {
                    frames.back().recordingOverflowAfter = true;
                    // Preserve the contiguous backlog. The writer stops at the first missing
                    // detector sequence; never publish a discontinuous recording as complete.
                    ++dropped;
                    overflow = false;
                }
            }
            if (overflow) { fault(failure(ErrorCode::BufferOverflow, "acquire", "frame queue capacity exceeded")); return; }
            ++current.statistics.receivedFrames;
            publish();
            if (current.acquisition.frameCount &&
                current.statistics.receivedFrames >= current.acquisition.frameCount) {
                result = backend->stop();
                if (!result) fault(result);
                else state(State::Ready);
            }
        } else if (current.state == State::Calibrating) {
            CalibrationProgress progress;
            auto result = backend->pollCalibration(progress);
            if (!result) { fault(result); return; }
            const auto previous = current.calibration;
            const bool awaitingOperator =
                progress.stage == CalibrationStage::AwaitingXRayOn ||
                progress.stage == CalibrationStage::AwaitingXRayOff;
            if (awaitingOperator ||
                progress.stage != previous.stage ||
                progress.completedFrames != previous.completedFrames) {
                calibrationDeadline = Clock::now() + calibrationOptions.stageTimeout;
            }
            current.calibration = progress;
            if (progress.stage != previous.stage || progress.completedFrames != previous.completedFrames)
                publish(Event{EventKind::CalibrationProgress, current.state, progress, {}});
            if (progress.stage == CalibrationStage::Completed || progress.stage == CalibrationStage::Canceled) {
                if (progress.stage == CalibrationStage::Completed) {
                    if (auto refreshed = backend->query(current.device); !refreshed) { fault(refreshed); return; }
                }
                state(State::Ready);
            }
            else if (progress.stage == CalibrationStage::Failed)
                fault(failure(ErrorCode::SdkError, "calibrate", "calibration failed"));
            else if (Clock::now() >= calibrationDeadline)
                fault(failure(ErrorCode::Timeout, "calibrate", "calibration stage timed out"));
        }
    }
    void loop() {
        for (;;) {
            std::optional<Command> command;
            {
                std::unique_lock lock(mutex);
                changed.wait_for(lock, std::chrono::milliseconds(5),
                    [this] { return shuttingDown || !commands.empty(); });
                if (shuttingDown) {
                    for (auto &pending : commands)
                        pending.result.set_value(failure(ErrorCode::Canceled, "shutdown", "detector is shutting down"));
                    commands.clear();
                    break;
                }
                if (!commands.empty()) {
                    command.emplace(std::move(commands.front()));
                    commands.pop_front();
                }
            }
            try {
                if (command) {
                    auto result = command->run();
                    if (!result) {
                        if (current.state != State::Faulted || current.lastError)
                            current.lastError = result;
                        publish(Event{EventKind::Error, current.state, current.calibration, result});
                    } else publish();
                    command->result.set_value(std::move(result));
                    command.reset();
                }
                tick();
            } catch (const std::filesystem::filesystem_error &exception) {
                auto result = failure(ErrorCode::IoError, "filesystem", exception.what());
                try {
                    if (current.state == State::Acquiring || current.state == State::Calibrating) fault(result);
                    else {
                        if (current.state == State::Connecting) { backend->disconnect(); state(State::Disconnected); }
                        current.lastError = result;
                        publish(Event{EventKind::Error, current.state, current.calibration, result});
                    }
                } catch (...) { current.lastError = result; current.state = State::Faulted; publish(); }
                if (command) command->result.set_value(result);
            } catch (const std::exception &exception) {
                auto result = failure(ErrorCode::InternalError, "worker", exception.what());
                try { fault(result); } catch (...) { current.lastError = result; current.state = State::Faulted; publish(); }
                if (command) command->result.set_value(result);
            } catch (...) {
                auto result = failure(ErrorCode::InternalError, "worker", "unknown backend exception");
                try { fault(result); } catch (...) { current.lastError = result; current.state = State::Faulted; publish(); }
                if (command) command->result.set_value(result);
            }
        }
        try { cleanup(); } catch (...) {}
        try { backend->disconnect(); } catch (...) {}
        // Destroy SDK handles on the same thread as all SDK operations.
        backend.reset();
    }
};

Detector::Detector(std::unique_ptr<Backend> backend) : impl_(std::make_unique<Impl>(std::move(backend))) {}
Detector::~Detector() = default;
std::future<Result> Detector::connect(ConnectionOptions options) {
    return impl_->submit([p = impl_.get(), options = std::move(options)]() mutable {
        if (p->current.state != State::Disconnected)
            return failure(ErrorCode::InvalidState, "connect", "disconnect the previous session first");
        if (options.timeout.count() <= 0) return failure(ErrorCode::InvalidArgument, "connect", "invalid timeout");
        auto result = prepareConfiguration(options);
        if (!result) return result;
        p->state(State::Connecting);
        DeviceInfo info;
        result = p->backend->connect(options, info);
        if (!result) {
            p->backend->disconnect();
            p->state(State::Disconnected);
            return result;
        }
        p->current.device = std::move(info);
        p->current.acquisition = {};
        p->current.acquisition.mode = p->current.device.selectedMode;
        if (const auto* mode = findMode(p->current.device, p->current.device.selectedMode)) {
            if (std::isfinite(mode->nominalFrameRate) && mode->nominalFrameRate > 0)
                p->current.acquisition.frameRate = mode->nominalFrameRate;
            if (!mode->triggers.empty()) p->current.acquisition.trigger = mode->triggers.front();
        }
        p->current.lastError = {};
        p->state(State::Ready);
        return Result{};
    });
}
std::future<Result> Detector::disconnect() {
    return impl_->submit([p = impl_.get()] {
        const auto stopped = p->cleanup();
        auto result = p->backend->disconnect();
        {
            std::lock_guard lock(p->mutex);
            p->frames.clear(); p->queueBytes = 0;
        }
        p->current.device = {};
        p->current.calibration = {};
        p->state(result ? State::Disconnected : State::Faulted);
        return result ? stopped : result;
    });
}
std::future<Result> Detector::query() {
    return impl_->submit([p = impl_.get()] {
        if (auto result = p->ready("query"); !result) return result;
        return p->backend->query(p->current.device);
    });
}
std::future<Result> Detector::configure(AcquisitionOptions options) {
    return impl_->submit([p = impl_.get(), options] {
        if (auto result = p->ready("configure"); !result) return result;
        const auto *mode = findMode(p->current.device, options.mode);
        if (!mode || !std::isfinite(options.frameRate) || options.frameRate <= 0 ||
            (mode->maximumFrameRate > 0 && options.frameRate > mode->maximumFrameRate) ||
            options.queueFrames == 0 || options.queueBytes == 0 || options.frameTimeout.count() <= 0 ||
            (options.queuePolicy != QueuePolicy::Lossless && options.queuePolicy != QueuePolicy::LatestPreview))
            return failure(ErrorCode::InvalidArgument, "configure", "invalid mode, rate, queue capacity or timeout");
        if (std::find(mode->triggers.begin(), mode->triggers.end(), options.trigger) == mode->triggers.end() ||
            (!options.frameCount && !mode->continuous))
            return failure(ErrorCode::Unsupported, "configure", "acquisition not supported by selected mode");
        if (options.exposureTime || (options.binX && *options.binX != mode->binX) ||
            (options.binY && *options.binY != mode->binY) ||
            (options.analogGain && (!std::isfinite(*options.analogGain) ||
                std::abs(*options.analogGain - mode->analogGain) > 1e-6)))
            return failure(ErrorCode::Unsupported, "configure", "binning/gain are mode properties; exposure time is not exposed by this SDK");
        const auto expectedBytes = static_cast<std::uint64_t>(mode->width) * mode->height * 2;
        if (expectedBytes > options.queueBytes)
            return failure(ErrorCode::InvalidArgument, "configure", "byte limit cannot hold one frame");
        DeviceInfo info = p->current.device;
        auto result = p->backend->configure(options, info);
        if (!result) {
            // A vendor call may have changed the mode before failing.
            const auto restored = p->backend->configure(p->current.acquisition, p->current.device);
            if (!restored) p->fault(restored);
            return result;
        }
        p->current.acquisition = options;
        p->current.device = std::move(info);
        return Result{};
    });
}
std::future<Result> Detector::setCorrections(Corrections options) {
    return impl_->submit([p = impl_.get(), options] {
        if (auto result = p->ready("corrections"); !result) return result;
        return p->backend->setCorrections(options);
    });
}
std::future<Result> Detector::start() {
    return impl_->submit([p = impl_.get()] {
        if (auto result = p->ready("start"); !result) return result;
        auto result = p->backend->start(p->current.acquisition);
        if (!result) {
            const auto stopped = p->backend->stop();
            if (!stopped) {
                result.message += "; cleanup native=" + std::to_string(stopped.nativeCode) + " " + stopped.message;
                p->current.lastError = result;
                p->state(State::Faulted);
            }
            return result;
        }
        {
            std::lock_guard lock(p->mutex);
            p->frames.clear(); p->queueBytes = 0; p->delivered = p->dropped = p->lastSequence = 0;
            p->recording = false;
        }
        p->current.statistics = {};
        p->current.lastError = {};
        p->lastFrame = Clock::now();
        p->awaitingFrame = (p->current.acquisition.trigger != Trigger::Software);
        p->state(State::Acquiring);
        return Result{};
    });
}
std::future<Result> Detector::trigger() {
    return impl_->submit([p = impl_.get()] {
        if (p->current.state != State::Acquiring || p->current.acquisition.trigger != Trigger::Software)
            return failure(ErrorCode::InvalidState, "trigger", "software-triggered acquisition is not active");
        auto res = p->backend->trigger();
        if (res) {
            p->lastFrame = Clock::now();
            p->awaitingFrame = true;
        }
        return res;
    });
}
std::uint64_t Detector::setLiveRecording(bool enabled) {
    std::lock_guard lock(impl_->mutex);
    const auto &s = impl_->published;
    if (s.state != State::Acquiring || !s.acquisition.switchablePreview ||
        s.acquisition.frameCount || s.acquisition.queuePolicy != QueuePolicy::LatestPreview)
        return 0;
    if (impl_->recording != enabled) {
        impl_->recording = enabled;
        impl_->dropped += impl_->frames.size();
        impl_->frames.clear();
        impl_->queueBytes = 0;
    }
    return impl_->lastSequence + 1;
}

std::future<Result> Detector::stop() {
    return impl_->submit([p = impl_.get()] {
        if (p->current.state == State::Ready || p->current.state == State::Disconnected) return Result{};
        if (p->current.state == State::Faulted && !p->current.lastError)
            return p->current.lastError;
        if (p->current.state != State::Acquiring)
            return failure(ErrorCode::InvalidState, "stop", "calibration requires cancel");
        auto result = p->backend->stop();
        if (!result) {
            result.message = "停止状态未知，" + result.message;
            p->current.lastError = result;
        }
        {
            std::lock_guard lock(p->mutex);
            p->recording = false;
        }
        p->state(result ? State::Ready : State::Faulted);
        return result;
    });
}
std::future<Result> Detector::calibrate(CalibrationOptions options) {
    return impl_->submit([p = impl_.get(), options] {
        if (auto result = p->ready("calibrate"); !result) return result;
        if (options.frames <= 0 || options.stageTimeout.count() <= 0 ||
            (options.kind != CalibrationKind::Offset && options.kind != CalibrationKind::Gain))
            return failure(ErrorCode::InvalidArgument, "calibrate", "invalid calibration frames or timeout");
        auto result = p->backend->beginCalibration(options);
        if (!result) {
            const auto canceled = p->backend->cancelCalibration();
            if (!canceled) p->fault(canceled);
            return result;
        }
        p->calibrationOptions = options;
        p->current.calibration = {CalibrationStage::Preparing, 0, options.frames};
        p->calibrationDeadline = Clock::now() + options.stageTimeout;
        p->state(State::Calibrating);
        return Result{};
    });
}
std::future<Result> Detector::confirmXRay(bool enabled) {
    return impl_->submit([p = impl_.get(), enabled] {
        const auto expected = enabled ? CalibrationStage::AwaitingXRayOn : CalibrationStage::AwaitingXRayOff;
        if (p->current.state != State::Calibrating || p->current.calibration.stage != expected)
            return failure(ErrorCode::InvalidState, "confirmXRay", "confirmation is not expected in this stage");
        return p->backend->confirmXRay(enabled);
    });
}
std::future<Result> Detector::cancel() {
    return impl_->submit([p = impl_.get()] {
        if (p->current.state == State::Ready || p->current.state == State::Disconnected) return Result{};
        auto result = p->cleanup();
        if (p->current.state == State::Calibrating) {
            p->current.calibration.stage = result ? CalibrationStage::Canceled : CalibrationStage::Failed;
            p->publish(Event{EventKind::CalibrationProgress, p->current.state, p->current.calibration, result});
        }
        if (p->current.state != State::Faulted) p->state(result ? State::Ready : State::Faulted);
        return result;
    });
}
Snapshot Detector::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    auto result = impl_->published;
    result.statistics.queuedFrames = impl_->frames.size();
    result.statistics.queuedBytes = impl_->queueBytes;
    result.statistics.deliveredFrames = impl_->delivered;
    result.statistics.droppedFrames = impl_->dropped;
    result.statistics.recording = impl_->recording;
    result.statistics.lastSequence = impl_->lastSequence;
    return result;
}
std::optional<Frame> Detector::waitFrame(std::chrono::milliseconds timeout) {
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait_for(lock, timeout, [this] {
        return !impl_->frames.empty() || impl_->shuttingDown ||
            impl_->published.state != State::Acquiring;
    });
    if (impl_->frames.empty()) return {};
    auto frame = std::move(impl_->frames.front());
    impl_->frames.pop_front();
    impl_->queueBytes -= frame.pixels->size() * 2;
    ++impl_->delivered;
    return frame;
}
std::optional<Event> Detector::waitEvent(std::chrono::milliseconds timeout) {
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait_for(lock, timeout, [this] { return !impl_->events.empty() || impl_->shuttingDown; });
    if (impl_->events.empty()) return {};
    auto event = std::move(impl_->events.front());
    impl_->events.pop_front();
    return event;
}

namespace {
struct Manifest {
    std::string identity;
    int mode = 0, width = 0, height = 0, kind = 0;
    std::uint64_t bytes = 0;
};
Result readManifest(const std::filesystem::path &package, Manifest &manifest) {
    if (std::filesystem::is_symlink(package) ||
        std::filesystem::is_symlink(package / "manifest.txt") ||
        std::filesystem::is_symlink(package / "template.bin"))
        return failure(ErrorCode::TemplateMismatch, "template", "symbolic links are not accepted");
    std::ifstream input(package / "manifest.txt");
    std::string magic;
    int version = 0;
    input >> magic >> version >> std::quoted(manifest.identity) >> manifest.mode >>
        manifest.width >> manifest.height >> manifest.kind >> manifest.bytes;
    if (!input || magic != "VAREX4343HE-TEMPLATE" || version != 1 ||
        manifest.bytes == 0 || manifest.bytes != std::filesystem::file_size(package / "template.bin"))
        return failure(ErrorCode::TemplateMismatch, "template", "invalid template manifest or size");
    return {};
}
}
std::future<Result> Detector::exportTemplate(TemplateKind kind, std::filesystem::path package) {
    return impl_->submit([p = impl_.get(), kind, package = std::move(package)] {
        if (auto result = p->ready("exportTemplate"); !result) return result;
        const auto *mode = findMode(p->current.device, p->current.device.selectedMode);
        if (!mode || package.empty()) return failure(ErrorCode::InvalidArgument, "exportTemplate", "invalid package or mode");
        if (std::filesystem::exists(package))
            return failure(ErrorCode::IoError, "exportTemplate", "destination already exists; choose a new package directory");
        const auto destination = std::filesystem::absolute(package);
        ScratchDirectory scratch{uniqueDirectory(destination.parent_path())};
        auto result = p->backend->exportTemplate(kind, scratch.path / "template.bin");
        if (!result) return result;
        std::ofstream manifest(scratch.path / "manifest.txt");
        manifest << "VAREX4343HE-TEMPLATE 1\n" << std::quoted(p->current.device.identity) << '\n'
                 << mode->id << ' ' << mode->width << ' ' << mode->height << ' '
                 << static_cast<int>(kind) << ' ' << std::filesystem::file_size(scratch.path / "template.bin") << '\n';
        manifest.close();
        if (!manifest) return failure(ErrorCode::IoError, "exportTemplate", "cannot write template manifest");
        // Publish the finished directory only. A temporary Windows handle on any
        // child can deny the rename. Never repeat the SDK export or replace a target.
        for (unsigned attempt = 0; ; ++attempt) {
            if (MoveFileW(scratch.path.c_str(), destination.c_str())) return Result{};
            const auto code = GetLastError();
            if (attempt == 5 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION))
                return Result::failure(ErrorCode::IoError, "exportTemplate",
                                       "cannot publish template directory", static_cast<int>(code));
            std::this_thread::sleep_for(std::chrono::milliseconds(5u << attempt));
        }
    });
}
std::future<Result> Detector::importTemplate(TemplateKind kind, std::filesystem::path package) {
    return impl_->submit([p = impl_.get(), kind, package = std::move(package)] {
        if (auto result = p->ready("importTemplate"); !result) return result;
        Manifest manifest;
        auto result = readManifest(package, manifest);
        if (!result) return result;
        const auto *mode = findMode(p->current.device, p->current.device.selectedMode);
        if (!mode || manifest.identity != p->current.device.identity || manifest.mode != mode->id ||
            manifest.width != mode->width || manifest.height != mode->height || manifest.kind != static_cast<int>(kind))
            return failure(ErrorCode::TemplateMismatch, "importTemplate", "template belongs to another detector, mode or kind");
        ScratchDirectory scratch{uniqueDirectory(std::filesystem::temp_directory_path())};
        const auto backup = scratch.path / "previous.bin";
        result = p->backend->exportTemplate(kind, backup);
        if (!result) return result; // Refuse destructive replacement without a valid backup.
        const auto incoming = scratch.path / "incoming.bin";
        std::filesystem::copy_file(package / "template.bin", incoming);
        auto apply = [&](const auto& path) {
            try { return p->backend->importTemplate(kind, path); }
            catch (const std::exception& error) { return failure(ErrorCode::IoError, "importTemplate", error.what()); }
            catch (...) { return failure(ErrorCode::InternalError, "importTemplate", "backend threw during template reload"); }
        };
        result = apply(incoming);
        if (!result) {
            const auto restored = apply(backup);
            if (!restored) {
                // Preserve recovery evidence when the SDK cannot restore its own data.
                const auto retained = scratch.path;
                scratch.path.clear();
                result.message += "; rollback failed; backup retained at " + retained.string();
                p->fault(result);
            }
        }
        return result;
    });
}
} // namespace varex4343he
