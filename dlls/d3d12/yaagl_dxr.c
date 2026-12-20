/* DXR shader table compatibility for the ARM64X GPTK 4.0b4 runtime.
 * Only selected for Zenless Zone Zero. Keep the device and state object
 * identities: D3DMetal also consumes these objects through other APIs. */
#define COBJMACROS
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "windef.h"
#include "winbase.h"
#include "initguid.h"
#include "d3d12.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(yaagl_dxr);

static const GUID storage_key = {0x2169cd0a,0xc649,0x453b,{0xbd,0xd4,0x9a,0xa2,0x41,0xb6,0x41,0x58}};

/* IRShaderIdentifier: only hit groups consume intersection. */
struct shader_id
{
    UINT64 intersection, shader, local_samplers, padding;
};
C_ASSERT(sizeof(struct shader_id) == D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);

struct id_copy
{
    struct shader_id id;
    struct id_copy *next;
};

/* D3D12 requires returned pointers to live as long as the state object.
 * SetPrivateDataInterface owns the dispatch table and its immutable copies,
 * without retaining the state object itself or caching its address globally. */
struct shader_storage
{
    IUnknown IUnknown_iface;
    LONG refs;
    ID3D12StateObjectPropertiesVtbl calls;
    const ID3D12StateObjectPropertiesVtbl *original;
    SRWLOCK lock;
    struct id_copy *ids;
};

static ULONG WINAPI storage_addref(IUnknown *iface)
{
    struct shader_storage *storage = CONTAINING_RECORD(iface, struct shader_storage, IUnknown_iface);
    return InterlockedIncrement(&storage->refs);
}

static ULONG WINAPI storage_release(IUnknown *iface)
{
    struct shader_storage *storage = CONTAINING_RECORD(iface, struct shader_storage, IUnknown_iface);
    ULONG refs = InterlockedDecrement(&storage->refs);
    struct id_copy *copy;

    if (!refs)
    {
        while ((copy = storage->ids))
        {
            storage->ids = copy->next;
            free(copy);
        }
        free(storage);
    }
    return refs;
}

static HRESULT WINAPI storage_query(IUnknown *iface, REFIID iid, void **out)
{
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown)) return E_NOINTERFACE;
    *out = iface;
    storage_addref(iface);
    return S_OK;
}

static const IUnknownVtbl storage_vtbl = {storage_query, storage_addref, storage_release};

static void *WINAPI shader_identifier(ID3D12StateObjectProperties *props, const WCHAR *name)
{
    struct shader_storage *storage = CONTAINING_RECORD(props->lpVtbl, struct shader_storage, calls);
    void *original = storage->original->GetShaderIdentifier(props, name);
    struct shader_id id;
    struct id_copy *copy;

    if (!original) return NULL;
    memcpy(&id, original, sizeof(id));
    if (id.intersection || !id.shader) return original;
    /* A closest-hit-only group can also have zero intersection. GPTK reports
     * UINT32_MAX for a hit group name (not a function); never tag one. */
    if (storage->original->GetShaderStackSize(props, name) >= UINT32_MAX) return original;

    /* Unity 3.4 skips the entire record when fewer than two of the first
     * eight bytes are nonzero. Leave the real handle at offset 8 untouched. */
    id.intersection = 0x0101000000000000ULL;
    AcquireSRWLockExclusive(&storage->lock);
    for (copy = storage->ids; copy; copy = copy->next)
        if (!memcmp(&copy->id, &id, sizeof(id))) break;
    if (!copy && (copy = malloc(sizeof(*copy))))
    {
        copy->id = id;
        copy->next = storage->ids;
        storage->ids = copy;
        TRACE("Adapted non-hit shader %s.\n", debugstr_w(name));
    }
    ReleaseSRWLockExclusive(&storage->lock);
    return copy ? &copy->id : original;
}

