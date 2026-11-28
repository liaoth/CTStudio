#include <varex4343he/Detector.h>

#include <Windows.h>
#include <conio.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
using namespace varex4343he;
using namespace std::chrono_literals;
std::atomic<bool> interrupted{false};

BOOL WINAPI consoleControl(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        interrupted.store(true);
        return TRUE;
    }
    return FALSE;
}

struct Options {
    std::wstring command = L"info";
    bool real = false;
    bool help = false;
    bool modeSpecified = false;
    ConnectionOptions connection;
    AcquisitionOptions acquisition;
    CalibrationOptions calibration;
    TemplateKind templateKind = TemplateKind::Gain;
    std::filesystem::path package;
    std::filesystem::path output;
    std::chrono::milliseconds duration{5000};
    std::chrono::milliseconds timeout{30000};
};

void usage() {
    std::cout <<
        "Varex4343HE command line example (simulation by default)\n"
        "Usage: varex4343he_cli [info|diagnose|single|live|offset|gain|import|export] [options]\n"
        "  --real                  Explicitly select the real detector backend\n"
        "  --sdk DIR               Directory containing VirtCp64.dll and dependencies\n"
        "  --config DIR            Original receptor configuration directory\n"
        "  --work DIR              Writable working configuration directory\n"
        "  --mode N --fps RATE     Acquisition mode and frames per second\n"
        "  --trigger free|software|external\n"
        "  --frames N              Number of frames for live (0 = continuous)\n"
        "  --seconds N             Maximum acquisition duration, default 5 seconds\n"
        "  --timeout-ms N          Command and calibration stage timeout, default 30000\n"
        "  --cal-frames N          Calibration frame count, default 16\n"
        "  --output DIR            Optional raw Mono16 files and metadata\n"
        "  --package DIR --kind offset|gain|defect   Template import/export package\n"
        "  --preview               Drop old queued frames instead of lossless capture\n"
        "  --help                  Show this help\n"
        "diagnose checks local paths only; info connects and queries the device.\n"
        "gain waits for explicit Y confirmations after actual X-ray ON and OFF.\n"
        "Ctrl+C requests cancellation. Native SDK calls obey vendor timeouts.\n";
}

long long integer(const std::wstring &text) {
    std::size_t end = 0;
    const auto value = std::stoll(text, &end);
    if (end != text.size() || value < 0) throw std::invalid_argument("Expected a non-negative integer");
    return value;
}

double positive(const std::wstring &text) {
    std::size_t end = 0;
    const auto value = std::stod(text, &end);
    if (end != text.size() || !std::isfinite(value) || value <= 0)
        throw std::invalid_argument("Expected a finite positive number");
    return value;
}

Options parse(int argc, wchar_t **argv) {
    Options options;
    int index = 1;
    if (index < argc && std::wstring(argv[index]).rfind(L"--", 0) != 0)
        options.command = argv[index++];
    const std::vector<std::wstring> commands{
        L"info", L"diagnose", L"single", L"live", L"offset", L"gain", L"import", L"export"};
    if (std::find(commands.begin(), commands.end(), options.command) == commands.end())
        throw std::invalid_argument("Unknown command");
    options.acquisition.frameCount = options.command == L"live" ? 0 : 1;
    while (index < argc) {
        const std::wstring flag = argv[index++];
        if (flag == L"--help") { options.help = true; continue; }
        if (flag == L"--real") { options.real = true; continue; }
        if (flag == L"--preview") { options.acquisition.queuePolicy = QueuePolicy::LatestPreview; continue; }
        if (index == argc) throw std::invalid_argument("Missing option value");
        const std::wstring value = argv[index++];
        if (flag == L"--sdk") options.connection.sdkDirectory = value;
        else if (flag == L"--config") options.connection.configurationDirectory = value;
        else if (flag == L"--work") options.connection.workingDirectory = value;
        else if (flag == L"--package") options.package = value;
        else if (flag == L"--output") options.output = value;
        else if (flag == L"--fps") options.acquisition.frameRate = positive(value);
        else if (flag == L"--frames") options.acquisition.frameCount = integer(value);
        else if (flag == L"--mode") {
            const auto parsed = integer(value);
            if (parsed > std::numeric_limits<int>::max()) throw std::invalid_argument("Mode is too large");
            options.acquisition.mode = static_cast<int>(parsed);
            options.modeSpecified = true;
        } else if (flag == L"--cal-frames") {
            const auto parsed = integer(value);
            if (parsed < 1 || parsed > 100000) throw std::invalid_argument("Calibration count must be 1..100000");
            options.calibration.frames = static_cast<int>(parsed);
        } else if (flag == L"--seconds") {
            const auto seconds = positive(value);
            if (seconds > 86400) throw std::invalid_argument("Duration must be at most one day");
            options.duration = std::chrono::milliseconds(static_cast<long long>(seconds * 1000));
        } else if (flag == L"--timeout-ms") {
            const auto parsed = integer(value);
            if (parsed < 1 || parsed > 86400000) throw std::invalid_argument("Timeout must be 1..86400000 ms");
            options.timeout = std::chrono::milliseconds(parsed);
        } else if (flag == L"--trigger") {
            if (value == L"free") options.acquisition.trigger = Trigger::FreeRunning;
            else if (value == L"software") options.acquisition.trigger = Trigger::Software;
            else if (value == L"external") options.acquisition.trigger = Trigger::External;
            else throw std::invalid_argument("Unknown trigger");
        } else if (flag == L"--kind") {
            if (value == L"offset") options.templateKind = TemplateKind::Offset;
            else if (value == L"gain") options.templateKind = TemplateKind::Gain;
            else if (value == L"defect") options.templateKind = TemplateKind::Defect;
            else throw std::invalid_argument("Unknown template kind");
        } else throw std::invalid_argument("Unknown option");
    }
    options.connection.timeout = options.timeout;
    options.acquisition.frameTimeout = options.timeout;
    options.calibration.stageTimeout = options.timeout;
    if (options.command == L"single") options.acquisition.frameCount = 1;
    if (!options.help && options.real && (options.connection.sdkDirectory.empty() ||
        options.connection.configurationDirectory.empty() || options.connection.workingDirectory.empty()))
        throw std::invalid_argument("Real backend requires --sdk, --config and --work");
    if (!options.help && (options.command == L"import" || options.command == L"export") && options.package.empty())
        throw std::invalid_argument("Template command requires --package");
    return options;
}

