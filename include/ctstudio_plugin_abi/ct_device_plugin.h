#ifndef CTSTUDIO_PLUGIN_ABI_CT_DEVICE_PLUGIN_H
#define CTSTUDIO_PLUGIN_ABI_CT_DEVICE_PLUGIN_H

#include "ct_plugin_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CtDetectorConfig {
    uint32_t struct_size;
    double exposure_ms;
    double gain;
    int32_t binning;
    int32_t width;
    int32_t height;
    int32_t pixel_bits;
} CtDetectorConfig;

typedef struct CtDetectorStatus {
    uint32_t struct_size;
    int32_t connected;
    int32_t acquiring;
    int32_t faulted;
    uint64_t frames_captured;
    char last_error[256];
} CtDetectorStatus;

typedef struct CtDetectorFrame {
    uint32_t struct_size;
    int32_t width;
    int32_t height;
    uint32_t stride_bytes;
    int32_t format; /* CtPixelFormat */
    uint64_t frame_index;
    int64_t timestamp_ms;
    const void *pixels;
    size_t pixel_bytes;
    void *release_ctx;
    void (CT_PLUGIN_CALL *release_fn)(void *release_ctx);
} CtDetectorFrame;

typedef struct CtDetectorPluginV1 {
    uint32_t struct_size;
    const char *device_model;
    void *(CT_PLUGIN_CALL *create)(const CtPluginHostApi *host);
    void (CT_PLUGIN_CALL *destroy)(void *instance);
    int32_t (CT_PLUGIN_CALL *connect)(void *instance, char *err_buf, size_t err_buf_size);
    int32_t (CT_PLUGIN_CALL *disconnect)(void *instance);
    int32_t (CT_PLUGIN_CALL *configure)(void *instance,
                                        const CtDetectorConfig *cfg,
                                        char *err_buf,
                                        size_t err_buf_size);
    int32_t (CT_PLUGIN_CALL *start)(void *instance,
                                    uint64_t epoch,
                                    char *err_buf,
                                    size_t err_buf_size);
    int32_t (CT_PLUGIN_CALL *trigger)(void *instance,
                                      uint64_t trigger_id,
                                      char *err_buf,
                                      size_t err_buf_size);
    int32_t (CT_PLUGIN_CALL *stop)(void *instance);
    int32_t (CT_PLUGIN_CALL *poll_frame)(void *instance,
                                         int32_t timeout_ms,
                                         CtDetectorFrame *out_frame,
                                         char *err_buf,
                                         size_t err_buf_size);
    int32_t (CT_PLUGIN_CALL *get_status)(void *instance, CtDetectorStatus *out_status);
} CtDetectorPluginV1;

#ifdef __cplusplus
}
#endif

#endif /* CTSTUDIO_PLUGIN_ABI_CT_DEVICE_PLUGIN_H */