static void adapt_state(IUnknown *object)
{
    ID3D12StateObjectProperties *props;
    ID3D12StateObject *state;
    struct shader_storage *storage;

    if (FAILED(IUnknown_QueryInterface(object, &IID_ID3D12StateObject, (void **)&state))) return;
    if (SUCCEEDED(ID3D12StateObject_QueryInterface(state, &IID_ID3D12StateObjectProperties, (void **)&props)))
    {
        if (props->lpVtbl->GetShaderIdentifier != shader_identifier && (storage = calloc(1, sizeof(*storage))))
        {
            storage->IUnknown_iface.lpVtbl = &storage_vtbl;
            storage->refs = 1;
            storage->original = props->lpVtbl;
            storage->calls = *props->lpVtbl;
            storage->calls.GetShaderIdentifier = shader_identifier;
            if (SUCCEEDED(ID3D12StateObject_SetPrivateDataInterface(state, &storage_key, &storage->IUnknown_iface)))
                props->lpVtbl = &storage->calls;
            else
                WARN("State object refused shader identifier storage.\n");
            storage_release(&storage->IUnknown_iface);
        }
        ID3D12StateObjectProperties_Release(props);
    }
    ID3D12StateObject_Release(state);
}

/* Wine 12's headers end at Device10. GPTK 4b4 exposes Device15 on the
 * same pointer. Preserve the four Device11-14 and eleven Device15 entries
 * even though this layer only calls methods from the common prefix. */
static const GUID device15_iid = {0x76cff76f,0x1e9b,0x4450,{0x8c,0xdc,0x34,0xf1,0xaf,0x78,0x8e,0x5b}};
static const ID3D12Device10Vtbl *original_device;
static struct
{
    ID3D12Device10Vtbl base;
    FARPROC device11_to_14[4];
    FARPROC device15[11];
} device_calls;
static SRWLOCK device_lock = SRWLOCK_INIT;

static HRESULT WINAPI create_state(ID3D12Device10 *device, const D3D12_STATE_OBJECT_DESC *desc,
                                   REFIID iid, void **out)
{
    HRESULT hr = original_device->CreateStateObject(device, desc, iid, out);
    if (SUCCEEDED(hr) && out && *out) adapt_state(*out);
    return hr;
}

static HRESULT WINAPI add_to_state(ID3D12Device10 *device, const D3D12_STATE_OBJECT_DESC *desc,
                                   ID3D12StateObject *parent, REFIID iid, void **out)
{
    HRESULT hr = original_device->AddToStateObject(device, desc, parent, iid, out);
    if (SUCCEEDED(hr) && out && *out) adapt_state(*out);
    return hr;
}

/* This layer and the original factory must outlive all COM references. */
static INIT_ONCE factory_once = INIT_ONCE_STATIC_INIT;
static HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);

static BOOL WINAPI load_factory(INIT_ONCE *once, void *param, void **context)
{
    HMODULE self, module;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            (const WCHAR *)load_factory, &self)) return FALSE;
    if (!(module = LoadLibraryExW(L"yaagl_gptk12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32))) return FALSE;
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    if (!create_device) FreeLibrary(module);
    return !!create_device;
}

HRESULT WINAPI yaagl_create_device(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID iid, void **out)
{
    ID3D12Device10 *device;
    HRESULT hr;

    if (!InitOnceExecuteOnce(&factory_once, load_factory, NULL, NULL))
    {
        ERR("Could not load the original GPTK 4b4 D3D12 factory.\n");
        return E_FAIL;
    }
    hr = create_device(adapter, level, iid, out);
    if (FAILED(hr) || !out || !*out) return hr;
    if (FAILED(IUnknown_QueryInterface((IUnknown *)*out, &device15_iid, (void **)&device))) return hr;

    /* GPTK 4b4 uses a single device implementation. Never reuse its dispatch
     * table for a different provider or wrap an already returned device twice. */
    AcquireSRWLockExclusive(&device_lock);
    if (!original_device)
    {
        original_device = device->lpVtbl;
        memcpy(&device_calls, original_device, sizeof(device_calls));
        device_calls.base.CreateStateObject = create_state;
        device_calls.base.AddToStateObject = add_to_state;
    }
    if (device->lpVtbl == original_device)
        InterlockedExchangePointer((void **)&device->lpVtbl, &device_calls.base);
    ReleaseSRWLockExclusive(&device_lock);
    ID3D12Device10_Release(device);
    return hr;
}
