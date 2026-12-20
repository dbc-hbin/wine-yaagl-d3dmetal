/* Guest-side D3D12 device handling shared by the FSR providers. */
#pragma once

#include "unknwn.h"

/* Streamline proxies do not have the native CrossArchitecture object layout.
 * Query StreamlineRetrieveBaseInterface before crossing into the sidecar.
 * On success the caller owns the returned reference for the bridge call. */
static inline IUnknown *fsr_streamline_base_device(IUnknown *device)
{
    static const IID iid = {0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
    IUnknown *base;

    if (FAILED(IUnknown_QueryInterface(device, &iid, (void **)&base))) return NULL;
    return base;
}