void require(Result result) {
    if (!result) throw std::runtime_error(result.operation + ": " + result.message +
        " (error=" + std::to_string(static_cast<int>(result.code)) +
        ", native=" + std::to_string(result.nativeCode) + ")");
}

void await(std::future<Result> pending, std::chrono::milliseconds timeout) {
    if (pending.wait_for(timeout) != std::future_status::ready)
        throw std::runtime_error("Command wait timed out; SDK cleanup may wait for its native timeout");
    require(pending.get());
}

void printInfo(const DeviceInfo &device) {
    std::cout << "Device: " << device.description << "\nIdentity: " << device.identity
              << "\nSDK: " << device.sdkVersion << "\nSelected mode: " << device.selectedMode << '\n';
    for (const auto &mode : device.modes) {
        std::cout << "Mode " << mode.id << ": " << mode.description << ", "
                  << mode.width << 'x' << mode.height << ", valid bits=" << mode.validBits
                  << ", max FPS=" << mode.maximumFrameRate << ", binning="
                  << mode.binX << 'x' << mode.binY << ", continuous=" << mode.continuous << '\n';
    }
}

void saveFrame(const Frame &frame, const std::filesystem::path &directory) {
    if (directory.empty()) return;
    std::filesystem::create_directories(directory);
    const auto stem = std::string("frame-") + std::to_string(frame.sequence);
    std::ofstream raw(directory / (stem + ".raw"), std::ios::binary | std::ios::trunc);
    if (!frame.pixels || !raw) throw std::runtime_error("Cannot create raw frame output");
    raw.write(reinterpret_cast<const char *>(frame.pixels->data()),
              static_cast<std::streamsize>(frame.pixels->size() * sizeof(std::uint16_t)));
    raw.close();
    if (!raw) throw std::runtime_error("Cannot finish raw frame output");
    std::ofstream meta(directory / (stem + ".txt"), std::ios::trunc);
    meta << "format=Mono16LittleEndian\nwidth=" << frame.width << "\nheight=" << frame.height
         << "\nstrideBytes=" << frame.strideBytes << "\nvalidBits=" << frame.validBits
         << "\nsequence=" << frame.sequence << "\ntimestampSource=HostReceipt\nreceivedUnixNs="
         << std::chrono::duration_cast<std::chrono::nanoseconds>(frame.receivedAt.time_since_epoch()).count() << '\n';
    meta.close();
    if (!meta) throw std::runtime_error("Cannot write frame metadata");
}

void acquire(Detector &detector, const Options &options) {
    await(detector.configure(options.acquisition), options.timeout);
    await(detector.start(), options.timeout);
    if (options.acquisition.trigger == Trigger::Software) await(detector.trigger(), options.timeout);
    const auto deadline = std::chrono::steady_clock::now() + options.duration;
    std::uint64_t received = 0;
    while (!interrupted && std::chrono::steady_clock::now() < deadline) {
        if (auto frame = detector.waitFrame(100ms)) {
            ++received;
            std::cout << "Frame " << frame->sequence << " " << frame->width << 'x' << frame->height << '\n';
            saveFrame(*frame, options.output);
            if (options.acquisition.frameCount && received >= options.acquisition.frameCount) break;
            if (options.acquisition.trigger == Trigger::Software) await(detector.trigger(), options.timeout);
        }
        const auto state = detector.snapshot();
        if (state.state == State::Faulted || state.state == State::Disconnected)
            require(state.lastError ? Result::failure(ErrorCode::Disconnected, "capture", "Connection lost") : state.lastError);
        if (state.state == State::Ready && state.statistics.queuedFrames == 0) break;
    }
    await(detector.stop(), options.timeout);
    if (interrupted) throw std::runtime_error("Canceled by operator");
    if (options.acquisition.frameCount && received != options.acquisition.frameCount)
        throw std::runtime_error("Acquisition ended before the requested frame count");
    const auto stats = detector.snapshot().statistics;
    std::cout << "Delivered " << received << " frames; core dropped " << stats.droppedFrames << " frames\n";
}

