#pragma once

// Header-only C++17 SDK for CTStudio external algorithm & detector plugins.
// Intentionally independent of Qt, OpenCV, and CTStudio internal headers so
// third-party customers can build DLLs with only include/ctstudio_plugin_*.

#include "../ctstudio_plugin_abi/ct_algorithm_plugin.h"
#include "../ctstudio_plugin_abi/ct_device_plugin.h"

#include <cstring>
#include <exception>
#include <string>

namespace ct::sdk {

inline void copyText(char *dst, size_t dstSize, const char *src) noexcept {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t len = std::strlen(src);
    const size_t n = (len < dstSize - 1) ? len : (dstSize - 1);
    if (n > 0) std::memcpy(dst, src, n);
    dst[n] = '\0';
}

inline void copyText(char *dst, size_t dstSize, const std::string &src) noexcept {
    copyText(dst, dstSize, src.c_str());
}

inline const CtParamValue *findParam(const CtAlgorithmExecuteContext *ctx,
                                     const char *key) noexcept {
    if (!ctx || !ctx->params || !key) return nullptr;
    for (size_t i = 0; i < ctx->param_count; ++i) {
        if (ctx->params[i].key && std::strcmp(ctx->params[i].key, key) == 0) {
            return &ctx->params[i];
        }
    }
    return nullptr;
}

inline double paramDouble(const CtAlgorithmExecuteContext *ctx,
                          const char *key,
                          double fallback) noexcept {
    const auto *p = findParam(ctx, key);
    return p ? p->number_value : fallback;
}

inline int32_t paramInt(const CtAlgorithmExecuteContext *ctx,
                        const char *key,
                        int32_t fallback) noexcept {
    const auto *p = findParam(ctx, key);
    return p ? static_cast<int32_t>(p->number_value) : fallback;
}

inline bool paramBool(const CtAlgorithmExecuteContext *ctx,
                      const char *key,
                      bool fallback) noexcept {
    const auto *p = findParam(ctx, key);
    return p ? (p->bool_value != 0) : fallback;
}

inline const char *paramText(const CtAlgorithmExecuteContext *ctx,
                             const char *key,
                             const char *fallback = "") noexcept {
    const auto *p = findParam(ctx, key);
    return (p && p->text_value) ? p->text_value : fallback;
}

inline constexpr CtParamSpec makeNumberParam(const char *key,
                                             const char *label,
                                             const char *tooltip,
                                             int32_t kind,
                                             double defVal,
                                             double minVal,
                                             double maxVal,
                                             double stepVal,
                                             int32_t decimals,
                                             const char *unit = "") noexcept {
    return CtParamSpec{
        static_cast<uint32_t>(sizeof(CtParamSpec)),
        key,
        label,
        tooltip,
        kind,
        defVal,
        minVal,
        maxVal,
        stepVal,
        decimals,
        0,
        "",
        unit,
        nullptr,
        nullptr,
        0};
}

inline constexpr CtParamSpec makeBoolParam(const char *key,
                                           const char *label,
                                           const char *tooltip,
                                           bool defVal) noexcept {
    return CtParamSpec{
        static_cast<uint32_t>(sizeof(CtParamSpec)),
        key,
        label,
        tooltip,
        CT_PARAM_BOOL,
        0.0,
        0.0,
        1.0,
        1.0,
        0,
        defVal ? 1 : 0,
        "",
        "",
        nullptr,
        nullptr,
        0};
}

inline bool hostIsCanceled(const CtPluginHostApi *host) noexcept {
    return host && host->is_canceled && host->is_canceled(host->host_ctx) != 0;
}

inline void hostProgress(const CtPluginHostApi *host, int32_t percent) noexcept {
    if (host && host->report_progress) {
        host->report_progress(host->host_ctx, percent);
    }
}

inline void hostLog(const CtPluginHostApi *host, int32_t level, const char *msg) noexcept {
    if (host && host->log && msg) {
        host->log(host->host_ctx, level, msg);
    }
}

template <typename Fn>
inline int32_t guardCall(Fn &&fn,
                         char *errBuf = nullptr,
                         size_t errBufSize = 0,
                         int32_t fallback = CT_PLUGIN_ERR_INTERNAL) noexcept {
    try {
        return fn();
    } catch (const std::exception &ex) {
        copyText(errBuf, errBufSize, ex.what());
        return fallback;
    } catch (...) {
        copyText(errBuf, errBufSize, "Unhandled C++ exception inside plugin");
        return fallback;
    }
}

} // namespace ct::sdk
