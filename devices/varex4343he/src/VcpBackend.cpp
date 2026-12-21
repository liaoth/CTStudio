#include <varex4343he/Backend.h>
#include <Windows.h>
#include <HcpFuncDefs.h>
#include <HcpErrors.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>

namespace varex4343he {
namespace {
std::atomic_flag session = ATOMIC_FLAG_INIT;
Result fail(ErrorCode code, const char* op, std::string text, int native = 0) {
    return Result::failure(code, op, std::move(text), native);
}
Result checked(int code, const char* op) {
    return code == HCP_NO_ERR ? Result{} : fail(ErrorCode::SdkError, op,
        std::string(op) + " failed, VCP code " + std::to_string(code), code);
}
template<class T> T structure() { T value{}; value.StructSize = sizeof(T); return value; }
template<std::size_t N> std::string text(const char (&s)[N]) { return std::string(s, strnlen_s(s, N)); }
// VCP accepts ANSI paths. Reject loss rather than silently opening the wrong directory.
template<std::size_t N> bool ansiPath(const std::filesystem::path& path, char (&out)[N], bool trailingSlash = false) {
    BOOL loss = FALSE;
    auto wide = std::filesystem::absolute(path).wstring();
    if (trailingSlash && !wide.empty() && wide.back() != L'\\' && wide.back() != L'/') {
        wide.push_back(L'\\');
    }
    const auto cp = GetACP();
    return WideCharToMultiByte(cp, cp == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS,
        wide.c_str(), -1, out, int(N), nullptr, cp == CP_UTF8 ? nullptr : &loss) > 0 && !loss;
}
#define VCP_FUNCTIONS(X) \
 X(open_receptor_link) X(close_link) X(get_sys_info) X(get_mode_info) X(get_current_mode) \
 X(get_dll_version) X(select_mode) X(set_frame_rate) X(set_user_sync) X(get_cal_info) \
 X(get_correction_settings) X(set_correction_settings) X(fluoro_set_prms) X(fluoro_get_prms) \
 X(fluoro_grabber_start) X(fluoro_grabber_stop) X(fluoro_get_buffer_ptr) \
 X(set_num_cal_frames) X(offset_cal) X(gain_cal_prepare) X(sw_handshaking) \
 X(enable_sw_handshaking) X(query_prog_info) X(reset_state) X(cal_end) X(get_image) X(put_image) \
 X(set_num_acq_frames)
struct Api {
#define DECLARE(name) decltype(&vip_##name) name = nullptr;
    VCP_FUNCTIONS(DECLARE)
#undef DECLARE
};
class VcpBackend final : public Backend {
public:
    ~VcpBackend() override { disconnect(); }
    Result connect(const ConnectionOptions& options, DeviceInfo& info) override {
        if (ownsSession_) return fail(ErrorCode::InvalidState, "connect", "already connected");
        if (session.test_and_set()) return fail(ErrorCode::Busy, "connect", "only one real VCP session per process is supported");
        ownsSession_ = true;
        if (options.sdkDirectory.empty() || options.workingDirectory.empty())
            return fail(ErrorCode::InvalidArgument, "connect", "explicit SDK and working configuration directories are required");
        const auto dll = std::filesystem::absolute(options.sdkDirectory / L"VirtCp64.dll");
        module_ = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module_) {
            const int error = int(GetLastError());
            return fail(ErrorCode::SdkUnavailable, "LoadLibraryExW",
                "Cannot load VirtCp64.dll or its dependencies; Win32 error " + std::to_string(error), error);
        }
#define LOAD(name) api_.name = reinterpret_cast<decltype(api_.name)>(GetProcAddress(module_, "vip_" #name)); \
        if (!api_.name) return fail(ErrorCode::SdkUnavailable, "GetProcAddress", "Missing SDK symbol vip_" #name);
        VCP_FUNCTIONS(LOAD)
#undef LOAD
        auto open = structure<SOpenReceptorLink>();
        if (!ansiPath(options.workingDirectory, open.RecDirPath, false) ||
            !ansiPath(options.sdkDirectory, open.LibPath, true))
            return fail(ErrorCode::InvalidArgument, "connect", "SDK path cannot be represented in the VCP ANSI path buffer");
        if (!std::filesystem::is_regular_file(options.workingDirectory / "HcpConfig.ini"))
            return fail(ErrorCode::InvalidArgument, "connect", "working configuration is missing HcpConfig.ini");
        open.MaxRcptCount = 1;
        open.ConnectTimeout = int(std::min<std::int64_t>(options.timeout.count(), INT_MAX));
        // Even a failed open may allocate vendor resources; close it during cleanup.
        openAttempted_ = true;
        const int openCode = api_.open_receptor_link(&open);
        if (openCode != HCP_NO_ERR && openCode != HCP_OFST_ERR &&
            openCode != HCP_GAIN_ERR && openCode != HCP_DFCT_ERR) {
            return checked(openCode, "vip_open_receptor_link");
        }
        connected_ = true;
        working_ = options.workingDirectory;
        if (auto r = query(info); !r) return r;
        if (auto r = loadTemplates(); !r) return r;
        info = info_;
        return {};
    }
    Result disconnect() override {
        Result result;
        const bool wasOpened = openAttempted_;
        if (openAttempted_ && api_.close_link) result = checked(api_.close_link(CLSLNK_RELMEM), "vip_close_link");
        openAttempted_ = connected_ = grabbing_ = calibrating_ = configured_ = false;
        // Real VirtCp64.dll (HcpMc + Pleora eBUS + HcpCalibration64) cannot safely
        // be unloaded via FreeLibrary mid-process once vip_open_receptor_link has run
        // (DLL_PROCESS_DETACH tears down internal eBUS/calibration state and faults).
        // Still unload modules that failed symbol lookup before open_receptor_link.
        if (module_) {
            HMODULE mod = std::exchange(module_, nullptr);
            if (!wasOpened) {
                FreeLibrary(mod);
            }
        }
        api_ = {};
        if (ownsSession_) { ownsSession_ = false; session.clear(); }
        return result;
    }
    Result query(DeviceInfo& info) override {
        if (!connected_) return fail(ErrorCode::Disconnected, "query", "no VCP session");
        auto sys = structure<SSysInfo>();
        auto hardware = structure<SDeviceInfo1>();
        hardware.StructType = STR_TYPE1;
        sys.DeviceInfoPtr = &hardware;
        if (auto r = checked(api_.get_sys_info(&sys), "vip_get_sys_info"); !r) return r;
        if (sys.NumModes <= 0 || sys.NumModes > 1024)
            return fail(ErrorCode::SdkError, "query", "invalid SDK mode count");
        DeviceInfo value;
        value.identity = text(hardware.MacAddress);
        value.description = text(sys.SysDescription);
        // Do not use config path or IP as detector identity for template validation.
        if (value.identity.empty()) return fail(ErrorCode::SdkError, "query", "SDK did not report a stable detector MAC identity");
        // Both parameters are OUTPUT multi-string buffers of the same size (FP2284 p24).
        char versions[4096]{}, names[4096]{};
        if (auto r = checked(api_.get_dll_version(versions, names, sizeof(versions)), "vip_get_dll_version"); !r) return r;
        std::size_t vi = 0, ni = 0;
        while (vi < sizeof(versions) && versions[vi]) {
            const auto vl = strnlen_s(versions + vi, sizeof(versions) - vi);
            const auto nl = ni < sizeof(names) ? strnlen_s(names + ni, sizeof(names) - ni) : 0;
            if (!value.sdkVersion.empty()) value.sdkVersion += "; ";
            if (nl) value.sdkVersion += std::string(names + ni, nl) + "=";
            value.sdkVersion.append(versions + vi, vl);
            vi += vl + 1; ni += nl + 1;
        }
        if (auto r = checked(api_.get_current_mode(&value.selectedMode), "vip_get_current_mode"); !r) return r;
        for (int id = 0; id < sys.NumModes; ++id) {
            auto raw = structure<SModeInfo>();
            if (auto r = checked(api_.get_mode_info(id, &raw), "vip_get_mode_info"); !r) return r;
            if (raw.ColsPerFrame <= 0 || raw.LinesPerFrame <= 0 ||
                static_cast<std::uint64_t>(raw.ColsPerFrame) * raw.LinesPerFrame > (1ULL << 29))
                return fail(ErrorCode::SdkError, "query", "invalid SDK frame dimensions");
            ModeInfo mode;
            mode.id = id; mode.description = text(raw.ModeDescription);
            mode.width = raw.ColsPerFrame; mode.height = raw.LinesPerFrame;
            mode.binX = raw.ColsPerPixel; mode.binY = raw.LinesPerPixel;
            mode.validBits = sys.MxPixelValue > 0 ? std::min(16, int(std::bit_width(unsigned(sys.MxPixelValue)))) : 16;
            mode.maximumFrameRate = raw.MxAllowedFrameRate;
            mode.nominalFrameRate = raw.FrameRate; mode.analogGain = raw.AnalogGain;
            const auto type = raw.AcqType & VIP_ACQ_MASK;
            // Dynamic gain and tomography have additional protocols; do not claim support.
            if (!(raw.AcqType & VIP_CB_DYNAMIC_GAIN)) {
                if (type == VIP_ACQ_TYPE_CONTINUOUS) {
                    mode.continuous = true;
                    mode.triggers = {Trigger::FreeRunning, Trigger::External};
                } else if (type == VIP_ACQ_TYPE_ACCUMULATION) mode.triggers = {Trigger::Software};
            }
            value.modes.push_back(std::move(mode));
        }
        if (value.selectedMode < 0 || value.selectedMode >= sys.NumModes)
            return fail(ErrorCode::SdkError, "query", "invalid selected mode from SDK");
        auto cal = structure<SCalInfo>();
        const int status = api_.get_cal_info(value.selectedMode, &cal);
        value.calibration = {status == HCP_NO_ERR, status, cal.OfstMedian, cal.GainMedian, cal.Time};
        info_ = value;
        info = std::move(value);
        return {};
    }
    Result configure(const AcquisitionOptions& options, DeviceInfo& info) override {
        const auto it = std::find_if(info_.modes.begin(), info_.modes.end(), [&](const auto& m) { return m.id == options.mode; });
        if (it == info_.modes.end() || std::find(it->triggers.begin(), it->triggers.end(), options.trigger) == it->triggers.end())
            return fail(ErrorCode::Unsupported, "configure", "mode/trigger combination is not supported");
        if (auto r = checked(api_.select_mode(options.mode), "vip_select_mode"); !r) return r;
        if (!it->continuous && std::abs(options.frameRate - it->nominalFrameRate) > 1e-6)
            return fail(ErrorCode::Unsupported, "configure", "RAD mode has fixed frame timing; use its nominal frame rate");
        if (it->continuous) {
            const int rateResult = api_.set_frame_rate(options.mode, options.frameRate);
            if (rateResult == HCP_FXD_RATE_ERR) {
                if (std::abs(options.frameRate - it->nominalFrameRate) > 1e-6)
                    return fail(ErrorCode::Unsupported, "configure", "detector has fixed frame rate", rateResult);
            } else if (auto r = checked(rateResult, "vip_set_frame_rate"); !r) return r;
            if (auto r = checked(api_.set_user_sync(options.mode, options.trigger == Trigger::External), "vip_set_user_sync"); !r) return r;
        } else {
            if (auto r = checked(api_.enable_sw_handshaking(TRUE), "vip_enable_sw_handshaking"); !r) return r;
            if (auto r = checked(api_.set_num_acq_frames(options.mode, 1), "vip_set_num_acq_frames"); !r) return r;
        }
        acquisition_ = options;
        if (auto r = query(info); !r) { configured_ = false; return r; }
        if (auto r = loadTemplates(); !r) { configured_ = false; return r; }
        configured_ = true;
        configuredMode_ = options.mode;
        configuredRate_ = options.frameRate;
        configuredTrigger_ = options.trigger;
        info = info_;
        return {};
    }
    Result setCorrections(const Corrections& options) override {
        auto value = structure<SCorrections>();
        const int status = api_.get_correction_settings(&value);
        if (status != HCP_NO_ERR && status != HCP_OFST_ERR && status != HCP_GAIN_ERR && status != HCP_DFCT_ERR)
            return checked(status, "vip_get_correction_settings");
        value.Ofst = options.offset; value.Gain = options.gain; value.Dfct = options.defect;
        return checked(api_.set_correction_settings(&value), "vip_set_correction_settings");
    }
    Result start(const AcquisitionOptions& options) override {
        const bool hwMatches =
            configured_ &&
            info_.selectedMode == options.mode &&
            configuredMode_ == options.mode &&
            configuredTrigger_ == options.trigger &&
            std::abs(configuredRate_ - options.frameRate) <= 1e-6;
        if (hwMatches) {
            acquisition_ = options;
        } else {
            DeviceInfo updated;
            if (auto r = configure(options, updated); !r) return r;
        }
        auto corrections = structure<SCorrections>();
        const int corrSt = api_.get_correction_settings(&corrections);
        if (corrSt != HCP_NO_ERR && corrSt != HCP_OFST_ERR &&
            corrSt != HCP_GAIN_ERR && corrSt != HCP_DFCT_ERR) {
            return checked(corrSt, "vip_get_correction_settings");
        }
        // Normalize geometry only at acquisition; missing calibration must not block connecting/calibrating.
        if (corrections.Rotate90 || corrections.FlipX || corrections.FlipY) {
            corrections.Rotate90 = corrections.FlipX = corrections.FlipY = 0;
            if (auto r = checked(api_.set_correction_settings(&corrections), "vip_set_correction_settings"); !r) return r;
        }
        mode_ = *std::find_if(info_.modes.begin(), info_.modes.end(), [&](const auto& m) { return m.id == options.mode; });
        next_ = 1; delivered_ = 0; radPending_ = radExposing_ = radSawIncomplete_ = recordingStopped_ = finiteRing_ = false;
        if (!mode_.continuous) {
            grabbing_ = true;
            return checked(api_.sw_handshaking(VIP_SW_PREPARE, TRUE), "vip_sw_handshaking(PREPARE)");
        }
        const auto bytes = std::uint64_t(mode_.width) * mode_.height * 2;
        const auto maximum = (options.sdkRingBytes ? options.sdkRingBytes : options.queueBytes) / bytes;
        std::uint64_t wanted = 0;
        int stopAfterN = 0;
        if (options.frameCount) {
            if (options.frameCount <= maximum && options.frameCount <= std::uint64_t(INT_MAX)) {
                wanted = options.frameCount;
                stopAfterN = int(options.frameCount);
                finiteRing_ = false;
            } else {
                // Stream large finite captures through a bounded SDK ring and stop once frameCount frames are delivered.
                if (maximum < 3)
                    return fail(ErrorCode::InvalidArgument, "start", "SDK recording buffers exceed memory budget (continuous requires at least three)");
                wanted = std::min<std::uint64_t>(maximum, std::max<std::uint64_t>(options.queueFrames + 2, 4));
                wanted = std::min<std::uint64_t>(wanted, std::uint64_t(INT_MAX));
                stopAfterN = 0;
                finiteRing_ = true;
            }
        } else {
            wanted = std::min<std::uint64_t>(maximum, options.queueFrames + 2);
            if (!wanted || wanted > maximum || wanted > std::uint64_t(INT_MAX) || wanted < 3)
                return fail(ErrorCode::InvalidArgument, "start", "SDK recording buffers exceed memory budget (continuous requires at least three)");
        }
        auto sequence = structure<SSeqPrms>();
        sequence.NumBuffers = int(wanted); sequence.StopAfterN = stopAfterN; sequence.SnugMemory = SNUG_MEM_FLAG;
        if (auto r = checked(api_.fluoro_set_prms(HCP_FLU_SEQ_PRMS, &sequence), "vip_fluoro_set_prms"); !r) return r;
        if (sequence.NumBuffers < int(wanted)) return fail(ErrorCode::BufferOverflow, "start", "SDK allocated fewer recording buffers than requested");
        if (std::uint64_t(sequence.NumBuffers) > maximum)
            return fail(ErrorCode::BufferOverflow, "start", "SDK recording allocation exceeds configured byte budget");
        buffers_ = sequence.NumBuffers;
        auto acq = structure<SAcqPrms>();
        acq.StartUp = HCP_REC_RECORDING; acq.CorrType = HCP_CORR_STD;
        grabbing_ = true;
        return checked(api_.fluoro_grabber_start(&acq), "vip_fluoro_grabber_start");
    }
    Result pollFrame(std::optional<Frame>& frame) override {
        frame.reset();
        if (!grabbing_) return {};
        if (!mode_.continuous) return pollRad(frame);
        if (acquisition_.frameCount &&
            (finiteRing_ ? delivered_ >= acquisition_.frameCount : next_ > acquisition_.frameCount)) {
            return {};
        }
        auto live = structure<SLivePrms>();
        if (auto r = liveInfo(live); !r) return r;
        std::uint64_t count = std::uint64_t(std::max(0, int(live.NumFrames)));
        if (acquisition_.frameCount && !finiteRing_ &&
            (recordingStopped_ || count >= acquisition_.frameCount ||
             (count && live.VideoStatus != HCP_REC_RECORDING))) {
            if (!recordingStopped_) {
                if (auto r = checked(api_.fluoro_grabber_stop(), "vip_fluoro_grabber_stop(completed)"); !r) return r;
                recordingStopped_ = true;
            }
            auto stats = structure<SSeqStats>();
            if (auto r = sequenceInfo(stats); !r) return r;
            if (std::uint64_t(stats.CaptFrms) != acquisition_.frameCount)
                return fail(ErrorCode::FrameLost, "acquire", "finite recording ended before the requested frame count");
            count = std::uint64_t(stats.CaptFrms);
        }
        if (count < next_) return {};
        const bool ringMode = !acquisition_.frameCount || finiteRing_;
        if (ringMode && count - next_ >= std::uint64_t(buffers_ - 1)) {
            if (acquisition_.queuePolicy == QueuePolicy::Lossless) return fail(ErrorCode::FrameLost, "acquire", "SDK recording ring overrun");
            next_ = count; // Preview may discard old SDK frames; sequence exposes gaps.
        }
        // grabber_start(RECORDING) starts sequence recording at slot zero (FP2284 p67).
        const int index = int((next_ - 1) % buffers_);
        WORD* source = nullptr;
        if (auto r = checked(api_.fluoro_get_buffer_ptr(&source, index, 0), "vip_fluoro_get_buffer_ptr"); !r) return r;
        if (!source) return fail(ErrorCode::SdkError, "acquire", "SDK returned a null recording buffer");
        auto pixels = std::make_shared<std::vector<std::uint16_t>>(std::size_t(mode_.width) * mode_.height);
        std::memcpy(pixels->data(), source, pixels->size() * 2);
        auto after = structure<SLivePrms>();
        if (!recordingStopped_) { if (auto r = liveInfo(after); !r) return r; }
        // Live counters are documented for acquisition; sequence statistics are post-acquisition only.
        // Reserve the slot currently being written; completed-frame counters lag that write.
        const std::uint64_t afterCount = std::uint64_t(std::max(0, int(after.NumFrames)));
        if (ringMode && (afterCount < next_ || afterCount - next_ >= std::uint64_t(buffers_ - 1))) {
            if (acquisition_.queuePolicy == QueuePolicy::Lossless) return fail(ErrorCode::FrameLost, "acquire", "recording buffer overwritten during copy");
            return {}; // Retry with the latest frame, never publish a torn buffer.
        }
        frame = makeFrame(std::move(pixels));
        ++delivered_;
        if (finiteRing_ && delivered_ >= acquisition_.frameCount && !recordingStopped_) {
            if (auto r = checked(api_.fluoro_grabber_stop(), "vip_fluoro_grabber_stop(finiteRing)"); !r) return r;
            recordingStopped_ = true;
            if (acquisition_.queuePolicy == QueuePolicy::Lossless) {
                auto stats = structure<SSeqStats>();
                if (auto r = sequenceInfo(stats); !r) return r;
            }
        }
        return {};
    }
    Result trigger() override {
        if (mode_.continuous || radPending_ || radExposing_) return fail(ErrorCode::InvalidState, "trigger", "no idle software-triggered exposure");
        radPending_ = true;
        return {};
    }
    Result stop() override {
        if (!grabbing_) return {};
        const auto result = mode_.continuous ? (recordingStopped_ ? Result{} : checked(api_.fluoro_grabber_stop(), "vip_fluoro_grabber_stop")) : checked(api_.reset_state(), "vip_reset_state");
        if (result) grabbing_ = false;
        return result;
    }
    Result beginCalibration(const CalibrationOptions& options) override {
        auto raw = structure<SModeInfo>();
        if (auto r = checked(api_.get_mode_info(info_.selectedMode, &raw), "vip_get_mode_info"); !r) return r;
        if (options.kind == CalibrationKind::Gain && (raw.AcqType & VIP_ACQ_MASK) != VIP_ACQ_TYPE_CONTINUOUS)
            return fail(ErrorCode::Unsupported, "calibrate", "interactive gain protocol currently supports continuous modes only");
        if (raw.AcqType & VIP_CB_DYNAMIC_GAIN) return fail(ErrorCode::Unsupported, "calibrate", "dynamic-gain calibration requires a different protocol");
        if (auto r = checked(api_.reset_state(), "vip_reset_state"); !r) return r;
        if (auto r = checked(api_.set_num_cal_frames(info_.selectedMode, options.frames), "vip_set_num_cal_frames"); !r) return r;
        // Persist invalidation BEFORE calibration can change vendor templates. Even if a later
        // metadata query fails or the process exits, reconnect must not replay stale overrides.
        for (auto kind : {TemplateKind::Offset, TemplateKind::Gain}) {
            if (kind == TemplateKind::Gain && options.kind != CalibrationKind::Gain) continue;
            const auto marker = invalidationPath(kind);
            std::filesystem::create_directories(marker.parent_path());
            std::ofstream output(marker, std::ios::trunc); output << "calibration-started\n"; output.close();
            if (!output) return fail(ErrorCode::IoError, "calibrate", "cannot invalidate imported template before calibration");
        }
        calibration_ = options; calibrating_ = true; configured_ = false; sawIncomplete_ = false; flatDone_ = false; maxFlat_ = 0;
        progress_ = {CalibrationStage::Preparing, 0, options.frames};
        if (options.kind == CalibrationKind::Offset) return checked(api_.offset_cal(info_.selectedMode), "vip_offset_cal");
        if (auto r = checked(api_.gain_cal_prepare(info_.selectedMode, 0), "vip_gain_cal_prepare"); !r) return r;
        return checked(api_.sw_handshaking(VIP_SW_PREPARE, TRUE), "vip_sw_handshaking(PREPARE)");
    }
    Result pollCalibration(CalibrationProgress& progress) override {
        UQueryProgInfo query{}; query.qpi.StructSize = sizeof(SQueryProgInfo);
        if (auto r = checked(api_.query_prog_info(HCP_U_QPI, &query), "vip_query_prog_info"); !r) return r;
        const auto& q = query.qpi;
        if (q.Cancellation) return fail(ErrorCode::Canceled, "calibrate", "SDK canceled calibration");
        sawIncomplete_ |= !q.Complete;
        if (calibration_.kind == CalibrationKind::Offset) progress_.stage = CalibrationStage::DarkField;
        else if (progress_.stage == CalibrationStage::Preparing && q.ReadyForPulse) progress_.stage = CalibrationStage::AwaitingXRayOn;
        else if (progress_.stage == CalibrationStage::FlatField) {
            flatDone_ |= q.NumFrames >= calibration_.frames || q.NumFrames < maxFlat_;
            maxFlat_ = std::max(maxFlat_, q.NumFrames);
            if (flatDone_ && q.ReadyForPulse) progress_.stage = CalibrationStage::AwaitingXRayOff;
        }
        progress_.completedFrames = std::clamp(q.NumFrames, 0, calibration_.frames);
        if (progress_.stage == CalibrationStage::DarkField && q.Complete && sawIncomplete_) {
            if (auto r = checked(api_.cal_end(), "vip_cal_end"); !r) return r;
            calibrating_ = false; progress_.stage = CalibrationStage::Completed;
            DeviceInfo refreshed;
            if (auto r = this->query(refreshed); !r) return r;
        }
        progress = progress_;
        return {};
    }
    Result confirmXRay(bool enabled) override {
        if ((enabled && progress_.stage != CalibrationStage::AwaitingXRayOn) ||
            (!enabled && progress_.stage != CalibrationStage::AwaitingXRayOff))
            return fail(ErrorCode::InvalidState, "confirmXRay", "unexpected confirmation");
        if (auto r = checked(api_.sw_handshaking(VIP_SW_VALID_XRAYS, enabled), "vip_sw_handshaking(VALID_XRAYS)"); !r) return r;
        progress_.stage = enabled ? CalibrationStage::FlatField : CalibrationStage::DarkField;
        progress_.completedFrames = 0;
        return {};
    }
    Result cancelCalibration() override {
        if (!calibrating_) return {};
        if (auto r = checked(api_.reset_state(), "vip_reset_state"); !r) return r;
        const auto r = checked(api_.cal_end(), "vip_cal_end(cancel)");
        if (r) { calibrating_ = false; progress_.stage = CalibrationStage::Canceled; }
        return r;
    }
    Result exportTemplate(TemplateKind kind, const std::filesystem::path& path) override {
        const auto& m = selectedMode();
        std::vector<WORD> pixels(std::size_t(m.width) * m.height);
        const int image = imageType(kind);
        if (image < 0) return fail(ErrorCode::InvalidArgument, "exportTemplate", "invalid template kind");
        if (auto r = checked(api_.get_image(m.id, image, m.width, m.height, pixels.data()), "vip_get_image(template)"); !r) return r;
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size() * 2));
        stream.close();
        return stream ? Result{} : fail(ErrorCode::IoError, "exportTemplate", "cannot write template pixels");
    }
    Result importTemplate(TemplateKind kind, const std::filesystem::path& path) override {
        if (auto r = checked(api_.select_mode(info_.selectedMode), "vip_select_mode(template reload)"); !r) return r;
        if (auto r = loadTemplates(); !r) return r;
        return applyTemplate(kind, path, true);
    }
private:
    Result applyTemplate(TemplateKind kind, const std::filesystem::path& path, bool persist) {
        const auto m = selectedMode();
        std::vector<WORD> pixels(std::size_t(m.width) * m.height);
        if (std::filesystem::file_size(path) != pixels.size() * 2) return fail(ErrorCode::TemplateMismatch, "importTemplate", "wrong calibration image dimensions");
        std::ifstream input(path, std::ios::binary);
        input.read(reinterpret_cast<char*>(pixels.data()), std::streamsize(pixels.size() * 2));
        if (!input) return fail(ErrorCode::IoError, "importTemplate", "cannot read template pixels");
        const int image = imageType(kind);
        if (image < 0) return fail(ErrorCode::InvalidArgument, "importTemplate", "invalid template kind");
        if (auto r = checked(api_.put_image(m.id, image, m.width, m.height, pixels.data()), "vip_put_image(template)"); !r) return r;
        // put_image loads correction data. Read back from the SDK, not from our input file.
        std::vector<WORD> verify(pixels.size());
        if (auto r = checked(api_.get_image(m.id, image, m.width, m.height, verify.data()), "vip_get_image(template verify)"); !r) return r;
        if (pixels != verify) return fail(ErrorCode::TemplateMismatch, "importTemplate", "SDK template read-back differs after reload");
        DeviceInfo refreshed;
        if (auto r = query(refreshed); !r) return r;
        // put_image is a load API, not a documented durable-file contract. Persist our own
        // verified overlay and replay it on connect/mode selection; never overwrite vendor filenames.
        if (persist) {
            const auto destination = templatePath(kind);
            std::filesystem::create_directories(destination.parent_path());
            const auto staging = destination.parent_path() / ("stage-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
            if (!std::filesystem::create_directory(staging))
                return fail(ErrorCode::IoError, "importTemplate", "cannot allocate overlay staging directory");
            struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{staging};
            const auto stagedFile = staging / "pixels.bin";
            std::ofstream file(stagedFile, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size() * 2));
            file.close();
            if (!file) return fail(ErrorCode::IoError, "importTemplate", "cannot persist template overlay");
            if (!MoveFileExW(stagedFile.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return fail(ErrorCode::IoError, "importTemplate", "cannot publish template overlay", int(GetLastError()));
            std::filesystem::remove(invalidationPath(kind));
        }
        return {};
    }
    std::filesystem::path templatePath(TemplateKind kind) const {
        const auto& m = selectedMode();
        constexpr char hex[] = "0123456789abcdef";
        std::string identity;
        for (unsigned char c : info_.identity) { identity += hex[c >> 4]; identity += hex[c & 15]; }
        return working_ / ".varex4343he-templates" / identity /
            ("mode-" + std::to_string(m.id) + "-" + std::to_string(m.width) + "x" + std::to_string(m.height) + "-" + std::to_string(int(kind)) + ".bin");
    }
    std::filesystem::path invalidationPath(TemplateKind kind) const {
        auto path = templatePath(kind); path += ".invalidated"; return path;
    }
    Result loadTemplates() {
        for (auto kind : {TemplateKind::Offset, TemplateKind::Gain, TemplateKind::Defect}) {
            const auto path = templatePath(kind);
            if (std::filesystem::exists(path) && !std::filesystem::exists(invalidationPath(kind))) {
                if (auto r = applyTemplate(kind, path, false); !r) return r;
            }
        }
        return {};
    }
    const ModeInfo& selectedMode() const {
        return *std::find_if(info_.modes.begin(), info_.modes.end(), [&](const auto& m) { return m.id == info_.selectedMode; });
    }
    static int imageType(TemplateKind kind) {
        switch (kind) { case TemplateKind::Offset: return VIP_OFFSET_IMAGE;
        case TemplateKind::Gain: return VIP_GAIN_IMAGE; case TemplateKind::Defect: return VIP_BASE_DEFECT_IMAGE; }
        return -1;
    }
    Frame makeFrame(std::shared_ptr<const std::vector<std::uint16_t>> pixels) {
        return {next_++, mode_.width, mode_.height, std::size_t(mode_.width) * 2, mode_.validBits,
            std::chrono::system_clock::now(), std::move(pixels)};
    }
    Result liveInfo(SLivePrms& live) {
        if (auto r = checked(api_.fluoro_get_prms(HCP_FLU_LIVE_PRMS, &live), "vip_fluoro_get_prms"); !r) return r;
        if (live.ErrorCode) return checked(live.ErrorCode, "SDK acquisition status");
        if (live.NumFrames < 0) return fail(ErrorCode::SdkError, "acquire", "invalid SDK live counter");
        if (live.TotalDrops && acquisition_.queuePolicy == QueuePolicy::Lossless)
            return fail(ErrorCode::FrameLost, "acquire", "SDK reported dropped detector frames");
        return {};
    }
    Result sequenceInfo(SSeqStats& stats) {
        if (auto r = checked(api_.fluoro_get_prms(HCP_FLU_STATS_PRMS, &stats), "vip_fluoro_get_prms(sequence)"); !r) return r;
        if (stats.DropFrms || stats.HookOverrun)
            return fail(ErrorCode::FrameLost, "acquire", "SDK sequence reports loss or hook overrun");
        if (stats.CaptFrms < 0 || (stats.CaptFrms && (stats.EndIdx < 0 || stats.EndIdx >= buffers_)))
            return fail(ErrorCode::SdkError, "acquire", "invalid SDK sequence counters");
        return {};
    }
    Result pollRad(std::optional<Frame>& frame) {
        UQueryProgInfo q{}; q.qpi.StructSize = sizeof(SQueryProgInfo);
        if (auto r = checked(api_.query_prog_info(HCP_U_QPI, &q), "vip_query_prog_info"); !r) return r;
        if (radPending_ && q.qpi.ReadyForPulse && !radExposing_) {
            if (auto r = checked(api_.sw_handshaking(VIP_SW_VALID_XRAYS, TRUE), "vip_sw_handshaking(VALID_XRAYS)"); !r) return r;
            radPending_ = false; radExposing_ = true; radSawIncomplete_ = !q.qpi.Complete;
        } else if (radExposing_) {
            radSawIncomplete_ |= !q.qpi.Complete;
            if (!q.qpi.Complete || !radSawIncomplete_ || q.qpi.NumFrames < 1) return {};

            if (auto r = checked(api_.sw_handshaking(VIP_SW_VALID_XRAYS, FALSE), "vip_sw_handshaking(VALID_XRAYS)"); !r) return r;
            if (auto r = checked(api_.sw_handshaking(VIP_SW_PREPARE, FALSE), "vip_sw_handshaking(PREPARE)"); !r) return r;
            auto pixels = std::make_shared<std::vector<std::uint16_t>>(std::size_t(mode_.width) * mode_.height);
            if (auto r = checked(api_.get_image(mode_.id, VIP_CURRENT_IMAGE, mode_.width, mode_.height, pixels->data()), "vip_get_image"); !r) return r;
            frame = makeFrame(std::move(pixels)); radExposing_ = false;
            if (next_ <= acquisition_.frameCount) return checked(api_.sw_handshaking(VIP_SW_PREPARE, TRUE), "vip_sw_handshaking(PREPARE)");
        }
        return {};
    }
    std::filesystem::path working_;
    HMODULE module_ = nullptr;
    Api api_;
    bool ownsSession_ = false, openAttempted_ = false, connected_ = false, grabbing_ = false, calibrating_ = false;
    bool configured_ = false;
    int configuredMode_ = -1;
    double configuredRate_ = 0.0;
    Trigger configuredTrigger_ = Trigger::FreeRunning;
    bool recordingStopped_ = false, finiteRing_ = false, radSawIncomplete_ = false;
    bool radPending_ = false, radExposing_ = false, sawIncomplete_ = false, flatDone_ = false;
    int buffers_ = 0, maxFlat_ = 0;
    std::uint64_t next_ = 1, delivered_ = 0;
    DeviceInfo info_;
    ModeInfo mode_;
    AcquisitionOptions acquisition_;
    CalibrationOptions calibration_;
    CalibrationProgress progress_;
};
} // namespace
std::unique_ptr<Backend> makeVcpBackend() { return std::make_unique<VcpBackend>(); }
} // namespace varex4343he
