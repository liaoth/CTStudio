#include "ctstudio_plugin_sdk/PluginSdk.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace {

struct FrameAlloc {
    std::vector<uint16_t> pixels;
};

void CT_PLUGIN_CALL releaseFrameBuffer(void *ctx) {
    delete static_cast<FrameAlloc *>(ctx);
}

struct SimDetectorInstance {
    const CtPluginHostApi *host = nullptr;
    std::mutex mutex;
    bool connected = false;
    bool acquiring = false;
    uint64_t epoch = 0;
    uint64_t frameCounter = 0;
    CtDetectorConfig cfg{
        static_cast<uint32_t>(sizeof(CtDetectorConfig)),
        50.0,
        1.0,
        1,
        256,
        192,
        16};
    std::deque<std::unique_ptr<FrameAlloc>> queue;
};

int64_t nowEpochMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::unique_ptr<FrameAlloc> generateSyntheticFrame(const SimDetectorInstance &inst,
                                                   uint64_t idx) {
    auto alloc = std::make_unique<FrameAlloc>();
    const int w = std::max(8, inst.cfg.width);
    const int h = std::max(8, inst.cfg.height);
    alloc->pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    const int cx = (w / 2) + static_cast<int>((idx % 7) * 4 - 12);
    const int cy = h / 2;
    for (int y = 0; y < h; ++y) {
        uint16_t *row = alloc->pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            const int dx = x - cx;
            const int dy = y - cy;
            const int r2 = dx * dx + dy * dy;
            uint32_t val = 12000u + static_cast<uint32_t>((x * 40 + y * 20) & 0x1FFFu);
            if (r2 < 900) val += 18000u;
            if (r2 < 225) val += 12000u;
            row[x] = static_cast<uint16_t>(std::min<uint32_t>(val, 65535u));
        }
    }
    return alloc;
}

void *CT_PLUGIN_CALL simCreate(const CtPluginHostApi *host) {
    auto *inst = new SimDetectorInstance();
    inst->host = host;
    return inst;
}

void CT_PLUGIN_CALL simDestroy(void *instance) {
    delete static_cast<SimDetectorInstance *>(instance);
}

int32_t CT_PLUGIN_CALL simConnect(void *instance, char *errBuf, size_t errBufSize) {
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!instance) return CT_PLUGIN_ERR_INVALID_ARG;
        auto *inst = static_cast<SimDetectorInstance *>(instance);
        std::lock_guard<std::mutex> lock(inst->mutex);
        inst->connected = true;
        ct::sdk::hostLog(inst->host, CT_LOG_INFO, "SimDetector plugin connected");
        return CT_PLUGIN_OK;
    }, errBuf, errBufSize);
}

int32_t CT_PLUGIN_CALL simDisconnect(void *instance) {
    if (!instance) return CT_PLUGIN_ERR_INVALID_ARG;
    auto *inst = static_cast<SimDetectorInstance *>(instance);
    std::lock_guard<std::mutex> lock(inst->mutex);
    inst->acquiring = false;
    inst->connected = false;
    inst->queue.clear();
    return CT_PLUGIN_OK;
}

int32_t CT_PLUGIN_CALL simConfigure(void *instance,
                                    const CtDetectorConfig *cfg,
                                    char *errBuf,
                                    size_t errBufSize) {
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!instance || !cfg || cfg->struct_size < sizeof(CtDetectorConfig)) {
            ct::sdk::copyText(errBuf, errBufSize, "Invalid CtDetectorConfig");
            return CT_PLUGIN_ERR_INVALID_ARG;
        }
        auto *inst = static_cast<SimDetectorInstance *>(instance);
        std::lock_guard<std::mutex> lock(inst->mutex);
        inst->cfg = *cfg;
        inst->cfg.width = std::clamp(inst->cfg.width, 8, 4096);
        inst->cfg.height = std::clamp(inst->cfg.height, 8, 4096);
        return CT_PLUGIN_OK;
    }, errBuf, errBufSize);
}

int32_t CT_PLUGIN_CALL simStart(void *instance, uint64_t epoch, char *errBuf, size_t errBufSize) {
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!instance) return CT_PLUGIN_ERR_INVALID_ARG;
        auto *inst = static_cast<SimDetectorInstance *>(instance);
        std::lock_guard<std::mutex> lock(inst->mutex);
        if (!inst->connected) {
            ct::sdk::copyText(errBuf, errBufSize, "Detector not connected");
            return CT_PLUGIN_ERR_INTERNAL;
        }
        inst->acquiring = true;
        inst->epoch = epoch;
        inst->queue.clear();
        return CT_PLUGIN_OK;
    }, errBuf, errBufSize);
}

