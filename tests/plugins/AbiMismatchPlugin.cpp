#include "ctstudio_plugin_abi/ct_algorithm_plugin.h"

namespace {

const CtPluginDescriptor kBadDescriptor{
    static_cast<uint32_t>(sizeof(CtPluginDescriptor)),
    CT_PLUGIN_MAKE_ABI_VERSION(CT_PLUGIN_ABI_MAJOR + 99u, 0u),
    CT_PLUGIN_KIND_ALGORITHM,
    "com.ctstudio.test.abi_mismatch",
    "ABI Mismatch Test Plugin",
    "99.0.0",
    "CTStudio Test",
    "Deliberate major ABI mismatch for host validation",
    nullptr
};

} // namespace

extern "C" CT_PLUGIN_EXPORT const CtPluginDescriptor *CT_PLUGIN_CALL ct_plugin_get_descriptor(void) {
    return &kBadDescriptor;
}
