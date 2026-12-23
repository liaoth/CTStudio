#include <varex4343he/Detector.h>
#include <Windows.h>
#include <atomic>
#include <cmath>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace varex4343he;
using namespace std::chrono_literals;
namespace {
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
Result result(std::future<Result> future) {
    require(future.wait_for(2s) == std::future_status::ready, "command timed out");
    return future.get();
}
void ok(std::future<Result> future) {
    const auto value = result(std::move(future));
    if (!value) throw std::runtime_error(value.operation + ": " + value.message);
}
void error(std::future<Result> future, ErrorCode code) { require(result(std::move(future)).code == code, "unexpected error code"); }
template<class F> void until(F predicate, std::chrono::milliseconds timeout = 1500ms) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        require(std::chrono::steady_clock::now() < end, "condition timed out");
        std::this_thread::sleep_for(2ms);
    }
}
struct Temp {
    std::filesystem::path path;
    Temp() {
        static std::atomic_uint counter{0};
        path = std::filesystem::temp_directory_path() / ("varex-core-test-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(++counter));
        std::filesystem::create_directories(path);
    }
    ~Temp() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
AcquisitionOptions fast(std::uint64_t count = 0) {
    AcquisitionOptions a; a.frameRate = 100; a.frameCount = count; a.queueFrames = 16; return a;
}
void connected(Detector& d) { ok(d.connect({})); require(d.snapshot().state == State::Ready, "not ready"); }
void fault(Detector& d, ErrorCode code) {
    until([&] { return d.snapshot().state == State::Faulted; });
    require(d.snapshot().lastError.code == code, "wrong fault");
}
struct Trace {
    std::mutex mutex;
    std::thread::id worker;
    bool wrongThread = false, destroyed = false;
    unsigned importCalls = 0, stopCalls = 0, cancelCalls = 0, disconnectCalls = 0;
    int failImports = 0;
    bool throwFilesystemOnPoll = false, throwOnStop = false;
    std::vector<std::filesystem::path> importPaths;
    std::function<void(const std::filesystem::path&)> afterExport;
    void visit() { std::lock_guard lock(mutex); if (worker == std::thread::id{}) worker = std::this_thread::get_id(); else wrongThread |= worker != std::this_thread::get_id(); }
};
class Observed final : public Backend {
    std::shared_ptr<Trace> trace;
    std::unique_ptr<Backend> delegate = makeSimulatedBackend();
public:
    explicit Observed(std::shared_ptr<Trace> t) : trace(std::move(t)) {}
    ~Observed() override { trace->visit(); trace->destroyed = true; }
    Result connect(const ConnectionOptions& o, DeviceInfo& i) override { trace->visit(); return delegate->connect(o, i); }
    Result disconnect() override { trace->visit(); ++trace->disconnectCalls; return delegate->disconnect(); }
    Result query(DeviceInfo& i) override { trace->visit(); return delegate->query(i); }
    Result configure(const AcquisitionOptions& o, DeviceInfo& i) override { trace->visit(); return delegate->configure(o, i); }
    Result setCorrections(const Corrections& o) override { trace->visit(); return delegate->setCorrections(o); }
    Result start(const AcquisitionOptions& o) override { trace->visit(); return delegate->start(o); }
    Result pollFrame(std::optional<Frame>& f) override {
        trace->visit();
        if (trace->throwFilesystemOnPoll)
            throw std::filesystem::filesystem_error("injected acquisition IO failure", std::make_error_code(std::errc::io_error));
        return delegate->pollFrame(f);
    }
    Result trigger() override { trace->visit(); return delegate->trigger(); }
    Result stop() override {
        trace->visit(); ++trace->stopCalls;
        if (trace->throwOnStop) throw std::runtime_error("injected cleanup failure");
        return delegate->stop();
    }
    Result beginCalibration(const CalibrationOptions& o) override { trace->visit(); return delegate->beginCalibration(o); }
    Result pollCalibration(CalibrationProgress& p) override { trace->visit(); return delegate->pollCalibration(p); }
    Result confirmXRay(bool enabled) override { trace->visit(); return delegate->confirmXRay(enabled); }
    Result cancelCalibration() override { trace->visit(); ++trace->cancelCalls; return delegate->cancelCalibration(); }
    Result exportTemplate(TemplateKind k, const std::filesystem::path& p) override {
        trace->visit();
        const auto r = delegate->exportTemplate(k, p);
        if (r && trace->afterExport) trace->afterExport(p);
        return r;
    }
    Result importTemplate(TemplateKind k, const std::filesystem::path& p) override {
        trace->visit(); ++trace->importCalls; trace->importPaths.push_back(p);
        if (trace->failImports > 0) { --trace->failImports; return Result::failure(ErrorCode::SdkError, "injectImport", "injected reload failure"); }
        return delegate->importTemplate(k, p);
    }
};
struct Suite {
    int passed = 0, failed = 0;
    void test(const char* name, const std::function<void()>& body) {
        try { body(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    }
};
}
int main() {
    Suite suite;
    suite.test("connection failure returns disconnected and permits retry", [] {
        SimulatedOptions o; o.failConnect = true; Detector d(makeSimulatedBackend(o));
        error(d.connect({}), ErrorCode::Disconnected); require(d.snapshot().state == State::Disconnected, "failure state");
        error(d.connect({}), ErrorCode::Disconnected);
    });
    suite.test("connection and operation state guards", [] {
        Detector d(makeSimulatedBackend()); error(d.start(), ErrorCode::InvalidState); connected(d);
        error(d.connect({}), ErrorCode::InvalidState); ok(d.query()); ok(d.setCorrections({false, false, false}));
        auto a = fast(); a.trigger = Trigger::Software; ok(d.configure(a)); ok(d.start());
        error(d.start(), ErrorCode::InvalidState); error(d.configure(a), ErrorCode::InvalidState);
        error(d.calibrate({}), ErrorCode::InvalidState); ok(d.stop()); ok(d.stop()); ok(d.disconnect()); ok(d.disconnect());
    });
    suite.test("invalid acquisition parameters do not change ready state", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        auto a = fast(); a.mode = 99; error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.frameRate = std::numeric_limits<double>::quiet_NaN(); error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.frameRate = 101; error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.queueFrames = 0; error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.queueBytes = 2; error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.frameTimeout = 0ms; error(d.configure(a), ErrorCode::InvalidArgument);
        a = fast(); a.exposureTime = 1ms; error(d.configure(a), ErrorCode::Unsupported);
        a = fast(); a.binX = 5; error(d.configure(a), ErrorCode::Unsupported);
        a = fast(); a.binY = 5; error(d.configure(a), ErrorCode::Unsupported);
        a = fast(); a.analogGain = 2; error(d.configure(a), ErrorCode::Unsupported);
        require(d.snapshot().state == State::Ready, "invalid config changed state");
    });
    suite.test("single frame completes and independent pixels outlive detector", [] {
        std::optional<Frame> retained;
        { Detector d(makeSimulatedBackend()); connected(d); ok(d.configure(fast(1))); ok(d.start());
          retained = d.waitFrame(1s); require(retained.has_value(), "missing single frame");
          until([&] { return d.snapshot().state == State::Ready; });
          require(!d.waitFrame(0ms), "extra single frame"); ok(d.disconnect()); }
        require(retained->width == 64 && retained->height == 48 && retained->strideBytes == 128, "frame metadata");
        require(retained->pixels && retained->pixels->at(0) == 1 && retained->pixels->at(1) == 2, "frame ownership");
    });
    suite.test("finite acquisition delivers ordered independent frames", [] {
        Detector d(makeSimulatedBackend()); connected(d); ok(d.configure(fast(4))); ok(d.start());
        for (unsigned i = 1; i <= 4; ++i) { auto f = d.waitFrame(1s); require(f && f->sequence == i && f->pixels->at(0) == i, "sequence mismatch"); }
        until([&] { return d.snapshot().state == State::Ready; });
        require(d.snapshot().statistics.receivedFrames == 4 && d.snapshot().statistics.deliveredFrames == 4, "frame statistics");
    });
    suite.test("software trigger waits and delivers only after trigger", [] {
        Detector d(makeSimulatedBackend()); connected(d); auto a = fast(1); a.trigger = Trigger::Software;
        ok(d.configure(a)); ok(d.start()); require(!d.waitFrame(30ms), "untriggered frame"); ok(d.trigger());
        require(d.waitFrame(1s).has_value(), "missing triggered frame"); until([&] { return d.snapshot().state == State::Ready; });
        error(d.trigger(), ErrorCode::InvalidState);
    });
    suite.test("verified local overflow preserves cause and permits a new run", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        auto a = fast(); a.queueFrames = 1; a.recoverReceiveOverflow = true;
        ok(d.configure(a)); ok(d.start());
        until([&] { return d.snapshot().state == State::Ready; });
        require(d.snapshot().lastError.code == ErrorCode::BufferOverflow, "lost local overflow");
        ok(d.stop());
        require(d.snapshot().lastError.code == ErrorCode::BufferOverflow, "stop overwrote first fault");
        ok(d.configure(fast(1))); ok(d.start());
        require(bool(d.waitFrame(1s)), "cannot capture after overflow");
        ok(d.stop());
    });
    suite.test("recording boundary is atomic and preview consumes only newest", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        auto a = fast(); a.queuePolicy = QueuePolicy::LatestPreview;
        a.queueFrames = 8; a.switchablePreview = true;
        ok(d.configure(a)); ok(d.start());
        until([&] { return d.snapshot().statistics.receivedFrames >= 5; });
        require(d.snapshot().statistics.queuedFrames == 1, "preview latency");
        for(int pass=0;pass<4;++pass) {
            const auto first = d.setLiveRecording(true);
            require(first > 0, "switch failed");
            until([&] { return d.snapshot().statistics.queuedFrames >= 3; });
            for(int n=0;n<3;++n) {
                auto f=d.waitFrame(1s);
                require(f && f->sequence==first+n, "recording gap");
            }
            require(d.setLiveRecording(false)>0, "cannot revert to preview");
        }
        ok(d.stop());
        require(!d.setLiveRecording(true), "late recording after stop");
    });
    suite.test("recording overrun marks last contiguous frame and leaves preview connected", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        auto a = fast(); a.queuePolicy = QueuePolicy::LatestPreview;
        a.queueFrames = 2; a.switchablePreview = true;
        ok(d.configure(a)); ok(d.start());
        const auto first = d.setLiveRecording(true);
        until([&] { return d.snapshot().statistics.receivedFrames >= first + 2; });
        auto f = d.waitFrame(1s); auto g = d.waitFrame(1s);
        require(f && g && f->sequence == first && g->sequence == first+1 &&
                !f->recordingOverflowAfter && g->recordingOverflowAfter, "overflow boundary missing");
        require(d.setLiveRecording(false) && d.waitFrame(1s), "preview interrupted");
        ok(d.stop());
    });
    suite.test("disconnect diagnostic survives repeated stop", [] {
        SimulatedOptions s; s.disconnectAfterFrames = 1;
        Detector d(makeSimulatedBackend(s)); connected(d); ok(d.configure(fast())); ok(d.start());
        fault(d, ErrorCode::Disconnected);
        error(d.stop(), ErrorCode::Disconnected);
        require(d.snapshot().lastError.code==ErrorCode::Disconnected, "disconnect cause lost");
        ok(d.disconnect());
    });
    suite.test("lossless slow consumer faults at bounded capacity", [] {
        Detector d(makeSimulatedBackend()); connected(d); auto a = fast(); a.queueFrames = 1; a.queueBytes = 64 * 48 * 2;
        ok(d.configure(a)); ok(d.start()); fault(d, ErrorCode::BufferOverflow);
        require(d.snapshot().statistics.queuedFrames == 1 && d.snapshot().statistics.queuedBytes == a.queueBytes, "unbounded queue");
    });
    suite.test("preview drops oldest without fault and preserves latest sequence", [] {
        Detector d(makeSimulatedBackend()); connected(d); auto a = fast(); a.queueFrames = 1; a.queuePolicy = QueuePolicy::LatestPreview;
        ok(d.configure(a)); ok(d.start()); until([&] { return d.snapshot().statistics.droppedFrames >= 3; }); ok(d.stop());
        const auto stats = d.snapshot().statistics; auto f = d.waitFrame(0ms);
        require(f && f->sequence == stats.receivedFrames && stats.queuedFrames == 1 && stats.droppedFrames + 1 == stats.receivedFrames, "preview queue");
    });
    suite.test("live cancellation stops and keeps delivered pixel ownership", [] {
        Detector d(makeSimulatedBackend()); connected(d); ok(d.configure(fast())); ok(d.start()); auto f = d.waitFrame(1s);
        require(f.has_value(), "live frame"); ok(d.cancel()); require(d.snapshot().state == State::Ready, "cancel did not stop");
        ok(d.disconnect()); require(f->pixels->at(0) == 1, "retained frame changed");
    });
    suite.test("no frames causes timeout and cleanup", [] {
        SimulatedOptions s; s.stallFrames = true; Detector d(makeSimulatedBackend(s)); connected(d);
        auto a = fast(); a.frameTimeout = 30ms; ok(d.configure(a)); ok(d.start()); fault(d, ErrorCode::Timeout); ok(d.disconnect());
    });
    suite.test("device disconnect is surfaced as a fault", [] {
        SimulatedOptions s; s.disconnectAfterFrames = 1; Detector d(makeSimulatedBackend(s)); connected(d);
        ok(d.configure(fast())); ok(d.start()); fault(d, ErrorCode::Disconnected); ok(d.disconnect());
    });
    suite.test("SDK frame loss faults instead of delivering corrupt pixels", [] {
        SimulatedOptions s; s.loseFrame = true; Detector d(makeSimulatedBackend(s)); connected(d);
        ok(d.configure(fast())); ok(d.start()); fault(d, ErrorCode::FrameLost); require(!d.waitFrame(0ms), "corrupt frame delivered");
    });
    suite.test("offset calibration reaches completed", [] {
        Detector d(makeSimulatedBackend()); connected(d); CalibrationOptions c; c.frames = 3; c.stageTimeout = 500ms;
        ok(d.calibrate(c)); until([&] { return d.snapshot().state == State::Ready; });
        require(d.snapshot().calibration.stage == CalibrationStage::Completed, "offset not completed");
    });
    suite.test("gain calibration requires ordered explicit X-ray confirmations", [] {
        Detector d(makeSimulatedBackend()); connected(d); CalibrationOptions c; c.kind = CalibrationKind::Gain; c.frames = 2; c.stageTimeout = 500ms;
        ok(d.calibrate(c)); until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOn; });
        error(d.confirmXRay(false), ErrorCode::InvalidState); ok(d.confirmXRay(true));
        until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOff; });
        require(d.snapshot().state == State::Calibrating, "gain completed without off confirmation");
        error(d.confirmXRay(true), ErrorCode::InvalidState); ok(d.confirmXRay(false));
        until([&] { return d.snapshot().state == State::Ready; }); require(d.snapshot().calibration.stage == CalibrationStage::Completed, "gain not completed");
    });
    suite.test("calibration timeout and explicit cancellation", [] {
        SimulatedOptions s; s.stallCalibration = true; Detector d(makeSimulatedBackend(s)); connected(d);
        CalibrationOptions c; c.stageTimeout = 30ms; ok(d.calibrate(c)); fault(d, ErrorCode::Timeout);
        ok(d.disconnect()); connected(d); c.stageTimeout = 1s; ok(d.calibrate(c)); ok(d.cancel());
        require(d.snapshot().state == State::Ready && d.snapshot().calibration.stage == CalibrationStage::Canceled, "calibration cancellation");
    });
    suite.test("template publication tolerates a transient Windows directory lock without re-export", [] {
        Temp t;
        auto trace = std::make_shared<Trace>();
        std::jthread unlock;
        unsigned exports = 0;
        trace->afterExport = [&](const std::filesystem::path &file) {
            ++exports;
            const auto handle = CreateFileW(file.parent_path().c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            require(handle != INVALID_HANDLE_VALUE, "could not hold template stage");
            unlock = std::jthread([handle] { std::this_thread::sleep_for(30ms); CloseHandle(handle); });
        };
        Detector d(std::make_unique<Observed>(trace));
        connected(d);
        const auto package = t.path / "gain";
        ok(d.exportTemplate(TemplateKind::Gain, package));
        require(exports == 1 && std::filesystem::is_regular_file(package / "manifest.txt") &&
                std::filesystem::is_regular_file(package / "template.bin"), "incomplete or repeated export");
    });
    suite.test("template publication never replaces a destination created during export", [] {
        Temp t;
        const auto package = t.path / "gain";
        auto trace = std::make_shared<Trace>();
        trace->afterExport = [&](const auto &) { std::filesystem::create_directory(package); };
        Detector d(std::make_unique<Observed>(trace));
        connected(d);
        error(d.exportTemplate(TemplateKind::Gain, package), ErrorCode::IoError);
        require(std::filesystem::is_empty(package), "a concurrent destination was replaced");
    });
    suite.test("template round trip rejects overwrite kind and mode mismatches", [] {
        Temp t; Detector d(makeSimulatedBackend()); connected(d); const auto package = t.path / "gain";
        ok(d.exportTemplate(TemplateKind::Gain, package)); ok(d.importTemplate(TemplateKind::Gain, package));
        error(d.exportTemplate(TemplateKind::Gain, package), ErrorCode::IoError);
        error(d.importTemplate(TemplateKind::Offset, package), ErrorCode::TemplateMismatch);
        auto a = fast(); a.mode = 1; ok(d.configure(a)); error(d.importTemplate(TemplateKind::Gain, package), ErrorCode::TemplateMismatch);
    });
    suite.test("template rejects changed detector identity and truncated payload", [] {
        Temp t; Detector d(makeSimulatedBackend()); connected(d); const auto package = t.path / "gain";
        ok(d.exportTemplate(TemplateKind::Gain, package));
        std::ifstream in(package / "manifest.txt"); std::string content((std::istreambuf_iterator<char>(in)), {}); in.close();
        auto changed = content; const auto pos = changed.find("simulated-4343he"); require(pos != std::string::npos, "identity missing");
        changed.replace(pos, 15, "another-detector"); { std::ofstream out(package / "manifest.txt"); out << changed; }
        error(d.importTemplate(TemplateKind::Gain, package), ErrorCode::TemplateMismatch);
        { std::ofstream out(package / "manifest.txt"); out << content; }
        { std::ofstream out(package / "template.bin", std::ios::trunc); out << 'x'; }
        error(d.importTemplate(TemplateKind::Gain, package), ErrorCode::TemplateMismatch);
    });
    suite.test("template reload failure restores backup and retains ready state", [] {
        Temp t; auto trace = std::make_shared<Trace>(); trace->failImports = 1;
        Detector d(std::make_unique<Observed>(trace)); connected(d); const auto package = t.path / "gain";
        ok(d.exportTemplate(TemplateKind::Gain, package)); error(d.importTemplate(TemplateKind::Gain, package), ErrorCode::SdkError);
        require(trace->importCalls == 2 && trace->importPaths[1].filename() == "previous.bin", "rollback not called");
        require(d.snapshot().state == State::Ready && std::filesystem::exists(package / "template.bin"), "rollback damaged source/state");
    });
    suite.test("template rollback failure faults and retains recoverable backup", [] {
        Temp t; auto trace = std::make_shared<Trace>(); trace->failImports = 2;
        Detector d(std::make_unique<Observed>(trace)); connected(d); const auto package = t.path / "gain";
        ok(d.exportTemplate(TemplateKind::Gain, package)); const auto r = result(d.importTemplate(TemplateKind::Gain, package));
        require(!r && d.snapshot().state == State::Faulted && trace->importCalls == 2, "rollback failure not surfaced");
        const auto backup = trace->importPaths.back(); require(std::filesystem::exists(backup), "backup missing");
        require(r.message.find("backup retained") != std::string::npos, "backup location not reported");
        // This directory is uniquely allocated by the tested operation, under the OS temporary root.
        require(std::filesystem::equivalent(backup.parent_path().parent_path(), std::filesystem::temp_directory_path()) &&
            backup.parent_path().filename().string().starts_with("varex-stage-"), "unsafe test cleanup path");
        std::filesystem::remove_all(backup.parent_path());
    });
    suite.test("missing configuration reports IO error without changing disconnected state", [] {
        Temp t; Detector d(makeSimulatedBackend()); ConnectionOptions o;
        o.configurationDirectory = t.path / "does-not-exist";
        o.workingDirectory = t.path / "working";
        error(d.connect(o), ErrorCode::IoError);
        require(d.snapshot().state == State::Disconnected, "missing configuration changed state");
        require(!std::filesystem::exists(o.workingDirectory), "failed connection created working directory");
        connected(d); // A corrected request can still connect without a reset.
    });
    suite.test("configuration working copy preserves source and existing calibration", [] {
        Temp t; const auto source = t.path / "original"; const auto work = t.path / "working"; std::filesystem::create_directories(source);
        { std::ofstream f(source / "HcpConfig.ini"); f << "source-config"; }
        { std::ofstream f(source / "calibration.raw"); f << "original"; }
        ConnectionOptions o; o.configurationDirectory = source; o.workingDirectory = work;
        Detector d(makeSimulatedBackend()); ok(d.connect(o)); ok(d.disconnect());
        { std::ofstream f(work / "calibration.raw"); f << "updated"; }
        ok(d.connect(o)); ok(d.disconnect());
        std::string a,b; { std::ifstream f(source / "calibration.raw"); f >> a; } { std::ifstream f(work / "calibration.raw"); f >> b; }
        require(a == "original" && b == "updated", "configuration overwritten");
        o.workingDirectory = source / "nested"; error(d.connect(o), ErrorCode::InvalidArgument);
        o.workingDirectory = source; error(d.connect(o), ErrorCode::InvalidArgument);
        o.workingDirectory = t.path / "unowned"; std::filesystem::create_directories(o.workingDirectory);
        { std::ofstream f(o.workingDirectory / "keep.txt"); f << "do not replace"; }
        error(d.connect(o), ErrorCode::InvalidArgument);
    });
    suite.test("backend calls and destruction use one non-caller worker thread", [] {
        auto trace = std::make_shared<Trace>(); const auto caller = std::this_thread::get_id();
        { Detector d(std::make_unique<Observed>(trace)); connected(d); ok(d.query()); ok(d.configure(fast())); ok(d.start());
          require(d.waitFrame(1s).has_value(), "missing frame"); }
        require(!trace->wrongThread && trace->worker != caller && trace->destroyed && trace->stopCalls > 0 && trace->disconnectCalls > 0, "thread affinity/cleanup");
    });
    suite.test("filesystem failure plus throwing cleanup stays faulted and destroys safely", [] {
        auto trace = std::make_shared<Trace>();
        trace->throwFilesystemOnPoll = trace->throwOnStop = true;
        {
            Detector d(std::make_unique<Observed>(trace)); connected(d); ok(d.configure(fast())); ok(d.start());
            fault(d, ErrorCode::IoError);
            require(d.snapshot().lastError.message.find("injected acquisition IO failure") != std::string::npos,
                "primary IO error was lost");
            error(d.start(), ErrorCode::InvalidState); // Worker remains alive after secondary cleanup exception.
        }
        require(trace->destroyed && trace->stopCalls == 1 && trace->disconnectCalls > 0 && !trace->wrongThread,
            "throwing cleanup bypassed safe worker destruction");
    });
    suite.test("event stream reports acquisition errors", [] {
        SimulatedOptions s; s.loseFrame = true; Detector d(makeSimulatedBackend(s)); connected(d); ok(d.configure(fast())); ok(d.start());
        fault(d, ErrorCode::FrameLost);
        bool transition = false;
        unsigned errors = 0;
        while (auto e = d.waitEvent(0ms)) {
            if (e->kind == EventKind::StateChanged && e->state == State::Faulted) transition = true;
            if (e->kind == EventKind::Error && e->result.code == ErrorCode::FrameLost) {
                require(transition && e->state == State::Faulted, "fault transition must precede its error");
                ++errors;
            }
        }
        require(errors == 1, "expected exactly one frame loss event");
    });
    suite.test("software trigger does not prematurely timeout before trigger is issued", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        auto a = fast(1); a.trigger = Trigger::Software; a.frameTimeout = 30ms;
        ok(d.configure(a)); ok(d.start());
        std::this_thread::sleep_for(70ms);
        require(d.snapshot().state == State::Acquiring, "software trigger faulted before trigger()");
        ok(d.trigger());
        auto f = d.waitFrame(1s);
        require(f.has_value(), "missing frame after trigger()");
        until([&] { return d.snapshot().state == State::Ready; });
    });
    suite.test("gain calibration does not timeout while awaiting operator X-ray confirmation", [] {
        Detector d(makeSimulatedBackend()); connected(d);
        CalibrationOptions c; c.kind = CalibrationKind::Gain; c.frames = 2; c.stageTimeout = 40ms;
        ok(d.calibrate(c));
        until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOn; });
        std::this_thread::sleep_for(80ms);
        require(d.snapshot().state == State::Calibrating, "timed out during AwaitingXRayOn");
        ok(d.confirmXRay(true));
        until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOff; });
        std::this_thread::sleep_for(80ms);
        require(d.snapshot().state == State::Calibrating, "timed out during AwaitingXRayOff");
        ok(d.confirmXRay(false));
        until([&] { return d.snapshot().state == State::Ready; });
        require(d.snapshot().calibration.stage == CalibrationStage::Completed, "gain not completed");
    });
    std::cout << suite.passed << " passed, " << suite.failed << " failed\n";
    return suite.failed ? 1 : 0;
}
