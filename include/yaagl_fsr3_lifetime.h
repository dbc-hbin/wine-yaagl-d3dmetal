#ifndef YAAGL_FSR3_LIFETIME_H
#define YAAGL_FSR3_LIFETIME_H

#include "../d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/api/include/ffx_api.h"

/* Private PE component, packaged beside the original native FFX DLL. */
#define YAAGL_FSR3_LIFETIME_DLL L"yaagl_fsr3_lifetime.dll"
#define YAAGL_FSR3_PROVIDER_ID UINT64_C(0xf600000000c01006)

/* Private configure operation, accepted only by the source lifetime provider. */
#define YAAGL_FSR3_CONFIGURE_RETIRE UINT64_C(0x5941474c00000001)
struct yaagl_fsr3_retire_desc
{
    ffxConfigureDescHeader header;
    const ffxAllocationCallbacks *allocation;
    ffxApiMessage message;
    uint32_t debug_level;
};

enum yaagl_fsr3_install_result
{
    YAAGL_FSR3_INSTALL_ERROR = -1,
    YAAGL_FSR3_INSTALL_UNSUPPORTED = 0,
    YAAGL_FSR3_INSTALL_OK = 1
};

typedef int (*yaagl_fsr3_install_func)(void *native_module);

#endif
