#ifndef CTSTUDIO_PLUGIN_ABI_CT_PLUGIN_COMMON_H
#define CTSTUDIO_PLUGIN_ABI_CT_PLUGIN_COMMON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CT_PLUGIN_ABI_MAJOR 1u
#define CT_PLUGIN_ABI_MINOR 0u
#define CT_PLUGIN_MAKE_ABI_VERSION(major, minor) \
    ((((uint32_t)(major) & 0xFFFFu) << 16) | ((uint32_t)(minor) & 0xFFFFu))
#define CT_PLUGIN_ABI_VERSION \
    CT_PLUGIN_MAKE_ABI_VERSION(CT_PLUGIN_ABI_MAJOR, CT_PLUGIN_ABI_MINOR)

#define CT_PLUGIN_ENTRY_SYMBOL "ct_plugin_get_descriptor"

#if defined(_WIN32)
#  define CT_PLUGIN_CALL __cdecl
#  define CT_PLUGIN_EXPORT __declspec(dllexport)
#else
#  define CT_PLUGIN_CALL
#  define CT_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

typedef enum CtPluginStatus {
    CT_PLUGIN_OK = 0,
    CT_PLUGIN_ERR_INVALID_ARG = 1,
    CT_PLUGIN_ERR_ABI_MISMATCH = 2,
    CT_PLUGIN_ERR_UNSUPPORTED = 3,
    CT_PLUGIN_ERR_CANCELED = 4,
    CT_PLUGIN_ERR_INTERNAL = 5,
    CT_PLUGIN_ERR_FAULT = 6,
    CT_PLUGIN_ERR_DENIED = 7,
    CT_PLUGIN_ERR_TIMEOUT = 8
} CtPluginStatus;

typedef enum CtPluginKind {
    CT_PLUGIN_KIND_ALGORITHM = 1,
    CT_PLUGIN_KIND_DETECTOR = 2
} CtPluginKind;

typedef enum CtPixelFormat {
    CT_PIXEL_GRAY8 = 1,
    CT_PIXEL_GRAY16 = 2,
    CT_PIXEL_FLOAT32 = 3
} CtPixelFormat;

typedef enum CtLogLevel {
    CT_LOG_DEBUG = 0,
    CT_LOG_INFO = 1,
    CT_LOG_WARN = 2,
    CT_LOG_ERROR = 3
} CtLogLevel;

typedef struct CtImageView {
    uint32_t struct_size;
    int32_t width;
    int32_t height;
    uint32_t stride_bytes;
    int32_t format; /* CtPixelFormat */
    const void *data;
} CtImageView;

typedef struct CtMutableImageView {
    uint32_t struct_size;
    int32_t width;
    int32_t height;
    uint32_t stride_bytes;
    int32_t format; /* CtPixelFormat */
    void *data;
} CtMutableImageView;

typedef struct CtPluginHostApi {
    uint32_t struct_size;
    void *host_ctx;
    void (CT_PLUGIN_CALL *log)(void *host_ctx, int32_t level, const char *message);
    int32_t (CT_PLUGIN_CALL *is_canceled)(void *host_ctx);
    void (CT_PLUGIN_CALL *report_progress)(void *host_ctx, int32_t percent);
} CtPluginHostApi;

typedef struct CtPluginDescriptor {
    uint32_t struct_size;
    uint32_t abi_version;
    int32_t kind; /* CtPluginKind */
    const char *id;
    const char *name;
    const char *version;
    const char *vendor;
    const char *description;
    const void *api_table; /* CtAlgorithmPluginV1* or CtDetectorPluginV1* */
} CtPluginDescriptor;

typedef const CtPluginDescriptor *(CT_PLUGIN_CALL *CtPluginGetDescriptorFn)(void);

CT_PLUGIN_EXPORT const CtPluginDescriptor *CT_PLUGIN_CALL ct_plugin_get_descriptor(void);

#ifdef __cplusplus
}
#endif

#endif /* CTSTUDIO_PLUGIN_ABI_CT_PLUGIN_COMMON_H */
