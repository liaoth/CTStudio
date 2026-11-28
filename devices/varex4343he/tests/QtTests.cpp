#include <varex4343he/QtDetector.h>
#include <QCoreApplication>
#include <QEventLoop>
#include <QThread>
#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace varex4343he;
using namespace std::chrono_literals;
namespace {
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
template<class F> void until(F predicate, std::chrono::milliseconds timeout = 1500ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        require(std::chrono::steady_clock::now() < deadline, "Qt condition timed out");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(1ms);
    }
}
void pump(std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) { QCoreApplication::processEvents(QEventLoop::AllEvents, 5); std::this_thread::sleep_for(1ms); }
}
template<class F> Result command(QtDetector& d, F invoke) {
    bool done = false; Result value; quint64 requested = 0;
    const auto c = QObject::connect(&d, &QtDetector::commandFinished, &d, [&](quint64 id, Result r) {
        if (id == requested) { value = std::move(r); done = true; }
    });
    requested = invoke(); require(requested != 0, "command not accepted");
    try { until([&] { return done; }); } catch (...) { QObject::disconnect(c); throw; }
    QObject::disconnect(c); return value;
}
template<class F> void ok(QtDetector& d, F invoke) {
    const auto r = command(d, invoke); if (!r) throw std::runtime_error(r.operation + ": " + r.message);
}
AcquisitionOptions fast(std::uint64_t frames = 0) { AcquisitionOptions a; a.frameRate = 100; a.frameCount = frames; return a; }
struct Suite {
    int passed = 0, failed = 0;
    void test(const char* name, const std::function<void()>& body) {
        try { body(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    }
};
}
int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    Suite suite;
    suite.test("command IDs and state/error signals execute on QObject owner thread", [] {
        QtDetector d; int states = 0, errors = 0; bool wrongThread = false;
        QObject::connect(&d, &QtDetector::stateChanged, &d, [&](State) { ++states; wrongThread |= QThread::currentThread() != d.thread(); });
        QObject::connect(&d, &QtDetector::errorOccurred, &d, [&](Result r) { ++errors; wrongThread |= QThread::currentThread() != d.thread(); require(!r, "success emitted as error"); });
        ok(d, [&] { return d.connectDevice({}); });
        require(command(d, [&] { return d.connectDevice({}); }).code == ErrorCode::InvalidState, "duplicate connection accepted");
        until([&] { return states >= 2 && errors >= 1; }); require(!wrongThread, "cross-thread signals");
        ok(d, [&] { return d.disconnectDevice(); });
    });
    suite.test("wrong-thread submissions return zero without touching SDK", [] {
        QtDetector d; quint64 id = 999;
        std::thread foreign([&] { id = d.connectDevice({}); }); foreign.join();
        require(id == 0 && d.snapshot().state == State::Disconnected, "foreign-thread command accepted");
    });
    suite.test("single image signal carries bounded independently owned frame", [] {
        std::optional<Frame> frame;
        { QtDetector d; int available = 0;
          QObject::connect(&d, &QtDetector::frameAvailable, &d, [&] { ++available; });
          ok(d, [&] { return d.connectDevice({}); }); ok(d, [&] { return d.configure(fast(1)); }); ok(d, [&] { return d.start(); });
          until([&] { return available == 1; }); frame = d.takeLatestFrame(); require(frame.has_value(), "missing Qt frame");
          pump(40ms); require(available == 1 && !d.takeLatestFrame(), "duplicate frame event"); }
        require(frame->pixels && frame->pixels->at(0) == 1, "Qt frame lifetime");
    });
    suite.test("slow Qt consumer receives one notification and core remains bounded", [] {
        QtDetector d; int available = 0;
        QObject::connect(&d, &QtDetector::frameAvailable, &d, [&] { ++available; });
        ok(d, [&] { return d.connectDevice({}); }); auto a = fast(); a.queueFrames = 2;
        ok(d, [&] { return d.configure(a); }); ok(d, [&] { return d.start(); });
        until([&] { return d.snapshot().state == State::Faulted; }); pump(20ms);
        require(available == 1 && d.snapshot().statistics.queuedFrames <= 2 && d.snapshot().lastError.code == ErrorCode::BufferOverflow, "unbounded Qt event/pixel queue");
    });
    suite.test("rejected duplicate start retains pending adapter frame", [] {
        QtDetector d; int available = 0;
        QObject::connect(&d, &QtDetector::frameAvailable, &d, [&] { ++available; });
        ok(d, [&] { return d.connectDevice({}); }); auto a = fast(); a.trigger = Trigger::Software;
        ok(d, [&] { return d.configure(a); }); ok(d, [&] { return d.start(); }); ok(d, [&] { return d.trigger(); });
        until([&] { return available == 1; });
        require(command(d, [&] { return d.start(); }).code == ErrorCode::InvalidState, "duplicate start succeeded");
        auto frame = d.takeLatestFrame(); require(frame && frame->sequence == 1, "failed start discarded frame");
        ok(d, [&] { return d.stop(); });
    });
    suite.test("disconnect clears adapter pending image", [] {
        QtDetector d; int available = 0;
        QObject::connect(&d, &QtDetector::frameAvailable, &d, [&] { ++available; });
        ok(d, [&] { return d.connectDevice({}); }); ok(d, [&] { return d.configure(fast(1)); }); ok(d, [&] { return d.start(); });
        until([&] { return available == 1; }); ok(d, [&] { return d.disconnectDevice(); });
        require(!d.takeLatestFrame(), "disconnected adapter retained old image");
    });
    suite.test("gain calibration progress and confirmation use Qt commands", [] {
        QtDetector d; int progress = 0;
        QObject::connect(&d, &QtDetector::calibrationProgress, &d, [&](CalibrationProgress) { ++progress; });
        ok(d, [&] { return d.connectDevice({}); }); CalibrationOptions c; c.kind = CalibrationKind::Gain; c.frames = 2; c.stageTimeout = 1s;
        ok(d, [&] { return d.calibrate(c); }); until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOn; });
        ok(d, [&] { return d.confirmXRay(true); }); until([&] { return d.snapshot().calibration.stage == CalibrationStage::AwaitingXRayOff; });
        ok(d, [&] { return d.confirmXRay(false); }); until([&] { return d.snapshot().state == State::Ready; });
        require(d.snapshot().calibration.stage == CalibrationStage::Completed && progress >= 3, "Qt calibration events missing");
    });
    std::cout << suite.passed << " passed, " << suite.failed << " failed\n";
    return suite.failed ? 1 : 0;
}
