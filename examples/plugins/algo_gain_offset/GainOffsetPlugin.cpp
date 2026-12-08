#include "ctstudio_plugin_sdk/PluginSdk.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

constexpr CtParamSpec kParams[] = {
    ct::sdk::makeNumberParam(
        "gain", "增益系数", "线性像素增益乘数 (y = x * gain + offset)",
        CT_PARAM_DOUBLE, 1.25, 0.1, 5.0, 0.05, 2, "x"),
    ct::sdk::makeNumberParam(
        "offset", "偏置补偿", "线性强度加减偏置值",
        CT_PARAM_DOUBLE, 0.0, -10000.0, 10000.0, 10.0, 1, ""),
    ct::sdk::makeBoolParam(
        "invert", "灰度反相", "在增益与偏置之后对输出动态范围取反",
        false),
    ct::sdk::makeNumberParam(
        "delay_ms", "模拟耗时", "每步检查取消并报告进度的可选模拟耗时",
        CT_PARAM_INT, 0.0, 0.0, 5000.0, 10.0, 0, "ms"),
    ct::sdk::makeBoolParam(
        "simulate_fault", "故障隔离测试", "内部开关：触发可控硬件/SEH异常用于验证宿主隔离",
        false)
};

int32_t CT_PLUGIN_CALL getParams(const CtParamSpec **outSpecs, size_t *outCount) {
    if (!outSpecs || !outCount) return CT_PLUGIN_ERR_INVALID_ARG;
    *outSpecs = kParams;
    *outCount = sizeof(kParams) / sizeof(kParams[0]);
    return CT_PLUGIN_OK;
}

int32_t CT_PLUGIN_CALL executeAlgo(const CtImageView *input,
                                   CtMutableImageView *output,
                                   CtAlgorithmExecuteContext *ctx) {
    return ct::sdk::guardCall([&]() -> int32_t {
        if (!input || !output || !ctx ||
            input->struct_size < sizeof(CtImageView) ||
            output->struct_size < sizeof(CtMutableImageView) ||
            ctx->struct_size < sizeof(CtAlgorithmExecuteContext)) {
            if (ctx) ct::sdk::copyText(ctx->error_buf, ctx->error_buf_size, "Invalid ABI struct");
            return CT_PLUGIN_ERR_INVALID_ARG;
        }
        if (!input->data || !output->data || input->width <= 0 || input->height <= 0 ||
            input->width != output->width || input->height != output->height ||
            input->format != output->format) {
            ct::sdk::copyText(ctx->error_buf, ctx->error_buf_size, "Incompatible input/output view");
            return CT_PLUGIN_ERR_INVALID_ARG;
        }

        if (ct::sdk::paramBool(ctx, "simulate_fault", false)) {
#ifdef _WIN32
            RaiseException(0xE0C70001u, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
            return CT_PLUGIN_ERR_FAULT;
#endif
        }

        const double gain = std::clamp(ct::sdk::paramDouble(ctx, "gain", 1.25), 0.1, 10.0);
        const double offset = ct::sdk::paramDouble(ctx, "offset", 0.0);
        const bool invert = ct::sdk::paramBool(ctx, "invert", false);
        const int32_t delayMs = std::clamp(ct::sdk::paramInt(ctx, "delay_ms", 0), 0, 5000);

        if (delayMs > 0) {
            const int slices = std::max(1, delayMs / 5);
            for (int s = 0; s < slices; ++s) {
                if (ct::sdk::hostIsCanceled(ctx->host)) {
                    ct::sdk::copyText(ctx->error_buf, ctx->error_buf_size, "Canceled by user");
                    return CT_PLUGIN_ERR_CANCELED;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ct::sdk::hostProgress(ctx->host, (s + 1) * 50 / slices);
            }
        }

        const int w = input->width;
        const int h = input->height;
        const auto *inBase = static_cast<const uint8_t *>(input->data);
        auto *outBase = static_cast<uint8_t *>(output->data);

        for (int y = 0; y < h; ++y) {
            if ((y & 63) == 0 && ct::sdk::hostIsCanceled(ctx->host)) {
                ct::sdk::copyText(ctx->error_buf, ctx->error_buf_size, "Canceled during processing");
                return CT_PLUGIN_ERR_CANCELED;
            }
            const uint8_t *srcRow = inBase + static_cast<size_t>(y) * input->stride_bytes;
            uint8_t *dstRow = outBase + static_cast<size_t>(y) * output->stride_bytes;

            if (input->format == CT_PIXEL_GRAY8) {
                auto *dst = dstRow;
                for (int x = 0; x < w; ++x) {
                    double v = static_cast<double>(srcRow[x]) * gain + offset;
                    v = std::clamp(v, 0.0, 255.0);
                    if (invert) v = 255.0 - v;
                    dst[x] = static_cast<uint8_t>(std::lround(v));
                }
            } else if (input->format == CT_PIXEL_GRAY16) {
                const auto *src16 = reinterpret_cast<const uint16_t *>(srcRow);
                auto *dst16 = reinterpret_cast<uint16_t *>(dstRow);
                for (int x = 0; x < w; ++x) {
                    double v = static_cast<double>(src16[x]) * gain + offset;
                    v = std::clamp(v, 0.0, 65535.0);
                    if (invert) v = 65535.0 - v;
                    dst16[x] = static_cast<uint16_t>(std::lround(v));
                }
            } else if (input->format == CT_PIXEL_FLOAT32) {
                const auto *srcF = reinterpret_cast<const float *>(srcRow);
                auto *dstF = reinterpret_cast<float *>(dstRow);
                for (int x = 0; x < w; ++x) {
                    const float inVal = std::isfinite(srcF[x]) ? srcF[x] : 0.0f;
                    double v = static_cast<double>(inVal) * gain + offset;
                    v = std::clamp(v, 0.0, 65535.0);
                    if (invert) v = 65535.0 - v;
                    dstF[x] = static_cast<float>(v);
                }
            } else {
                ct::sdk::copyText(ctx->error_buf, ctx->error_buf_size, "Unsupported pixel format");
                return CT_PLUGIN_ERR_UNSUPPORTED;
            }
        }

        ct::sdk::hostProgress(ctx->host, 100);
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "Gain=%.2f Offset=%.1f%s",
                      gain, offset, invert ? " (Invert)" : "");
        ct::sdk::copyText(ctx->summary_buf, ctx->summary_buf_size, buf);
        return CT_PLUGIN_OK;
    }, ctx ? ctx->error_buf : nullptr, ctx ? ctx->error_buf_size : 0);
}

const CtAlgorithmPluginV1 kAlgoV1{
    static_cast<uint32_t>(sizeof(CtAlgorithmPluginV1)),
    "图像增强与校准",
    "插件扩展",
    "plug_connected",
    1,
    &getParams,
    &executeAlgo
};

const CtPluginDescriptor kDescriptor{
    static_cast<uint32_t>(sizeof(CtPluginDescriptor)),
    CT_PLUGIN_ABI_VERSION,
    CT_PLUGIN_KIND_ALGORITHM,
    "com.ctstudio.example.gain_offset",
    "线性增益与偏置（插件）",
    "1.0.0",
    "CTStudio SDK Example",
    "C ABI 示例算法插件：线性增益、偏置与反相",
    &kAlgoV1
};

} // namespace

extern "C" CT_PLUGIN_EXPORT const CtPluginDescriptor *CT_PLUGIN_CALL ct_plugin_get_descriptor(void) {
    return &kDescriptor;
}