int32_t CT_PLUGIN_CALL simTrigger(void *instance,
                                  uint64_t triggerId,
                                  char *errBuf,
                                  size_t errBufSize) {
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!instance) return CT_PLUGIN_ERR_INVALID_ARG;
        auto *inst = static_cast<SimDetectorInstance *>(instance);
        std::lock_guard<std::mutex> lock(inst->mutex);
        if (!inst->connected || !inst->acquiring) {
            ct::sdk::copyText(errBuf, errBufSize, "Detector not acquiring");
            return CT_PLUGIN_ERR_INTERNAL;
        }
        const uint64_t idx = ++inst->frameCounter;
        (void)triggerId;
        inst->queue.push_back(generateSyntheticFrame(*inst, idx));
        return CT_PLUGIN_OK;
    }, errBuf, errBufSize);
}

int32_t CT_PLUGIN_CALL simStop(void *instance) {
    if (!instance) return CT_PLUGIN_ERR_INVALID_ARG;
    auto *inst = static_cast<SimDetectorInstance *>(instance);
    std::lock_guard<std::mutex> lock(inst->mutex);
    inst->acquiring = false;
    return CT_PLUGIN_OK;
}

int32_t CT_PLUGIN_CALL simPollFrame(void *instance,
                                    int32_t timeoutMs,
                                    CtDetectorFrame *outFrame,
                                    char *errBuf,
                                    size_t errBufSize) {
    (void)timeoutMs;
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!instance || !outFrame || outFrame->struct_size < sizeof(CtDetectorFrame)) {
            ct::sdk::copyText(errBuf, errBufSize, "Invalid CtDetectorFrame");
            return CT_PLUGIN_ERR_INVALID_ARG;
        }
        auto *inst = static_cast<SimDetectorInstance *>(instance);
        std::lock_guard<std::mutex> lock(inst->mutex);
        if (inst->queue.empty()) {
            return CT_PLUGIN_ERR_TIMEOUT;
        }
        auto alloc = std::move(inst->queue.front());
        inst->queue.pop_front();
        const int w = std::max(8, inst->cfg.width);
        const int h = std::max(8, inst->cfg.height);
        outFrame->width = w;
        outFrame->height = h;
        outFrame->stride_bytes = static_cast<uint32_t>(w * 2);
        outFrame->format = CT_PIXEL_GRAY16;
        outFrame->frame_index = inst->frameCounter;
        outFrame->timestamp_ms = nowEpochMs();
        outFrame->pixels = alloc->pixels.data();
        outFrame->pixel_bytes = alloc->pixels.size() * sizeof(uint16_t);
        outFrame->release_ctx = alloc.release();
        outFrame->release_fn = &releaseFrameBuffer;
        return CT_PLUGIN_OK;
    }, errBuf, errBufSize);
}

int32_t CT_PLUGIN_CALL simGetStatus(void *instance, CtDetectorStatus *outStatus) {
    if (!instance || !outStatus || outStatus->struct_size < sizeof(CtDetectorStatus)) {
        return CT_PLUGIN_ERR_INVALID_ARG;
    }
    auto *inst = static_cast<SimDetectorInstance *>(instance);
    std::lock_guard<std::mutex> lock(inst->mutex);
    outStatus->connected = inst->connected ? 1 : 0;
    outStatus->acquiring = inst->acquiring ? 1 : 0;
    outStatus->faulted = 0;
    outStatus->frames_captured = inst->frameCounter;
    outStatus->last_error[0] = '\0';
    return CT_PLUGIN_OK;
}

const CtDetectorPluginV1 kDetectorV1{
    static_cast<uint32_t>(sizeof(CtDetectorPluginV1)),
    "CTStudio SimPlugin FlatPanel 256x192",
    &simCreate,
    &simDestroy,
    &simConnect,
    &simDisconnect,
    &simConfigure,
    &simStart,
    &simTrigger,
    &simStop,
    &simPollFrame,
    &simGetStatus
};

const CtPluginDescriptor kDescriptor{
    static_cast<uint32_t>(sizeof(CtPluginDescriptor)),
    CT_PLUGIN_ABI_VERSION,
    CT_PLUGIN_KIND_DETECTOR,
    "com.ctstudio.example.sim_detector",
    "模拟平板探测器插件",
    "1.0.0",
    "CTStudio SDK Example",
    "C ABI 示例探测器插件：生成 16-bit 合成体模帧",
    &kDetectorV1
};

} // namespace

extern "C" CT_PLUGIN_EXPORT const CtPluginDescriptor *CT_PLUGIN_CALL ct_plugin_get_descriptor(void) {
    return &kDescriptor;
}