bool confirm(const char *message, std::chrono::milliseconds timeout) {
    std::cout << message << " Press Y to confirm, Q to cancel.\n" << std::flush;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!interrupted && std::chrono::steady_clock::now() < deadline) {
        if (_kbhit()) {
            const auto key = _getch();
            if (key == 'y' || key == 'Y') return true;
            if (key == 'q' || key == 'Q') return false;
        }
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

void calibrate(Detector &detector, const Options &options) {
    await(detector.configure(options.acquisition), options.timeout);
    auto calibration = options.calibration;
    calibration.kind = options.command == L"gain" ? CalibrationKind::Gain : CalibrationKind::Offset;
    if (!confirm(calibration.kind == CalibrationKind::Gain
            ? "Prepare the detector for gain calibration. Confirm the X-ray source is currently OFF."
            : "Offset calibration requires X-rays OFF. Confirm the source is OFF.", options.timeout))
        throw std::runtime_error("Calibration not confirmed");
    await(detector.calibrate(calibration), options.timeout);
    const auto deadline = std::chrono::steady_clock::now() + options.timeout * 8;
    auto previous = CalibrationStage::Idle;
    while (!interrupted && std::chrono::steady_clock::now() < deadline) {
        const auto snapshot = detector.snapshot();
        const auto stage = snapshot.calibration.stage;
        if (stage != previous) {
            std::cout << "Calibration stage=" << static_cast<int>(stage) << '\n';
            previous = stage;
            if (stage == CalibrationStage::AwaitingXRayOn || stage == CalibrationStage::AwaitingXRayOff) {
                const bool turnOn = stage == CalibrationStage::AwaitingXRayOn;
                if (!confirm(turnOn ? "Turn X-rays ON using the external controller and verify output."
                                    : "Turn X-rays OFF using the external controller and verify shutdown.", options.timeout)) break;
                await(detector.confirmXRay(turnOn), options.timeout);
            }
        }
        if (stage == CalibrationStage::Completed) { std::cout << "Calibration completed\n"; return; }
        if (stage == CalibrationStage::Failed || stage == CalibrationStage::Canceled || snapshot.state == State::Faulted) {
            require(snapshot.lastError ? Result::failure(ErrorCode::SdkError, "calibration", "Calibration failed") : snapshot.lastError);
        }
        std::this_thread::sleep_for(20ms);
    }
    await(detector.cancel(), options.timeout);
    throw std::runtime_error("Calibration canceled or timed out. Verify X-rays are OFF externally.");
}

int run(const Options &options) {
    if (options.help) { usage(); return 0; }
    std::cout << (options.real ? "REAL backend selected\n" : "SIMULATED backend selected\n");
    if (options.command == L"diagnose") {
        if (!options.real) { std::cout << "Simulation requires no vendor installation\n"; return 0; }
        if (!std::filesystem::is_regular_file(options.connection.sdkDirectory / L"VirtCp64.dll"))
            throw std::runtime_error("VirtCp64.dll not found");
        if (!std::filesystem::is_regular_file(options.connection.configurationDirectory / L"HcpConfig.ini"))
            throw std::runtime_error("HcpConfig.ini not found");
        std::cout << "Local SDK/config paths exist. Use info to validate SDK loading and connect.\n";
        return 0;
    }
    Detector detector(options.real ? makeVcpBackend() : makeSimulatedBackend());
    await(detector.connect(options.connection), options.timeout);
    auto settings = options;
    if (!settings.modeSpecified) settings.acquisition.mode = detector.snapshot().device.selectedMode;
    try {
        if (settings.command == L"info") {
            await(detector.query(), settings.timeout);
            printInfo(detector.snapshot().device);
        } else if (settings.command == L"single" || settings.command == L"live") {
            acquire(detector, settings);
        } else if (settings.command == L"offset" || settings.command == L"gain") {
            calibrate(detector, settings);
        } else {
            await(detector.configure(settings.acquisition), settings.timeout);
            await(settings.command == L"import"
                ? detector.importTemplate(settings.templateKind, settings.package)
                : detector.exportTemplate(settings.templateKind, settings.package), settings.timeout);
            std::cout << "Template operation completed\n";
        }
        await(detector.disconnect(), settings.timeout);
    } catch (...) {
        // Detector destruction makes a final cleanup attempt even if cancel fails.
        try { await(detector.cancel(), settings.timeout); await(detector.disconnect(), settings.timeout); }
        catch (const std::exception &error) { std::cerr << "Cleanup: " << error.what() << '\n'; }
        throw;
    }
    return 0;
}
} // namespace

int wmain(int argc, wchar_t **argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(consoleControl, TRUE);
    try { return run(parse(argc, argv)); }
    catch (const std::exception &error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}
