#ifndef CTSTUDIO_PLUGIN_ABI_CT_ALGORITHM_PLUGIN_H
#define CTSTUDIO_PLUGIN_ABI_CT_ALGORITHM_PLUGIN_H

#include "ct_plugin_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum CtParamKind {
    CT_PARAM_INT = 1,
    CT_PARAM_DOUBLE = 2,
    CT_PARAM_BOOL = 3,
    CT_PARAM_ENUM = 4,
    CT_PARAM_FILEPATH = 5
} CtParamKind;

typedef struct CtParamSpec {
    uint32_t struct_size;
    const char *key;
    const char *label;
    const char *tooltip;
    int32_t kind; /* CtParamKind */
    double default_number;
    double min_value;
    double max_value;
    double step;
    int32_t decimals;
    int32_t default_bool;
    const char *default_text;
    const char *unit;
    const char *const *enum_labels;
    const char *const *enum_values;
    size_t enum_count;
} CtParamSpec;

typedef struct CtParamValue {
    uint32_t struct_size;
    const char *key;
    int32_t kind; /* CtParamKind */
    double number_value;
    int32_t bool_value;
    const char *text_value;
} CtParamValue;

typedef struct CtAlgorithmExecuteContext {
    uint32_t struct_size;
    const CtPluginHostApi *host;
    const CtParamValue *params;
    size_t param_count;
    char *summary_buf;
    size_t summary_buf_size;
    char *error_buf;
    size_t error_buf_size;
} CtAlgorithmExecuteContext;

typedef struct CtAlgorithmPluginV1 {
    uint32_t struct_size;
    const char *ribbon_page;
    const char *ribbon_group;
    const char *icon_name;
    int32_t is_input_read_only;
    int32_t (CT_PLUGIN_CALL *get_params)(const CtParamSpec **out_specs, size_t *out_count);
    int32_t (CT_PLUGIN_CALL *execute)(const CtImageView *input,
                                      CtMutableImageView *output,
                                      CtAlgorithmExecuteContext *ctx);
} CtAlgorithmPluginV1;

#ifdef __cplusplus
}
#endif

#endif /* CTSTUDIO_PLUGIN_ABI_CT_ALGORITHM_PLUGIN_H */
