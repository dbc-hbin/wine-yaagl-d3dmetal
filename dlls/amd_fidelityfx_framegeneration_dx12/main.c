/*
 * FidelityFX frame-generation builtin.
 *
 * The native DLL owns every frame-interpolation swapchain.  Only the
 * interpolation workload is replaced; presentation, pacing and UI composition
 * remain in the native implementation.
 */
#define COBJMACROS

#include <stdbool.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "objbase.h"
#include "d3d12.h"
#include "dxgi1_6.h"
#include "unixlib.h"
#include "wine/debug.h"
#include "../../include/yaagl_fsr3_lifetime.h"
#include "../../include/yaagl_fsr_device.h"

#include "../../d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/api/include/ffx_api.h"
#include "../../d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#include "../../d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

#define AUTOMATIC_PROVIDER_ID UINT64_C(0x5941474647000001)
#define METALFX_PROVIDER_ID   UINT64_C(0x4d46584647000001)
#define BACKEND_DX12_DESC_TYPE 2u
#define BRIDGE_INELIGIBLE 4u
#define MAX_DESCRIPTOR_CHAIN 64u

WINE_DEFAULT_DEBUG_CHANNEL(yaagl_fsr_fg);

static const char automatic_provider_name[] =
    "Yaagl automatic frame generation (MetalFX or native FSR)";
static const char metalfx_provider_name[] = "MetalFX frame generation";

struct backend_dx12_desc
{
    ffxCreateContextDescHeader header;
    void *device;
};

/*
 * This is the stable SDK 2.1 interface, not the old concrete C++ class.
 *
 * IDXGISwapChain4 contributes its complete inherited vtable (41 entries).
 * The Microsoft C++ ABI then contributes one deleting-destructor entry.
 * The custom methods follow in their declaration order.  In particular,
 * setFrameGenerationConfig and waitForPresents are entries 54 and 55.
 *
 * Embedding the SDK's C IDXGISwapChain4Vtbl derives the inherited portion
 * rather than duplicating or guessing its offsets.  Unused custom methods
 * still have their real signatures.
 */
#if defined(__i386__)
# define FG_METHOD __attribute__((thiscall))
#else
# define FG_METHOD
#endif

struct stable_swapchain;

struct stable_swapchain_vtbl
{
    IDXGISwapChain4Vtbl dxgi;
    void *(FG_METHOD *deleting_destructor)(struct stable_swapchain *, unsigned int);
    void (FG_METHOD *present_passthrough)(struct stable_swapchain *, UINT, UINT);
    void (FG_METHOD *present_with_ui)(struct stable_swapchain *, UINT, UINT);
    void (FG_METHOD *dispatch_interpolation)(struct stable_swapchain *,
                                            struct FfxApiResource *,
                                            struct FfxApiResource *);
    void (FG_METHOD *present_interpolated)(struct stable_swapchain *, UINT, UINT);
    bool (FG_METHOD *verify_ui)(struct stable_swapchain *);
    void (FG_METHOD *copy_ui)(struct stable_swapchain *);
    bool (FG_METHOD *verify_backbuffers)(struct stable_swapchain *);
    bool (FG_METHOD *destroy_replacements)(struct stable_swapchain *);
    bool (FG_METHOD *kill_presenter)(struct stable_swapchain *);
    bool (FG_METHOD *spawn_presenter)(struct stable_swapchain *);
    void (FG_METHOD *discard_command_lists)(struct stable_swapchain *);
    IDXGISwapChain4 *(FG_METHOD *real)(struct stable_swapchain *);
    void (FG_METHOD *set_config)(struct stable_swapchain *, const FfxFrameGenerationConfig *);
    bool (FG_METHOD *wait_for_presents)(struct stable_swapchain *);
};

struct stable_swapchain
{
    const struct stable_swapchain_vtbl *lpVtbl;
};

typedef char check_swapchain4_vtable_size[
    sizeof(IDXGISwapChain4Vtbl) == 41 * sizeof(void *) ? 1 : -1];
typedef char check_config_slot[
    offsetof(struct stable_swapchain_vtbl, set_config) == 54 * sizeof(void *) ? 1 : -1];
typedef char check_wait_slot[
    offsetof(struct stable_swapchain_vtbl, wait_for_presents) == 55 * sizeof(void *) ? 1 : -1];

static const GUID stable_swapchain_iid =
{
    0x5f5fa2f5, 0x3bc5, 0x48d8,
    {0xa6, 0x3b, 0xe6, 0x03, 0x18, 0xe3, 0x80, 0x00}
};

struct native_api
{
    ffxReturnCode_t (*create)(ffxContext *, ffxCreateContextDescHeader *,
                                    const ffxAllocationCallbacks *);
    ffxReturnCode_t (*destroy)(ffxContext *, const ffxAllocationCallbacks *);
    ffxReturnCode_t (*configure)(ffxContext *, const ffxConfigureDescHeader *);
    ffxReturnCode_t (*query)(ffxContext *, ffxQueryDescHeader *);
    ffxReturnCode_t (*dispatch)(ffxContext *, const ffxDispatchDescHeader *);
    FfxApiPresentCallbackFunc default_present;
    BOOL source_lifetime;
};

typedef ffxReturnCode_t (FG_METHOD *native_swapchain_create_func)(
    void *, ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks **);
static ffxReturnCode_t FG_METHOD native_swapchain_create(
    void *, ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks **);

static HINSTANCE builtin_instance;
static INIT_ONCE native_once = INIT_ONCE_STATIC_INIT;
static struct native_api native;
static const BYTE *native_swapchain_base;
static native_swapchain_create_func native_swapchain_create_original;
static DWORD callback_tls = TLS_OUT_OF_INDEXES;
static LONG64 next_present_source;

enum context_mode
{
    CONTEXT_NATIVE,
    MODE_PENDING,
    CONTEXT_METALFX,
    CONTEXT_SWAPCHAIN
};

struct fg_context;

struct callback_binding
{
    struct callback_binding *next;
    struct fg_context *context;
    FfxApiPresentCallbackFunc present;
    void *present_user;
    FfxApiFrameGenerationDispatchFunc generate;
    void *generate_user;
    BOOL only_generated;
};

struct callback_scope
{
    struct callback_scope *previous;
    struct fg_context *context;
};

static BOOL binding_matches(
    const struct callback_binding *binding,
    const struct ffxConfigureDescFrameGeneration *desc)
{
    return binding && binding->present == desc->presentCallback &&
        binding->present_user == desc->presentCallbackUserContext &&
        binding->generate == desc->frameGenerationCallback &&
        binding->generate_user == desc->frameGenerationCallbackUserContext &&
        binding->only_generated == desc->onlyPresentGenerated;
}

struct frame_config_snapshot
{
    uint64_t frame_id;
    struct FfxApiResource hudless;
};

struct prepare_desc_prefix
{
    ffxDispatchDescHeader header;
    uint64_t frame_id;
    uint32_t flags;
};

struct fg_context
{
    struct fg_context *next;
    ffxAllocationCallbacks allocation;
    BOOL custom_allocation;
    LONG mode;

    ffxContext original;
    BOOL original_source;
    uint64_t translated;
    uint64_t present_source;
    IUnknown *device;

    SRWLOCK configure_lock;
    SRWLOCK original_lock;
    CRITICAL_SECTION dispatch_lock;

    LONG references;
    LONG closing;

    struct stable_swapchain *swapchain;
    struct callback_binding *binding;
    struct callback_binding *native_bindings;
    struct callback_binding *active_native_binding;
    struct ffxConfigureDescFrameGeneration native_config;
    BOOL native_config_valid;

    struct FfxApiResource hudless;
    struct frame_config_snapshot frame_configs[YAAGL_FSR_FG_MAX_PENDING_FRAMES];
    unsigned frame_config_count;
    uint64_t frame_config_retirement;
    uint32_t display_width;
    uint32_t display_height;
    uint32_t max_render_width;
    uint32_t max_render_height;
    uint32_t hudless_format;
    uint64_t last_prepare_frame_id;
    ffxApiMessage message;
    uint32_t debug_level;
    BOOL have_last_prepare_frame_id;
    BOOL debug_checking;
    BOOL depth_infinite;
    BOOL enabled;
};

static enum context_mode context_mode(const struct fg_context *context)
{
    return InterlockedCompareExchange((LONG *)&context->mode, 0, 0);
}

static SRWLOCK contexts_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE contexts_changed = CONDITION_VARIABLE_INIT;
static struct fg_context *contexts;
static SRWLOCK debug_lock = SRWLOCK_INIT;
static ffxApiMessage global_message;
static uint32_t global_debug_level;

static BOOL native_image_matches(HMODULE module)
{
    static const GUID pdb = {0xf977ea5e, 0xeaed, 0x467f,
        {0x80, 0x0d, 0xe4, 0x37, 0xac, 0x3b, 0x9e, 0x74}};
    const BYTE *base = (const BYTE *)module;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY *directory;
    const IMAGE_DEBUG_DIRECTORY *debug;
    DWORD size, i;

    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return FALSE;
    size = nt->OptionalHeader.SizeOfImage;
    if (size != 0x247a000) return FALSE;
    directory = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (directory->VirtualAddress > size || directory->Size > size - directory->VirtualAddress)
        return FALSE;
    debug = (const IMAGE_DEBUG_DIRECTORY *)(base + directory->VirtualAddress);
    for (i = 0; i < directory->Size / sizeof(*debug); ++i)
    {
        const BYTE *cv;
        DWORD age;
        if (debug[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || debug[i].SizeOfData < 24 ||
            debug[i].AddressOfRawData > size ||
            debug[i].SizeOfData > size - debug[i].AddressOfRawData) continue;
        cv = base + debug[i].AddressOfRawData;
        memcpy(&age, cv + 20, sizeof(age));
        if (!memcmp(cv, "RSDS", 4) && !memcmp(cv + 4, &pdb, sizeof(pdb)) && age == 1)
            return TRUE;
    }
    return FALSE;
}

static FfxApiPresentCallbackFunc native_default_present(HMODULE module)
{
    /* Native FG binary 3f5e674a59b40075...:
     * stable set_config substitutes RVA 0xf5600 and NULL user context.
     * Its presenter runs the callback, then Present, on the same thread.
     * Other native builds retain their original callback configuration.
     */
    static const BYTE entry[] = {
        0x40, 0x55, 0x53, 0x56, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x8d, 0xac, 0x24, 0xd0, 0xfe, 0xff, 0xff,
        0x48, 0x81, 0xec, 0x30, 0x02, 0x00, 0x00
    };
    const BYTE *base = (const BYTE *)module;
    WCHAR option[2];

    if (GetEnvironmentVariableW(L"YAAGL_D3DMETAL_ASYNC", option, ARRAYSIZE(option)) != 1 ||
        option[0] != '1' || !native_image_matches(module) ||
        memcmp(base + 0xf5600, entry, sizeof(entry))) return NULL;
    return (FfxApiPresentCallbackFunc)(base + 0xf5600);
}

static const BYTE *native_swapchain_create_base(HMODULE module, const struct native_api *api)
{
    static const BYTE allocation[] = {
        0x48, 0x8b, 0x41, 0x08, 0xba, 0x18, 0x00, 0x00,
        0x00, 0x48, 0x8b, 0x09, 0xff, 0xd0, 0xeb, 0x0b
    };
    static const BYTE failure[] = {
        0x85, 0xc0, 0x0f, 0x84, 0x37, 0xff, 0xff, 0xff,
        0xb8, 0x03, 0x00, 0x00, 0x00, 0xeb, 0x05
    };
    const BYTE *base = (const BYTE *)module;

    if (!native_image_matches(module) ||
        (const void *)api->create != base + 0x1040d0 ||
        (const void *)api->destroy != base + 0x1042b0 ||
        memcmp(base + 0x122ff, allocation, sizeof(allocation)) ||
        memcmp(base + 0x1244a, allocation, sizeof(allocation)) ||
        memcmp(base + 0x1256b, allocation, sizeof(allocation)) ||
        memcmp(base + 0x125d1, failure, sizeof(failure)) ||
        *(const void *const *)(base + 0x24657c8) != base + 0x12290) return NULL;
    return base;
}

static void install_native_swapchain_rollback(HMODULE module, const struct native_api *api)
{
    const BYTE *base = native_swapchain_create_base(module, api);
    HMODULE pinned;
    DWORD protection, unused;
    void **slot;

    if (!base) return;
    /*
     * Intercept only the built-in SDK swapchain provider, not ffxCreateContext:
     * an AMD driver external provider may retain its allocation callbacks.
     * Native objects/module already have process lifetime; pin this code too
     * before publishing its address into the native provider's vtable.
     */
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (const WCHAR *)native_swapchain_create, &pinned)) return;
    slot = (void **)(base + 0x24657c8);
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return;
    native_swapchain_base = base;
    native_swapchain_create_original = (native_swapchain_create_func)(base + 0x12290);
    InterlockedCompareExchangePointer(slot, (void *)native_swapchain_create, (void *)(base + 0x12290));
    if (!VirtualProtect(slot, sizeof(*slot), protection, &unused))
        ERR("Failed to restore native swapchain provider vtable protection, error %lu.\n", (unsigned long)GetLastError());
}

static BOOL CALLBACK initialize_native(INIT_ONCE *once, void *parameter, void **result)
{
    WCHAR *path;
    DWORD length, directory;
    HMODULE module, helper;
    yaagl_fsr3_install_func install;
    int installed;
    struct native_api api;

    (void)once;
    (void)parameter;
    (void)result;

    path = malloc(32768 * sizeof(*path));
    if (!path) return FALSE;
    /* Builtin module names are virtual system32 paths, not runtime paths. */
    length = GetEnvironmentVariableW(L"YAAGL_FSR_FG_NATIVE_DLL", path, 32768);
    if (length < 3 || length >= 32768 || path[1] != ':' ||
        (path[2] != '\\' && path[2] != '/'))
    {
        free(path);
        return FALSE;
    }
    module = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);

    if (!module || module == builtin_instance)
    {
        if (module) FreeLibrary(module);
        free(path);
        return FALSE;
    }

    memset(&api, 0, sizeof(api));
    api.create = (void *)GetProcAddress(module, "ffxCreateContext");
    api.destroy = (void *)GetProcAddress(module, "ffxDestroyContext");
    api.configure = (void *)GetProcAddress(module, "ffxConfigure");
    api.query = (void *)GetProcAddress(module, "ffxQuery");
    api.dispatch = (void *)GetProcAddress(module, "ffxDispatch");

    if (!api.create || !api.destroy || !api.configure || !api.query || !api.dispatch)
    {
        FreeLibrary(module);
        free(path);
        return FALSE;
    }
    if (native_image_matches(module))
    {
        directory = length;
        while (directory && path[directory - 1] != '\\' && path[directory - 1] != '/')
            --directory;
        if (directory + ARRAYSIZE(YAAGL_FSR3_LIFETIME_DLL) > 32768)
        {
            FreeLibrary(module);
            free(path);
            return FALSE;
        }
        memcpy(path + directory, YAAGL_FSR3_LIFETIME_DLL, sizeof(YAAGL_FSR3_LIFETIME_DLL));
        helper = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        install = helper ? (yaagl_fsr3_install_func)GetProcAddress(helper, "yaagl_fsr3_install") : NULL;
        installed = install ? install(module) : YAAGL_FSR3_INSTALL_ERROR;
        if (helper) FreeLibrary(helper); /* Successful installation pins itself. */
        if (installed == YAAGL_FSR3_INSTALL_ERROR)
        {
            ERR("Failed to initialize the FSR3 lifetime provider.\n");
            FreeLibrary(module);
            free(path);
            return FALSE;
        }
        api.source_lifetime = installed == YAAGL_FSR3_INSTALL_OK;
    }
    free(path);
    api.default_present = native_default_present(module);
    install_native_swapchain_rollback(module, &api);

    /*
     * Keep the module loaded for process lifetime.  Native swapchain objects,
     * their presenter threads and default UI callbacks can outlive contexts.
     */
    native = api;
    return TRUE;
}

static BOOL have_native(void)
{
    return InitOnceExecuteOnce(&native_once, initialize_native, NULL, NULL);
}

static BOOL valid_chain(const ffxApiHeader *header)
{
    unsigned int count = 0;
    while (header)
    {
        if (++count > MAX_DESCRIPTOR_CHAIN) return FALSE;
        header = header->pNext;
    }
    return TRUE;
}

static void initialize_packet(struct yaagl_fsr_fg_packet_header *header,
                              uint32_t size, uint32_t operation, uint64_t context)
{
    header->size = size;
    header->version = YAAGL_FSR_FG_BRIDGE_VERSION;
    header->operation = operation;
    header->result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    header->context = context;
}

static ffxReturnCode_t bridge_call(void *packet)
{
    struct yaagl_fsr_fg_packet_header *header = packet;
    NTSTATUS status = WINE_UNIX_CALL(unix_fsr_fg_api, packet);
    return status ? FFX_API_RETURN_ERROR_RUNTIME_ERROR : header->result;
}

static ffxReturnCode_t retire_translation_frame(uint64_t context, uint64_t frame_id,
                                                struct yaagl_fsr_fg_retire_frame_packet *packet)
{
    memset(packet, 0, sizeof(*packet));
    initialize_packet(&packet->header, sizeof(*packet), YAAGL_FSR_FG_RETIRE_FRAME, context);
    packet->frame_id = frame_id;
    return bridge_call(packet);
}

static ffxReturnCode_t configure_translation(uint64_t context, BOOL enabled)
{
    struct yaagl_fsr_fg_configure_packet packet;
    memset(&packet, 0, sizeof(packet));
    initialize_packet(&packet.header, sizeof(packet), YAAGL_FSR_FG_CONFIGURE, context);
    packet.enabled = !!enabled;
    return bridge_call(&packet);
}

static ffxReturnCode_t destroy_translation(uint64_t context)
{
    struct yaagl_fsr_fg_destroy_packet packet;
    memset(&packet, 0, sizeof(packet));
    initialize_packet(&packet.header, sizeof(packet), YAAGL_FSR_FG_DESTROY, context);
    return bridge_call(&packet);
}

struct native_swapchain_create
{
    const ffxAllocationCallbacks *callbacks;
    const BYTE *base;
    const void *allocation_return;
    void *unpublished;
};

static void *native_swapchain_allocate(void *opaque, uint64_t size)
{
    struct native_swapchain_create *create = opaque;
    const void *caller = __builtin_return_address(0);
    void *memory;

    if (create->callbacks)
        memory = create->callbacks->alloc(create->callbacks->pUserData, size);
    else
    {
        void *(*allocate)(size_t);
        memcpy(&allocate, create->base + 0x106260, sizeof(allocate));
        memory = allocate(size);
    }
    if (caller == create->allocation_return) create->unpublished = memory;
    return memory;
}

static void native_swapchain_deallocate(void *opaque, void *memory)
{
    struct native_swapchain_create *create = opaque;

    if (memory == create->unpublished) create->unpublished = NULL;
    if (create->callbacks)
        create->callbacks->dealloc(create->callbacks->pUserData, memory);
    else
    {
        void (*deallocate)(void *);
        memcpy(&deallocate, create->base + 0x106258, sizeof(deallocate));
        deallocate(memory);
    }
}

static ffxReturnCode_t FG_METHOD native_swapchain_create(
    void *provider, ffxContext *output, ffxCreateContextDescHeader *desc,
    const ffxAllocationCallbacks **allocator)
{
    struct native_swapchain_create create = {0};
    ffxAllocationCallbacks tracked = {&create, native_swapchain_allocate, native_swapchain_deallocate};
    const ffxAllocationCallbacks *tracked_allocator = &tracked;
    ffxReturnCode_t result;
    unsigned int allocation_return;

    switch (desc->type)
    {
    case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12:
        allocation_return = 0x1230d;
        break;
    case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12:
        allocation_return = 0x12458;
        break;
    case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12:
        allocation_return = 0x12579;
        break;
    default:
        return native_swapchain_create_original(provider, output, desc, allocator);
    }

    /*
     * SHA256 3f5e674a59b40075...; provider CreateContext RVA 0x12290.
     * Each identified call constructs the private InternalFgScContext. It is
     * never passed to the factory, swapchain, presenter or GPU backend, and
     * acquires fiSwapChain only on the success path immediately before output
     * publication. Allocator and its callbacks are synchronous API locals;
     * neither InternalFgScContext nor the factory stores them.
     *
     * Track that callsite, not its allocation size or other callback memory.
     * A published handle belongs to native.destroy. Failed unpublished calls
     * leave only this unowned header to reclaim. The effect provider can own
     * partial GPU/backend state and must not use this rollback.
     */
    create.callbacks = *allocator;
    create.base = native_swapchain_base;
    create.allocation_return = create.base + allocation_return;
    result = native_swapchain_create_original(provider, output, desc, &tracked_allocator);
    if (result != FFX_API_RETURN_OK && !*output && create.unpublished)
        native_swapchain_deallocate(&create, create.unpublished);
    return result;
}

static void *allocate_memory(const ffxAllocationCallbacks *callbacks, size_t size)
{
    if (callbacks && callbacks->alloc)
        return callbacks->alloc(callbacks->pUserData, size);
    return malloc(size);
}

static void free_memory(const ffxAllocationCallbacks *callbacks, void *memory)
{
    if (!memory) return;
    if (callbacks && callbacks->dealloc)
        callbacks->dealloc(callbacks->pUserData, memory);
    else
        free(memory);
}

static const ffxAllocationCallbacks *context_allocator(const struct fg_context *context)
{
    return context->custom_allocation ? &context->allocation : NULL;
}

static BOOL matching_allocator(const struct fg_context *context,
                               const ffxAllocationCallbacks *callbacks)
{
    if (!callbacks)
        return !context->allocation.alloc && !context->allocation.dealloc;

    return context->allocation.alloc == callbacks->alloc &&
           context->allocation.dealloc == callbacks->dealloc &&
           context->allocation.pUserData == callbacks->pUserData;
}

static void release_resource(struct FfxApiResource *resource)
{
    if (resource->resource) IUnknown_Release((IUnknown *)resource->resource);
    memset(resource, 0, sizeof(*resource));
}

static void retain_resource(struct FfxApiResource *output,
                            const struct FfxApiResource *input)
{
    *output = *input;
    if (output->resource) IUnknown_AddRef((IUnknown *)output->resource);
}

/* Storage is part of the callback-allocated context. dispatch_lock protects
 * the occupied prefix and prepare history; detached resources release outside it. */
static ffxReturnCode_t snapshot_frame_config(
    struct fg_context *context, const struct ffxConfigureDescFrameGeneration *desc)
{
    struct frame_config_snapshot snapshot = {0}, old = {0};
    unsigned i;

    if (!desc->frameGenerationEnabled) return FFX_API_RETURN_OK;

    snapshot.frame_id = desc->frameID;
    retain_resource(&snapshot.hudless, &desc->HUDLessColor);

    EnterCriticalSection(&context->dispatch_lock);
    for (i = 0; i < context->frame_config_count; ++i)
    {
        if (context->frame_configs[i].frame_id == snapshot.frame_id)
        {
            old = context->frame_configs[i];
            context->frame_configs[i] = snapshot;
            LeaveCriticalSection(&context->dispatch_lock);
            release_resource(&old.hudless);
            return FFX_API_RETURN_OK;
        }
    }
    /* Without a generation callback, future frame IDs have no safe retirement
     * point. Reject growth rather than silently remapping them. */
    if (context->frame_config_count == ARRAY_SIZE(context->frame_configs))
    {
        LeaveCriticalSection(&context->dispatch_lock);
        release_resource(&snapshot.hudless);
        return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    context->frame_configs[context->frame_config_count++] = snapshot;
    LeaveCriticalSection(&context->dispatch_lock);
    return FFX_API_RETURN_OK;
}

static struct frame_config_snapshot *find_frame_config(
    struct fg_context *context, uint64_t frame_id)
{
    struct frame_config_snapshot *snapshot, *best = NULL;
    unsigned i;

    for (i = 0; i < context->frame_config_count; ++i)
    {
        snapshot = &context->frame_configs[i];
        if (snapshot->frame_id == frame_id) return snapshot;
        if (snapshot->frame_id < frame_id &&
            (!best || snapshot->frame_id > best->frame_id))
            best = snapshot;
    }
    return best;
}

/* Pending Prepares retain their exact selected fallbacks, not every config
 * above the oldest Prepare. The forward fallback advances independently;
 * callbacks may finish in any order, including after a much newer frame. */
static void retire_frame_configs(struct fg_context *context, uint64_t completed_frame)
{
    struct yaagl_fsr_fg_retire_frame_packet pending;
    struct frame_config_snapshot *snapshot, *floor,
        discard[ARRAY_SIZE(context->frame_configs)];
    BOOL keep[ARRAY_SIZE(context->frame_configs)] = {FALSE};
    unsigned i, count = 0, kept = 0;

    EnterCriticalSection(&context->dispatch_lock);
    /* Keep the native pending-frame snapshot and PE pruning atomic with Prepare. */
    if (retire_translation_frame(context->translated, completed_frame, &pending) !=
        FFX_API_RETURN_OK)
    {
        LeaveCriticalSection(&context->dispatch_lock);
        return;
    }
    if (completed_frame > context->frame_config_retirement)
        context->frame_config_retirement = completed_frame;
    floor = find_frame_config(context, context->frame_config_retirement);
    if (floor) keep[floor - context->frame_configs] = TRUE;
    for (i = 0; i < pending.pending_frame_count; ++i)
    {
        snapshot = find_frame_config(context, pending.pending_frame_ids[i]);
        if (snapshot) keep[snapshot - context->frame_configs] = TRUE;
    }

    for (i = 0; i < context->frame_config_count; ++i)
    {
        snapshot = &context->frame_configs[i];
        if (keep[i] || snapshot->frame_id > context->frame_config_retirement)
            context->frame_configs[kept++] = *snapshot;
        else
            discard[count++] = *snapshot;
    }
    memset(context->frame_configs + kept, 0,
           (context->frame_config_count - kept) * sizeof(*snapshot));
    context->frame_config_count = kept;
    LeaveCriticalSection(&context->dispatch_lock);

    for (i = 0; i < count; ++i)
        release_resource(&discard[i].hudless);
}

static void clear_frame_configs(struct fg_context *context)
{
    struct frame_config_snapshot discard[ARRAY_SIZE(context->frame_configs)];
    unsigned i, count;

    EnterCriticalSection(&context->dispatch_lock);
    count = context->frame_config_count;
    memcpy(discard, context->frame_configs, count * sizeof(*discard));
    memset(context->frame_configs, 0, count * sizeof(*discard));
    context->frame_config_count = 0;
    context->frame_config_retirement = 0;
    context->have_last_prepare_frame_id = FALSE;
    LeaveCriticalSection(&context->dispatch_lock);

    for (i = 0; i < count; ++i)
        release_resource(&discard[i].hudless);
}

static void store_native_config(struct fg_context *context,
                                const struct ffxConfigureDescFrameGeneration *desc)
{
    struct FfxApiResource hudless;

    if (desc->frameGenerationEnabled &&
        desc->HUDLessColor.resource == context->hudless.resource)
        hudless = desc->HUDLessColor;
    else
    {
        memset(&hudless, 0, sizeof(hudless));
        if (desc->frameGenerationEnabled)
            retain_resource(&hudless, &desc->HUDLessColor);
        release_resource(&context->hudless);
    }
    context->hudless = hudless;
    context->native_config = *desc;
    context->native_config.header.pNext = NULL;
    context->native_config.HUDLessColor = context->hudless;
    context->native_config_valid = TRUE;
}

static struct fg_context *acquire_context(ffxContext *handle)
{
    struct fg_context *context, *found = NULL;

    if (!handle || !*handle) return NULL;
    AcquireSRWLockExclusive(&contexts_lock);
    for (context = contexts; context; context = context->next)
    {
        if (context == *handle && !context->closing)
        {
            ++context->references;
            found = context;
            break;
        }
    }
    ReleaseSRWLockExclusive(&contexts_lock);
    return found;
}

static void release_context(struct fg_context *context)
{
    AcquireSRWLockExclusive(&contexts_lock);
    --context->references;
    if (context->closing && context->references == 1)
        WakeAllConditionVariable(&contexts_changed);
    ReleaseSRWLockExclusive(&contexts_lock);
}

static void report_validation(struct fg_context *context, const WCHAR *message)
{
    ffxApiMessage callback;
    uint32_t level;

    if (!context || !context->debug_checking) return;
    AcquireSRWLockShared(&debug_lock);
    callback = context->message ? context->message : global_message;
    level = context->message ? context->debug_level : global_debug_level;
    ReleaseSRWLockShared(&debug_lock);
    if (callback && (level & FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_ERRORS))
        callback(FFX_API_MESSAGE_TYPE_ERROR, message);
}

static BOOL in_callback(void)
{
    return callback_tls != TLS_OUT_OF_INDEXES && TlsGetValue(callback_tls) != NULL;
}

static BOOL in_context_callback(const struct fg_context *context)
{
    const struct callback_scope *scope;
    for (scope = callback_tls == TLS_OUT_OF_INDEXES ? NULL : TlsGetValue(callback_tls);
         scope; scope = scope->previous)
        if (scope->context == context) return TRUE;
    return FALSE;
}

static void enter_callback(struct callback_scope *scope, struct fg_context *context)
{
    scope->previous = TlsGetValue(callback_tls);
    scope->context = context;
    TlsSetValue(callback_tls, scope);

    AcquireSRWLockExclusive(&contexts_lock);
    ++context->references;
    ReleaseSRWLockExclusive(&contexts_lock);
}

static void leave_callback(struct callback_scope *scope)
{
    TlsSetValue(callback_tls, scope->previous);
    release_context(scope->context);
}

static void clear_native_bindings(struct fg_context *context)
{
    struct callback_binding *binding = context->native_bindings, *next;

    context->native_bindings = NULL;
    context->active_native_binding = NULL;
    while (binding)
    {
        next = binding->next;
        free_memory(context_allocator(context), binding);
        binding = next;
    }
}

/* A successful native configure installs the new target; only after the
 * presenter wait succeeds may callbacks from older configurations be freed. */
static void reclaim_native_bindings(struct fg_context *context)
{
    struct callback_binding **link = &context->native_bindings, *old;

    while (*link)
    {
        if (*link == context->active_native_binding)
        {
            link = &(*link)->next;
            continue;
        }
        old = *link;
        *link = old->next;
        free_memory(context_allocator(context), old);
    }
}

static ffxReturnCode_t compose_present(struct callback_binding *binding,
                                      ffxCallbackDescFrameGenerationPresent *desc)
{
    const uint64_t frame_id = desc->frameID;
    const BOOL generated = desc->isGeneratedFrame;
    struct stable_swapchain *swapchain = binding->context->swapchain;
    IDXGISwapChain4 *real = native.default_present && swapchain
        ? swapchain->lpVtbl->real(swapchain) : NULL;
    FfxApiPresentCallbackFunc callback = binding->present
        ? binding->present : native.default_present;
    ffxReturnCode_t result = callback(desc, binding->present ? binding->present_user : NULL);

    if (real)
    {
        struct yaagl_fsr_fg_present_packet packet;
        memset(&packet, 0, sizeof(packet));
        initialize_packet(&packet.header, sizeof(packet), YAAGL_FSR_FG_PRESENT, 0);
        packet.swapchain = (uintptr_t)real;
        packet.source = binding->context->present_source;
        packet.frame_id = frame_id;
        packet.generated = generated;
        packet.only_generated = binding->only_generated;
        /* Arm after the application callback, which may itself present.
         * The native presenter still calls Present when composition fails.
         */
        bridge_call(&packet);
    }
    return result;
}

static ffxReturnCode_t native_present_callback(ffxCallbackDescFrameGenerationPresent *desc, void *user)
{
    struct callback_binding *binding = user;
    struct callback_scope scope;
    ffxReturnCode_t result;

    enter_callback(&scope, binding->context);
    result = compose_present(binding, desc);
    leave_callback(&scope);
    return result;
}

static ffxReturnCode_t native_generation_callback(ffxDispatchDescFrameGeneration *desc, void *user)
{
    struct callback_binding *binding = user;
    struct callback_scope scope;
    ffxReturnCode_t result;

    enter_callback(&scope, binding->context);
    result = binding->generate(desc, binding->generate_user);
    leave_callback(&scope);
    return result;
}

/* Keep immutable callback targets until the native presenter has drained. */
static ffxReturnCode_t configure_native_callbacks(
    struct fg_context *context, const struct ffxConfigureDescFrameGeneration *desc)
{
    struct ffxConfigureDescFrameGeneration config = *desc;
    struct callback_binding *binding = NULL;
    struct callback_binding *previous = context->active_native_binding;
    ffxReturnCode_t result;

    /* This updates only the effect context. Its currently installed swapchain
     * binding remains live; draining is not equivalent to replacing it.
     */
    if (desc->flags & FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY)
        return native.configure(&context->original, &desc->header);

    if (desc->presentCallback || desc->frameGenerationCallback ||
        (native.default_present && context->swapchain))
    {
        binding = previous;
        if (!binding_matches(binding, desc))
            for (binding = context->native_bindings; binding; binding = binding->next)
                if (binding_matches(binding, desc)) break;
        if (!binding)
        {
            binding = allocate_memory(context_allocator(context), sizeof(*binding));
            if (!binding) return FFX_API_RETURN_ERROR_MEMORY;
            memset(binding, 0, sizeof(*binding));
            binding->context = context;
            binding->present = desc->presentCallback;
            binding->present_user = desc->presentCallbackUserContext;
            binding->generate = desc->frameGenerationCallback;
            binding->generate_user = desc->frameGenerationCallbackUserContext;
            binding->only_generated = desc->onlyPresentGenerated;
            binding->next = context->native_bindings;
            context->native_bindings = binding;
        }
        if (binding->present || (native.default_present && context->swapchain))
        {
            config.presentCallback = native_present_callback;
            config.presentCallbackUserContext = binding;
        }
        if (binding->generate)
        {
            config.frameGenerationCallback = native_generation_callback;
            config.frameGenerationCallbackUserContext = binding;
        }
    }
    result = native.configure(&context->original, &config.header);
    if (result == FFX_API_RETURN_OK)
    {
        context->active_native_binding = binding;
        /* Direct contexts have no presenter callbacks. Otherwise an actual
         * binding change needs a drain barrier; failure keeps old targets. */
        if (!context->swapchain)
        {
            if (context->native_bindings != binding || (binding && binding->next))
                reclaim_native_bindings(context);
        }
        else if (binding != previous &&
                 context->swapchain->lpVtbl->wait_for_presents(context->swapchain))
            reclaim_native_bindings(context);
    }
    return result;
}

static void release_swapchain(struct stable_swapchain *swapchain)
{
    if (swapchain)
        swapchain->lpVtbl->dxgi.Release((IDXGISwapChain4 *)swapchain);
}

static struct stable_swapchain *get_stable_swapchain(void *object)
{
    struct stable_swapchain *result = NULL;
    HRESULT hr;

    if (!object) return NULL;
    hr = IUnknown_QueryInterface((IUnknown *)object, &stable_swapchain_iid,
                                (void **)&result);
    return SUCCEEDED(hr) ? result : NULL;
}

static BOOL claim_swapchain(struct fg_context *context,
                           struct stable_swapchain *swapchain)
{
    struct fg_context *other;
    BOOL available = TRUE;

    AcquireSRWLockExclusive(&contexts_lock);
    for (other = contexts; other; other = other->next)
    {
        if (other != context && context_mode(other) != CONTEXT_SWAPCHAIN &&
            other->swapchain == swapchain)
        {
            available = FALSE;
            break;
        }
    }
    if (available) context->swapchain = swapchain;
    ReleaseSRWLockExclusive(&contexts_lock);
    return available;
}

static void clear_swapchain_claim(struct fg_context *context)
{
    AcquireSRWLockExclusive(&contexts_lock);
    context->swapchain = NULL;
    ReleaseSRWLockExclusive(&contexts_lock);
}

struct normalized_dispatch
{
    /* A pending selection may change before dispatch_context acquires its lock. */
    ffxReturnCode_t metalfx_error;
    BOOL native_only;
    /* Resource states stay in the FFX domain until translated submission. */
    union
    {
        struct yaagl_fsr_fg_prepare_packet prepare;
        struct yaagl_fsr_fg_dispatch_packet generation;
    } packet;
};

static BOOL convert_resource_state_dx12(uint32_t *state)
{
    /* Match the SDK's exact named states, including its composite aliases. */
    switch (*state)
    {
    case FFX_API_RESOURCE_STATE_COMMON:
        *state = D3D12_RESOURCE_STATE_COMMON;
        break;
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS:
        *state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        break;
    case FFX_API_RESOURCE_STATE_COMPUTE_READ:
        *state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        break;
    case FFX_API_RESOURCE_STATE_PIXEL_READ:
        *state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        break;
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        *state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        break;
    case FFX_API_RESOURCE_STATE_COPY_SRC:
        *state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        break;
    case FFX_API_RESOURCE_STATE_COPY_DEST:
        *state = D3D12_RESOURCE_STATE_COPY_DEST;
        break;
    case FFX_API_RESOURCE_STATE_GENERIC_READ:
        *state = D3D12_RESOURCE_STATE_GENERIC_READ;
        break;
    case FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT:
        *state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        break;
    case FFX_API_RESOURCE_STATE_PRESENT:
        *state = D3D12_RESOURCE_STATE_PRESENT;
        break;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET:
        *state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        break;
    case FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT:
        *state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        break;
    default:
        return FALSE;
    }
    return TRUE;
}

static ffxReturnCode_t translated_dispatch(struct fg_context *context,
                                         struct yaagl_fsr_fg_dispatch_packet *packet,
                                         BOOL *submitted)
{
    struct frame_config_snapshot *config;
    config = find_frame_config(context, packet->frame_id);
    if (config && packet->output == (uint64_t)(uintptr_t)config->hudless.resource)
        return FFX_API_RETURN_ERROR_PARAMETER;

    initialize_packet(&packet->header, sizeof(*packet), YAAGL_FSR_FG_DISPATCH,
                      context->translated);
    if (config)
    {
        packet->hudless_color = (uint64_t)(uintptr_t)config->hudless.resource;
        packet->hudless_color_state = config->hudless.state;
    }
    if (!convert_resource_state_dx12(&packet->present_color_state) ||
        !convert_resource_state_dx12(&packet->output_state) ||
        (packet->hudless_color &&
         !convert_resource_state_dx12(&packet->hudless_color_state)))
        return FFX_API_RETURN_ERROR_PARAMETER;

    /*
     * A dispatch error, including result 4, is an error in this already
     * selected mode.  Never run native interpolation for the same frame.
     * Rejections above leave the frame retryable; once the translator sees
     * the frame, this is its single attempt.
     */
    *submitted = TRUE;
    return bridge_call(packet);
}

#define COPY_PREPARE_FIELDS(packet, desc) do \
{ \
    (packet).command_list = (uint64_t)(uintptr_t)(desc)->commandList; \
    (packet).frame_id = (desc)->frameID; \
    (packet).depth = (uint64_t)(uintptr_t)(desc)->depth.resource; \
    (packet).motion_vectors = (uint64_t)(uintptr_t)(desc)->motionVectors.resource; \
    (packet).depth_state = (desc)->depth.state; \
    (packet).motion_vectors_state = (desc)->motionVectors.state; \
    (packet).render_width = (desc)->renderSize.width; \
    (packet).render_height = (desc)->renderSize.height; \
    (packet).flags = (desc)->flags; \
    (packet).jitter_x = (desc)->jitterOffset.x; \
    (packet).jitter_y = (desc)->jitterOffset.y; \
    (packet).motion_scale_x = (desc)->motionVectorScale.x; \
    (packet).motion_scale_y = (desc)->motionVectorScale.y; \
    (packet).frame_time_delta_ms = (desc)->frameTimeDelta; \
    (packet).camera_near = (desc)->cameraNear; \
    (packet).camera_far = (desc)->cameraFar; \
    (packet).camera_fov_vertical_radians = (desc)->cameraFovAngleVertical; \
    (packet).view_space_to_meters = (desc)->viewSpaceToMetersFactor; \
} while (0)

#define COPY_CAMERA_FIELDS(packet, desc) do \
{ \
    memcpy((packet).camera_position, (desc)->cameraPosition, sizeof((packet).camera_position)); \
    memcpy((packet).camera_up, (desc)->cameraUp, sizeof((packet).camera_up)); \
    memcpy((packet).camera_right, (desc)->cameraRight, sizeof((packet).camera_right)); \
    memcpy((packet).camera_forward, (desc)->cameraForward, sizeof((packet).camera_forward)); \
} while (0)

static ffxReturnCode_t translated_prepare(struct fg_context *context,
                                        struct yaagl_fsr_fg_prepare_packet *packet)
{
    ffxReturnCode_t result;
    if (!convert_resource_state_dx12(&packet->depth_state) ||
        !convert_resource_state_dx12(&packet->motion_vectors_state))
        return FFX_API_RETURN_ERROR_PARAMETER;

    initialize_packet(&packet->header, sizeof(*packet), YAAGL_FSR_FG_PREPARE,
                      context->translated);

    if (context->have_last_prepare_frame_id &&
        packet->frame_id != context->last_prepare_frame_id + 1)
        packet->reset = TRUE;

    result = bridge_call(packet);
    if (result == FFX_API_RETURN_OK)
    {
        context->last_prepare_frame_id = packet->frame_id;
        context->have_last_prepare_frame_id = TRUE;
    }
    return result;
}

static ffxReturnCode_t configure_frame_generation(
    struct fg_context *context, const struct ffxConfigureDescFrameGeneration *desc);

/* configure_lock is held; no dispatch lock may be held while installing callbacks. */
static ffxReturnCode_t select_native(struct fg_context *context)
{
    ffxReturnCode_t result = FFX_API_RETURN_OK;

    InterlockedExchange(&context->mode, CONTEXT_NATIVE);
    if (context->native_config_valid)
    {
        struct ffxConfigureDescFrameGeneration config = context->native_config;
        result = configure_frame_generation(context, &config);
    }
    return result;
}

static ffxReturnCode_t validate_public_dispatch(
    const struct fg_context *context, const ffxDispatchDescHeader *header,
    struct normalized_dispatch *normalized)
{
    const enum context_mode mode = context_mode(context);

    memset(normalized, 0, sizeof(*normalized));
    if (header->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION)
    {
        const ffxDispatchDescFrameGeneration *desc = (const void *)header;
        struct yaagl_fsr_fg_dispatch_packet *packet = &normalized->packet.generation;
        int64_t right, bottom;
        unsigned int i;

        if (header->pNext) normalized->metalfx_error = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
        if (mode == CONTEXT_METALFX && normalized->metalfx_error)
            return normalized->metalfx_error;
        if (!desc->commandList || !desc->presentColor.resource ||
            !desc->numGeneratedFrames || desc->numGeneratedFrames > 4 ||
            desc->backbufferTransferFunction > FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB ||
            !isfinite(desc->minMaxLuminance[0]) ||
            !isfinite(desc->minMaxLuminance[1]) ||
            desc->minMaxLuminance[0] > desc->minMaxLuminance[1] ||
            (desc->backbufferTransferFunction == FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ &&
             desc->minMaxLuminance[1] <= 0.0f) ||
            (desc->backbufferTransferFunction == FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB &&
             desc->minMaxLuminance[1] <= desc->minMaxLuminance[0]))
            return FFX_API_RETURN_ERROR_PARAMETER;
        for (i = 0; i < desc->numGeneratedFrames; ++i)
            if (!desc->outputs[i].resource) return FFX_API_RETURN_ERROR_PARAMETER;
        if (!normalized->metalfx_error &&
            (desc->numGeneratedFrames != 1 ||
             desc->outputs[0].resource == desc->presentColor.resource))
            normalized->metalfx_error = FFX_API_RETURN_ERROR_PARAMETER;
        if (mode == CONTEXT_METALFX && normalized->metalfx_error)
            return normalized->metalfx_error;
        if (desc->generationRect.width || desc->generationRect.height)
        {
            right = (int64_t)desc->generationRect.left + desc->generationRect.width;
            bottom = (int64_t)desc->generationRect.top + desc->generationRect.height;
            if (desc->generationRect.left < 0 || desc->generationRect.top < 0 ||
                desc->generationRect.width <= 0 || desc->generationRect.height <= 0 ||
                right > context->display_width || bottom > context->display_height)
                return FFX_API_RETURN_ERROR_PARAMETER;
        }
        packet->command_list = (uint64_t)(uintptr_t)desc->commandList;
        packet->frame_id = desc->frameID;
        packet->present_color = (uint64_t)(uintptr_t)desc->presentColor.resource;
        packet->present_color_state = desc->presentColor.state;
        packet->output = (uint64_t)(uintptr_t)desc->outputs[0].resource;
        packet->output_state = desc->outputs[0].state;
        packet->num_generated_frames = desc->numGeneratedFrames;
        packet->reset = desc->reset;
        packet->backbuffer_transfer_function = desc->backbufferTransferFunction;
        packet->generation_rect_left = desc->generationRect.left;
        packet->generation_rect_top = desc->generationRect.top;
        packet->generation_rect_width = desc->generationRect.width;
        packet->generation_rect_height = desc->generationRect.height;
        packet->min_luminance = desc->minMaxLuminance[0];
        packet->max_luminance = desc->minMaxLuminance[1];
        return FFX_API_RETURN_OK;
    }

    if (header->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE ||
        header->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2)
    {
        struct yaagl_fsr_fg_prepare_packet *packet = &normalized->packet.prepare;
        const ffxApiHeader *entry;
        BOOL have_camera = FALSE;
        unsigned int i;

        if (((const struct prepare_desc_prefix *)header)->flags &
            ~(FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES |
              FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS |
              FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW |
              FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY |
              FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES |
              FFX_FRAMEGENERATION_FLAG_RESERVED_1 |
              FFX_FRAMEGENERATION_FLAG_RESERVED_2))
            return FFX_API_RETURN_ERROR_PARAMETER;

        if (header->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2)
        {
            const struct ffxDispatchDescFrameGenerationPrepareV2 *desc = (const void *)header;
            if (header->pNext)
            {
                normalized->native_only = TRUE;
                normalized->metalfx_error = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
            }
            if (mode == CONTEXT_METALFX && normalized->metalfx_error)
                return normalized->metalfx_error;
            COPY_PREPARE_FIELDS((*packet), desc);
            COPY_CAMERA_FIELDS((*packet), desc);
            packet->reset = desc->reset;
            have_camera = TRUE;
        }
        else
        {
            const struct ffxDispatchDescFrameGenerationPrepare *desc = (const void *)header;
            COPY_PREPARE_FIELDS((*packet), desc);
            /* The pinned provider explicitly ignores V1 unused_reset. */
            for (entry = header->pNext; entry; entry = entry->pNext)
            {
                const struct ffxDispatchDescFrameGenerationPrepareCameraInfo *camera;
                if (entry->type != FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO)
                {
                    normalized->native_only = TRUE;
                    normalized->metalfx_error = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
                    if (mode == CONTEXT_METALFX) return normalized->metalfx_error;
                    break;
                }
                if (have_camera) return FFX_API_RETURN_ERROR_PARAMETER;
                camera = (const void *)entry;
                COPY_CAMERA_FIELDS((*packet), camera);
                have_camera = TRUE;
            }
        }
        packet->camera_info_present = have_camera;
        if (!packet->command_list || !packet->depth || !packet->motion_vectors ||
            packet->depth == packet->motion_vectors || !packet->render_width ||
            !packet->render_height || packet->render_width > context->max_render_width ||
            packet->render_height > context->max_render_height ||
            !isfinite(packet->jitter_x) || !isfinite(packet->jitter_y) ||
            !isfinite(packet->motion_scale_x) || !isfinite(packet->motion_scale_y) ||
            !isfinite(packet->frame_time_delta_ms) || packet->frame_time_delta_ms < 0.0f ||
            !isfinite(packet->camera_near) ||
            (!context->depth_infinite && !isfinite(packet->camera_far)) ||
            !isfinite(packet->camera_fov_vertical_radians) ||
            packet->camera_fov_vertical_radians <= 0.0f ||
            packet->camera_fov_vertical_radians >= 3.141592654f ||
            !isfinite(packet->view_space_to_meters))
            return FFX_API_RETURN_ERROR_PARAMETER;
        if (have_camera)
            for (i = 0; i < 3; ++i)
                if (!isfinite(packet->camera_position[i]) || !isfinite(packet->camera_up[i]) ||
                    !isfinite(packet->camera_right[i]) || !isfinite(packet->camera_forward[i]))
                    return FFX_API_RETURN_ERROR_PARAMETER;
    }
    return FFX_API_RETURN_OK;
}

static BOOL prepare_has_native_only_flags(uint32_t flags)
{
    return !!(flags & (FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES |
                       FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS |
                       FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW |
                       FFX_FRAMEGENERATION_FLAG_RESERVED_1 |
                       FFX_FRAMEGENERATION_FLAG_RESERVED_2));
}

#undef COPY_PREPARE_FIELDS
#undef COPY_CAMERA_FIELDS

static ffxReturnCode_t dispatch_context(struct fg_context *context,
                                      const ffxDispatchDescHeader *desc,
                                      struct normalized_dispatch *normalized)
{
    ffxReturnCode_t result;
    enum context_mode mode;
    BOOL direct_generation = FALSE, submitted = FALSE;
    uint64_t direct_frame = 0;

    if (!in_context_callback(context))
    {
        AcquireSRWLockExclusive(&context->configure_lock);
        if (context_mode(context) == MODE_PENDING)
        {
            if (desc->type != FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE &&
                desc->type != FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2)
            {
                ReleaseSRWLockExclusive(&context->configure_lock);
                return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
            }

            if (normalized->native_only || prepare_has_native_only_flags(
                    normalized->packet.prepare.flags))
            {
                result = select_native(context);
                if (result == FFX_API_RETURN_OK)
                    result = native.dispatch(&context->original, desc);
                ReleaseSRWLockExclusive(&context->configure_lock);
                return result;
            }

            EnterCriticalSection(&context->dispatch_lock);
            result = translated_prepare(context, &normalized->packet.prepare);
            LeaveCriticalSection(&context->dispatch_lock);
            if (result == BRIDGE_INELIGIBLE)
            {
                result = select_native(context);
                if (result == FFX_API_RETURN_OK)
                    result = native.dispatch(&context->original, desc);
            }
            else if (result == FFX_API_RETURN_OK)
            {
                TRACE("MetalFX frame generation selected after successful Prepare.\n");
                InterlockedExchange(&context->mode, CONTEXT_METALFX);
                /* Drain queries that observed the old provider before touching
                 * its effect. Destruction may invoke app debug callbacks, so
                 * never hold this lock while retiring the original. */
                AcquireSRWLockExclusive(&context->original_lock);
                ReleaseSRWLockExclusive(&context->original_lock);
                if (context->original_source)
                {
                    struct yaagl_fsr3_retire_desc retire = {0};
                    ffxReturnCode_t retired;
                    retire.header.type = YAAGL_FSR3_CONFIGURE_RETIRE;
                    retire.allocation = context_allocator(context);
                    retire.message = context->message;
                    retire.debug_level = context->debug_level;
                    retired = native.configure(&context->original, &retire.header);
                    /* Allocation refusal leaves the original effect intact for
                     * normal destruction without changing Prepare's result. */
                    if (retired != FFX_API_RETURN_ERROR_MEMORY)
                        result = retired;
                }
                if (context->native_config_valid)
                {
                    struct ffxConfigureDescFrameGeneration config = context->native_config;
                    ffxReturnCode_t configured = configure_frame_generation(context, &config);
                    if (result == FFX_API_RETURN_OK) result = configured;
                }
            }
            ReleaseSRWLockExclusive(&context->configure_lock);
            return result;
        }
        ReleaseSRWLockExclusive(&context->configure_lock);
    }

    EnterCriticalSection(&context->dispatch_lock);
    mode = context_mode(context);
    if (mode == CONTEXT_METALFX && normalized->metalfx_error)
    {
        result = normalized->metalfx_error;
    }
    else if (mode != CONTEXT_METALFX)
    {
        result = native.dispatch(&context->original, desc);
    }
    else
    {
        switch (desc->type)
        {
        case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE:
        case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2:
            if (prepare_has_native_only_flags(normalized->packet.prepare.flags))
                result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
            else
                result = translated_prepare(context, &normalized->packet.prepare);
            break;
        case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION:
            result = translated_dispatch(context, &normalized->packet.generation, &submitted);
            /* A failed submitted frame would otherwise pin its snapshot and the
             * PE pruning floor until OFF; the swapchain callback also retires
             * failed frames. */
            if (submitted && context->native_config_valid &&
                (context->native_config.flags &
                 FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY))
            {
                direct_generation = TRUE;
                direct_frame = normalized->packet.generation.frame_id;
            }
            break;
        default:
            result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
            break;
        }
    }
    LeaveCriticalSection(&context->dispatch_lock);
    /* Direct dispatch has no presenter callback to retire its frame metadata. */
    if (direct_generation)
        retire_frame_configs(context, direct_frame);
    return result;
}

static ffxReturnCode_t dispatch_validated(struct fg_context *context,
                                         const ffxDispatchDescHeader *desc)
{
    struct normalized_dispatch normalized;
    ffxReturnCode_t result = validate_public_dispatch(context, desc, &normalized);

    if (result != FFX_API_RETURN_OK) return result;
    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12 &&
        in_callback())
        return FFX_API_RETURN_ERROR_PARAMETER;
    return dispatch_context(context, desc, &normalized);
}

static ffxReturnCode_t present_callback(ffxCallbackDescFrameGenerationPresent *desc,
                                       void *user)
{
    static LONG trace_count;
    struct callback_binding *binding = user;
    struct callback_scope scope;
    ffxReturnCode_t result;

    if (!binding || !desc || (!binding->present && !native.default_present))
        return FFX_API_RETURN_ERROR_PARAMETER;

    enter_callback(&scope, binding->context);
    result = compose_present(binding, desc);
    if (TRACE_ON(yaagl_fsr_fg) && desc->isGeneratedFrame &&
        InterlockedIncrement(&trace_count) <= 120)
        TRACE("MetalFX generated present frame=%llu result=%u\n",
              (unsigned long long)desc->frameID, result);
    leave_callback(&scope);
    return result;
}

static ffxReturnCode_t generation_callback(ffxDispatchDescFrameGeneration *desc,
                                          void *user)
{
    static LONG trace_count;
    struct callback_binding *binding = user;
    struct callback_scope scope;
    ffxReturnCode_t result;
    uint64_t frame_id;

    if (!binding || !desc) return FFX_API_RETURN_ERROR_PARAMETER;
    frame_id = desc->frameID;

    enter_callback(&scope, binding->context);

    /*
     * Preserve application callbacks, including their edits to the dispatch
     * descriptor.  Their ffxDispatch calls resolve through the context wrapper.
     * With no application callback, dispatch the selected provider directly.
     */
    if (binding->generate)
        result = binding->generate(desc, binding->generate_user);
    else if (!valid_chain(&desc->header))
        result = FFX_API_RETURN_ERROR_PARAMETER;
    else
        result = dispatch_validated(binding->context, &desc->header);

    /*
     * The native swapchain tests numGeneratedFrames even after a failing
     * callback.  Suppress presentation of an unwritten interpolation target.
     */
    if (result != FFX_API_RETURN_OK) desc->numGeneratedFrames = 0;
    if (TRACE_ON(yaagl_fsr_fg) && InterlockedIncrement(&trace_count) <= 120)
        TRACE("MetalFX generation frame=%llu result=%u generated=%u\n",
              (unsigned long long)desc->frameID, result, desc->numGeneratedFrames);

    /* The callback has finished with its config. Encoded work owns its own
     * snapshot; retire the original frame ID even if the app edited the
     * descriptor, including on failure or a skip,
     * preserving other callbacks that may finish out of order.
     */
    retire_frame_configs(binding->context, frame_id);
    leave_callback(&scope);
    return result;
}

static void build_swapchain_config(FfxFrameGenerationConfig *output,
                                  const struct ffxConfigureDescFrameGeneration *input,
                                  struct callback_binding *binding)
{
    memset(output, 0, sizeof(*output));
    output->header.type = FFX_API_FRAME_GENERATION_CONFIG;
    output->swapChain = input->swapChain;
    output->presentCallback = input->presentCallback;
    output->presentCallbackContext = input->presentCallbackUserContext;
    output->frameGenerationCallback = input->frameGenerationCallback;
    output->frameGenerationCallbackContext = input->frameGenerationCallbackUserContext;
    output->frameGenerationEnabled = input->frameGenerationEnabled;
    output->allowAsyncWorkloads = input->allowAsyncWorkloads;
    output->HUDLessColor = input->HUDLessColor;
    output->flags = input->flags;
    output->onlyPresentInterpolated = input->onlyPresentGenerated;
    output->interpolationRect = input->generationRect;
    output->frameID = input->frameID;
    output->drawDebugPacingLines =
        !!(input->flags & FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES);

    if (binding)
    {
        /*
         * On the pinned native build, the wrapper calls the same default UI
         * composition function with NULL context and the original pNext chain.
         * Other builds keep native NULL substitution.
         */
        output->presentCallback = binding->present || native.default_present ? present_callback : NULL;
        output->presentCallbackContext = output->presentCallback ? binding : NULL;
        output->frameGenerationCallback = generation_callback;
        output->frameGenerationCallbackContext = binding;
    }
}

/*
 * Called with configure_lock held, but never with dispatch_lock or
 * contexts_lock held.  Native set_config can wait for application callbacks.
 */
static ffxReturnCode_t detach_swapchain(struct fg_context *context)
{
    struct stable_swapchain *swapchain = context->swapchain;
    FfxFrameGenerationConfig disabled;
    ffxReturnCode_t result = FFX_API_RETURN_OK, native_result;
    BOOL waited;

    if (!swapchain) return FFX_API_RETURN_OK;

    if (context_mode(context) == CONTEXT_NATIVE && context->native_config_valid)
    {
        struct ffxConfigureDescFrameGeneration config = context->native_config;
        config.header.pNext = NULL;
        config.frameGenerationEnabled = false;
        config.frameGenerationCallback = NULL;
        config.frameGenerationCallbackUserContext = NULL;
        config.presentCallback = NULL;
        config.presentCallbackUserContext = NULL;
        config.HUDLessColor.resource = NULL;
        config.flags &= ~FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        native_result = native.configure(&context->original, &config.header);
        if (native_result != FFX_API_RETURN_OK) result = native_result;
    }

    memset(&disabled, 0, sizeof(disabled));
    disabled.header.type = FFX_API_FRAME_GENERATION_CONFIG;
    disabled.swapChain = swapchain;
    swapchain->lpVtbl->set_config(swapchain, &disabled);
    waited = swapchain->lpVtbl->wait_for_presents(swapchain);

    if (!waited)
        return FFX_API_RETURN_ERROR_RUNTIME_ERROR;

    clear_swapchain_claim(context);
    release_swapchain(swapchain);
    /* Native configure may have failed; retain its callback user data until
     * the original context itself has been destroyed. */
    free_memory(context_allocator(context), context->binding);
    context->binding = NULL;
    context->native_config_valid = FALSE;
    release_resource(&context->hudless);
    clear_frame_configs(context);
    if (context_mode(context) == CONTEXT_METALFX)
    {
        native_result = configure_translation(context->translated, FALSE);
        if (native_result != FFX_API_RETURN_OK) result = native_result;
    }
    context->enabled = FALSE;
    memset(&context->native_config, 0, sizeof(context->native_config));

    return result;
}

static ffxReturnCode_t configure_frame_generation(
    struct fg_context *context, const struct ffxConfigureDescFrameGeneration *desc)
{
    struct stable_swapchain *swapchain = NULL;
    struct callback_binding *binding = NULL, *old_binding;
    FfxFrameGenerationConfig config;
    ffxReturnCode_t result;
    enum context_mode mode;
    BOOL newly_claimed = FALSE, binding_changed = FALSE;
    const uint32_t known_flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES |
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS |
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW |
        FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY |
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES |
        FFX_FRAMEGENERATION_FLAG_RESERVED_1 | FFX_FRAMEGENERATION_FLAG_RESERVED_2;
    const uint32_t unsupported_generation_flags =
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES |
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS |
        FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW |
        FFX_FRAMEGENERATION_FLAG_RESERVED_1 | FFX_FRAMEGENERATION_FLAG_RESERVED_2;
    BOOL notify = !(desc->flags & FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY);
    int64_t rect_right, rect_bottom;

    if (desc->flags & ~known_flags) return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->HUDLessColor.resource &&
        desc->HUDLessColor.description.format != context->hudless_format)
        return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->generationRect.width || desc->generationRect.height)
    {
        rect_right = (int64_t)desc->generationRect.left + desc->generationRect.width;
        rect_bottom = (int64_t)desc->generationRect.top + desc->generationRect.height;
        if (desc->generationRect.left < 0 || desc->generationRect.top < 0 ||
            desc->generationRect.width <= 0 || desc->generationRect.height <= 0 ||
            rect_right > context->display_width || rect_bottom > context->display_height)
            return FFX_API_RETURN_ERROR_PARAMETER;
    }

    mode = context_mode(context);
    if (mode == MODE_PENDING)
    {
        if (desc->header.pNext || (desc->flags & unsupported_generation_flags))
        {
            result = select_native(context);
            if (result != FFX_API_RETURN_OK) return result;
            mode = context_mode(context);
        }
        else
        {
            if (notify && !desc->swapChain)
                return FFX_API_RETURN_ERROR_PARAMETER;
            /* Pending selection still observes OFF before its first Prepare. */
            result = configure_translation(context->translated, desc->frameGenerationEnabled);
            if (result != FFX_API_RETURN_OK) return result;
            store_native_config(context, desc);
            return FFX_API_RETURN_OK;
        }
    }

    if (mode == CONTEXT_METALFX && desc->header.pNext)
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;

    if (mode == CONTEXT_METALFX &&
        (desc->flags & unsupported_generation_flags))
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;

    if (!notify)
    {
        if (mode == CONTEXT_NATIVE)
        {
            result = configure_native_callbacks(context, desc);
            if (result == FFX_API_RETURN_OK) store_native_config(context, desc);
            return result;
        }
        if (desc->frameGenerationEnabled && !context->enabled)
        {
            result = configure_translation(context->translated, TRUE);
            if (result != FFX_API_RETURN_OK) return result;
        }
        result = snapshot_frame_config(context, desc);
        if (result != FFX_API_RETURN_OK)
        {
            if (desc->frameGenerationEnabled && !context->enabled)
                configure_translation(context->translated, context->enabled);
            return result;
        }
        if (!desc->frameGenerationEnabled)
        {
            result = configure_translation(context->translated, FALSE);
            if (result != FFX_API_RETURN_OK) return result;
            clear_frame_configs(context);
        }
        store_native_config(context, desc);
        context->enabled = desc->frameGenerationEnabled;
        return FFX_API_RETURN_OK;
    }

    if (!desc->swapChain) return FFX_API_RETURN_ERROR_PARAMETER;
    swapchain = get_stable_swapchain(desc->swapChain);
    if (!swapchain) return FFX_API_RETURN_ERROR_PARAMETER;

    /*
     * A context must be explicitly disabled before moving to another
     * swapchain.  This avoids leaving callbacks registered on an old object.
     */
    if (context->swapchain && context->swapchain != swapchain)
    {
        if (context->enabled)
        {
            release_swapchain(swapchain);
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        result = detach_swapchain(context);
        if (result != FFX_API_RETURN_OK)
        {
            release_swapchain(swapchain);
            return result;
        }
    }

    if (mode == CONTEXT_METALFX)
    {
        binding_changed = !binding_matches(context->binding, desc);
        if (binding_changed)
        {
            binding = allocate_memory(context_allocator(context), sizeof(*binding));
            if (!binding)
            {
                release_swapchain(swapchain);
                return FFX_API_RETURN_ERROR_MEMORY;
            }

            memset(binding, 0, sizeof(*binding));
            binding->context = context;
            binding->present = desc->presentCallback;
            binding->present_user = desc->presentCallbackUserContext;
            binding->generate = desc->frameGenerationCallback;
            binding->generate_user = desc->frameGenerationCallbackUserContext;
            binding->only_generated = desc->onlyPresentGenerated;
        }
        else
        {
            binding = context->binding;
        }
    }

    if (!context->swapchain)
    {
        if (!claim_swapchain(context, swapchain))
        {
            if (binding_changed)
                free_memory(context_allocator(context), binding);
            release_swapchain(swapchain);
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        newly_claimed = TRUE;
    }
    else
    {
        release_swapchain(swapchain);
        swapchain = context->swapchain;
    }

    if (mode == CONTEXT_NATIVE)
    {
        result = configure_native_callbacks(context, desc);
        if (result == FFX_API_RETURN_OK)
        {
            store_native_config(context, desc);
            context->enabled = desc->frameGenerationEnabled;
        }
        return result;
    }

    if (desc->frameGenerationEnabled && !context->enabled)
    {
        result = configure_translation(context->translated, TRUE);
        if (result != FFX_API_RETURN_OK)
        {
            if (binding_changed) free_memory(context_allocator(context), binding);
            if (newly_claimed)
            {
                clear_swapchain_claim(context);
                release_swapchain(swapchain);
            }
            return result;
        }
    }

    /* Publish before set_config, which may invoke a callback reentrantly. */
    result = snapshot_frame_config(context, desc);
    if (result != FFX_API_RETURN_OK)
    {
        if (desc->frameGenerationEnabled && !context->enabled)
            configure_translation(context->translated, context->enabled);
        if (binding_changed)
            free_memory(context_allocator(context), binding);
        if (newly_claimed)
        {
            clear_swapchain_claim(context);
            release_swapchain(swapchain);
        }
        return result;
    }

    build_swapchain_config(&config, desc, binding);
    old_binding = context->binding;

    /*
     * The official native implementation drains only when a callback binding
     * actually changes.  Reusing the immutable binding lets ordinary per-frame
     * configuration remain deferred until Present instead of draining it here.
     */
    swapchain->lpVtbl->set_config(swapchain, &config);
    context->binding = binding;
    context->enabled = desc->frameGenerationEnabled;
    store_native_config(context, desc);

    if (binding_changed)
        free_memory(context_allocator(context), old_binding);

    if (!desc->frameGenerationEnabled)
    {
        if (!swapchain->lpVtbl->wait_for_presents(swapchain))
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        clear_frame_configs(context);
        result = configure_translation(context->translated, FALSE);
        if (result != FFX_API_RETURN_OK) return result;
    }

    return FFX_API_RETURN_OK;
}

static void free_context_storage(struct fg_context *context)
{
    ffxAllocationCallbacks allocation = context->allocation;
    BOOL custom = context->custom_allocation;

    clear_frame_configs(context);
    clear_native_bindings(context);
    release_resource(&context->hudless);
    if (context->device) IUnknown_Release(context->device);
    DeleteCriticalSection(&context->dispatch_lock);
    free_memory(custom ? &allocation : NULL, context);
}

static ffxReturnCode_t select_translation(
    struct fg_context *context,
    const struct ffxCreateContextDescFrameGeneration *desc,
    const struct backend_dx12_desc *backend)
{
    struct yaagl_fsr_fg_create_packet create;
    IUnknown *base;
    ffxReturnCode_t result;

    memset(&create, 0, sizeof(create));
    initialize_packet(&create.header, sizeof(create), YAAGL_FSR_FG_CREATE, 0);
    base = fsr_streamline_base_device(backend->device);
    create.device = (uint64_t)(uintptr_t)(base ? base : backend->device);
    create.display_width = desc->displaySize.width;
    create.display_height = desc->displaySize.height;
    create.max_render_width = desc->maxRenderSize.width;
    create.max_render_height = desc->maxRenderSize.height;
    create.backbuffer_format = desc->backBufferFormat;
    create.flags = (desc->flags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED
                    ? YAAGL_FSR_FG_DEPTH_INVERTED : 0) |
                   (desc->flags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE
                    ? YAAGL_FSR_FG_DEPTH_INFINITE : 0) |
                   (desc->flags & FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS
                    ? YAAGL_FSR_FG_DISPLAY_RESOLUTION_MOTION_VECTORS : 0) |
                   (desc->flags & FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION
                    ? YAAGL_FSR_FG_MOTION_VECTORS_JITTERED : 0);

    result = bridge_call(&create);
    if (base) IUnknown_Release(base);
    if (result != FFX_API_RETURN_OK)
    {
        if (create.header.context)
        {
            ffxReturnCode_t cleanup = destroy_translation(create.header.context);
            if (cleanup != FFX_API_RETURN_OK) return cleanup;
        }
        return result;
    }
    if (!create.header.context) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;

    context->translated = create.header.context;
    InterlockedExchange(&context->mode, MODE_PENDING);
    return FFX_API_RETURN_OK;
}

/*
 * Preserve the caller's actual descriptor order and all native extensions.
 * The create API accepts a mutable chain; restore the one spliced link before
 * returning, including on failure.  No native provider override is removed.
 */
static ffxReturnCode_t create_original(struct fg_context *context,
                                      ffxCreateContextDescHeader *desc,
                                      const struct ffxOverrideVersion *override,
                                      const ffxAllocationCallbacks *callbacks)
{
    ffxApiHeader *entry, *previous = NULL;
    ffxReturnCode_t result;

    if (!have_native()) return FFX_API_RETURN_NO_PROVIDER;
    if (!override || (override->versionId != AUTOMATIC_PROVIDER_ID &&
                      override->versionId != METALFX_PROVIDER_ID))
        return native.create(&context->original, desc, callbacks);

    for (entry = desc; entry && entry != &override->header;
         entry = (ffxApiHeader *)entry->pNext)
        previous = entry;

    if (previous) previous->pNext = override->header.pNext;
    else desc = (ffxCreateContextDescHeader *)override->header.pNext;
    result = native.create(&context->original, desc, callbacks);
    if (previous) previous->pNext = &override->header;
    return result;
}

ffxReturnCode_t ffxCreateContext(ffxContext *output,
                                      ffxCreateContextDescHeader *desc,
                                      const ffxAllocationCallbacks *callbacks)
{
    const ffxApiHeader *entry;
    const struct ffxCreateContextDescFrameGeneration *fg = NULL;
    const struct backend_dx12_desc *backend = NULL;
    const struct ffxCreateContextDescFrameGenerationVersion *version = NULL;
    const struct ffxCreateContextDescFrameGenerationHudless *hudless = NULL;
    const struct ffxOverrideVersion *override = NULL;
    struct fg_context *context;
    BOOL is_swapchain = FALSE, native_only = FALSE;
    ffxReturnCode_t result;

    if (!output) return FFX_API_RETURN_ERROR_PARAMETER;
    *output = NULL;
    if (!desc || !valid_chain(desc) ||
        (callbacks && (!!callbacks->alloc != !!callbacks->dealloc)))
        return FFX_API_RETURN_ERROR_PARAMETER;

    for (entry = desc; entry; entry = entry->pNext)
    {
        switch (entry->type)
        {
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION:
            if (fg) return FFX_API_RETURN_ERROR_PARAMETER;
            fg = (const void *)entry;
            break;
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12:
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12:
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12:
            if (is_swapchain) return FFX_API_RETURN_ERROR_PARAMETER;
            is_swapchain = TRUE;
            break;
        default:
            break;
        }
    }

    if (fg && is_swapchain) return FFX_API_RETURN_ERROR_PARAMETER;
    if (!fg && !is_swapchain) return FFX_API_RETURN_NO_PROVIDER;

    if (fg)
    {
        for (entry = desc; entry; entry = entry->pNext)
        {
            switch (entry->type)
            {
            case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION:
                break;
            case BACKEND_DX12_DESC_TYPE:
                if (backend) return FFX_API_RETURN_ERROR_PARAMETER;
                backend = (const void *)entry;
                break;
            case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION:
                if (version) return FFX_API_RETURN_ERROR_PARAMETER;
                version = (const void *)entry;
                if (version->version != FFX_FRAMEGENERATION_VERSION)
                    native_only = TRUE;
                break;
            case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS:
                if (hudless) return FFX_API_RETURN_ERROR_PARAMETER;
                hudless = (const void *)entry;
                break;
            case FFX_API_DESC_TYPE_OVERRIDE_VERSION:
                if (override) return FFX_API_RETURN_ERROR_PARAMETER;
                override = (const void *)entry;
                if (override->versionId != AUTOMATIC_PROVIDER_ID &&
                    override->versionId != METALFX_PROVIDER_ID)
                    native_only = TRUE;
                break;
            default:
                native_only = TRUE;
                break;
            }
        }

        if (!backend || !backend->device ||
            !fg->displaySize.width || !fg->displaySize.height ||
            !fg->maxRenderSize.width || !fg->maxRenderSize.height ||
            fg->maxRenderSize.width > fg->displaySize.width ||
            fg->maxRenderSize.height > fg->displaySize.height ||
            (fg->flags & ~(FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT |
                           FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS |
                           FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
                           FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED |
                           FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE |
                           FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE |
                           FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING)))
            return FFX_API_RETURN_ERROR_PARAMETER;
    }

    context = allocate_memory(callbacks, sizeof(*context));
    if (!context) return FFX_API_RETURN_ERROR_MEMORY;
    memset(context, 0, sizeof(*context));
    if (callbacks)
    {
        context->allocation = *callbacks;
        context->custom_allocation = TRUE;
    }
    InitializeSRWLock(&context->configure_lock);
    InitializeSRWLock(&context->original_lock);
    InitializeCriticalSection(&context->dispatch_lock);
    context->references = 1;
    context->present_source = InterlockedIncrement64(&next_present_source);

    if (is_swapchain)
    {
        context->mode = CONTEXT_SWAPCHAIN;
        if (!have_native())
        {
            free_context_storage(context);
            return FFX_API_RETURN_NO_PROVIDER;
        }
        result = native.create(&context->original, desc, callbacks);
    }
    else
    {
        context->device = backend->device;
        context->display_width = fg->displaySize.width;
        context->display_height = fg->displaySize.height;
        context->max_render_width = fg->maxRenderSize.width;
        context->max_render_height = fg->maxRenderSize.height;
        /* The native bridge validates actual HUD-less texture metadata. */
        context->hudless_format = hudless && hudless->hudlessBackBufferFormat ?
            hudless->hudlessBackBufferFormat : fg->backBufferFormat;
        context->debug_checking = !!(fg->flags & FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING);
        context->depth_infinite = !!(fg->flags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE);
        IUnknown_AddRef(context->device);

        context->mode = CONTEXT_NATIVE;
        result = create_original(context, desc, override, callbacks);
        if (result == FFX_API_RETURN_OK && !context->original)
            result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        if (result == FFX_API_RETURN_OK && !native_only && native.source_lifetime)
        {
            struct ffxQueryGetProviderVersion selected = {0};
            selected.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            context->original_source =
                native.query(&context->original, &selected.header) == FFX_API_RETURN_OK &&
                selected.versionId == YAAGL_FSR3_PROVIDER_ID;
        }
        if (result == FFX_API_RETURN_OK && !native_only)
        {
            result = select_translation(context, fg, backend);
            if (result == BRIDGE_INELIGIBLE)
                result = FFX_API_RETURN_OK;
        }
    }

    if (result == FFX_API_RETURN_OK &&
        context_mode(context) != CONTEXT_METALFX && !context->original)
        result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;

    if (result != FFX_API_RETURN_OK)
    {
        if (context->translated) destroy_translation(context->translated);
        if (context->original && native.destroy)
            native.destroy(&context->original, callbacks);
        free_context_storage(context);
        return result;
    }

    AcquireSRWLockExclusive(&contexts_lock);
    context->next = contexts;
    contexts = context;
    ReleaseSRWLockExclusive(&contexts_lock);

    *output = context;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxDestroyContext(ffxContext *handle,
                                       const ffxAllocationCallbacks *callbacks)
{
    struct fg_context *context, **link;
    ffxReturnCode_t result, detach_result;

    /*
     * Destruction/reconfiguration from a native presenter callback would
     * wait for that same callback.  Reject it instead of deadlocking.
     */
    if (!handle || !*handle || in_callback())
        return FFX_API_RETURN_ERROR_PARAMETER;

    AcquireSRWLockExclusive(&contexts_lock);
    for (context = contexts; context; context = context->next)
        if (context == *handle) break;

    if (!context || context->closing || !matching_allocator(context, callbacks))
    {
        ReleaseSRWLockExclusive(&contexts_lock);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    context->closing = TRUE;
    ReleaseSRWLockExclusive(&contexts_lock);

    AcquireSRWLockExclusive(&context->configure_lock);
    detach_result = detach_swapchain(context);
    ReleaseSRWLockExclusive(&context->configure_lock);

    /*
     * A failed wait cannot prove that callback user data is no longer live.
     * Leave the context owned by the caller so destruction can be retried.
     */
    if (context->swapchain)
    {
        AcquireSRWLockExclusive(&contexts_lock);
        context->closing = FALSE;
        ReleaseSRWLockExclusive(&contexts_lock);
        return detach_result;
    }

    AcquireSRWLockExclusive(&contexts_lock);
    while (context->references != 1)
        SleepConditionVariableSRW(&contexts_changed, &contexts_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&contexts_lock);

    result = FFX_API_RETURN_OK;
    if (context->translated)
    {
        result = destroy_translation(context->translated);
        if (result == FFX_API_RETURN_OK) context->translated = 0;
    }
    if (result == FFX_API_RETURN_OK && context->original)
        result = native.destroy(&context->original, context_allocator(context));

    if (result != FFX_API_RETURN_OK)
    {
        AcquireSRWLockExclusive(&contexts_lock);
        context->closing = FALSE;
        ReleaseSRWLockExclusive(&contexts_lock);
        return result;
    }

    AcquireSRWLockExclusive(&contexts_lock);
    for (link = &contexts; *link; link = &(*link)->next)
    {
        if (*link == context)
        {
            *link = context->next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&contexts_lock);

    *handle = NULL;
    free_context_storage(context);
    return detach_result;
}

static ffxReturnCode_t configure_debug(ffxContext *handle,
                                        const struct ffxConfigureDescGlobalDebug1 *debug)
{
    struct fg_context *context = NULL;
    ffxReturnCode_t result = FFX_API_RETURN_OK;

    if (debug->header.pNext ||
        (debug->debugLevel != FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_SILENCE &&
         debug->debugLevel != FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_ERRORS &&
         debug->debugLevel != FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS &&
         debug->debugLevel != FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE))
        return FFX_API_RETURN_ERROR_PARAMETER;

    if (handle && !(context = acquire_context(handle)))
        return FFX_API_RETURN_ERROR_PARAMETER;

    if (context) AcquireSRWLockExclusive(&context->configure_lock);
    if (have_native())
        result = native.configure(context ? &context->original : NULL, &debug->header);
    if (result == FFX_API_RETURN_OK)
    {
        AcquireSRWLockExclusive(&debug_lock);
        if (context)
        {
            context->message = debug->fpMessage;
            context->debug_level = debug->debugLevel;
        }
        else
        {
            global_message = debug->fpMessage;
            global_debug_level = debug->debugLevel;
        }
        ReleaseSRWLockExclusive(&debug_lock);
    }
    if (context) ReleaseSRWLockExclusive(&context->configure_lock);

    if (context) release_context(context);
    return result;
}

ffxReturnCode_t ffxConfigure(ffxContext *handle,
                                   const ffxConfigureDescHeader *desc)
{
    struct fg_context *context;
    ffxReturnCode_t result;

    if (!desc || !valid_chain(desc)) return FFX_API_RETURN_ERROR_PARAMETER;
    if (in_callback()) return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1)
        return configure_debug(handle, (const void *)desc);

    if (!handle)
    {
        if (!have_native()) return FFX_API_RETURN_NO_PROVIDER;
        return native.configure(NULL, desc);
    }

    context = acquire_context(handle);
    if (!context) return FFX_API_RETURN_ERROR_PARAMETER;

    AcquireSRWLockExclusive(&context->configure_lock);
    if (InterlockedCompareExchange(&context->closing, 0, 0))
    {
        result = FFX_API_RETURN_ERROR_PARAMETER;
    }
    else if (context_mode(context) == CONTEXT_SWAPCHAIN)
    {
        /*
         * This includes UI resources, premultiplied alpha, double buffering,
         * wait callbacks and pacing tuning.  Preserve all official Ffx types
         * and extension chains unchanged.
         */
        result = native.configure(&context->original, desc);
    }
    else if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION)
    {
        result = configure_frame_generation(context, (const void *)desc);
    }
    else if (context_mode(context) == CONTEXT_NATIVE || context_mode(context) == MODE_PENDING)
    {
        result = native.configure(&context->original, desc);
        if (result == FFX_API_RETURN_OK && context_mode(context) == MODE_PENDING)
            result = select_native(context);
    }
    else
    {
        /*
         * These configure descriptor types have no translated mapping.
         * Do not claim native debug-view or distortion configuration support.
         */
        result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    ReleaseSRWLockExclusive(&context->configure_lock);

    if (result != FFX_API_RETURN_OK)
        report_validation(context, L"Invalid or unsupported frame-generation configuration.");
    release_context(context);
    return result;
}

static ffxReturnCode_t query_versions(ffxQueryDescHeader *desc)
{
    struct ffxQueryDescGetVersions *query = (void *)desc;
    struct ffxQueryDescGetVersions original;
    ffxReturnCode_t result;
    uint64_t native_count;
    uint64_t capacity;

    if (query->createDescType != FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)
    {
        if (!have_native()) return FFX_API_RETURN_NO_PROVIDER;
        return native.query(NULL, desc);
    }

    if (desc->pNext) return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    if (!query->outputCount) return FFX_API_RETURN_OK;

    capacity = *query->outputCount;
    if (!have_native()) return FFX_API_RETURN_NO_PROVIDER;
    original = *query;
    native_count = capacity > 1 ? capacity - 1 : 0;
    original.outputCount = &native_count;
    original.versionIds = capacity > 1 && query->versionIds ? query->versionIds + 1 : NULL;
    original.versionNames = capacity > 1 && query->versionNames ? query->versionNames + 1 : NULL;
    result = native.query(NULL, &original.header);
    if (result != FFX_API_RETURN_OK) return result;
    *query->outputCount = native_count + 1;
    if (capacity)
    {
        if (query->versionIds) query->versionIds[0] = AUTOMATIC_PROVIDER_ID;
        if (query->versionNames) query->versionNames[0] = automatic_provider_name;
    }
    return FFX_API_RETURN_OK;
}

static struct FfxApiEffectMemoryUsage *memory_query_output(ffxQueryDescHeader *desc)
{
    if (desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE)
        return ((struct ffxQueryDescFrameGenerationGetGPUMemoryUsage *)desc)->gpuMemoryUsageFrameGeneration;
    return ((struct ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 *)desc)->gpuMemoryUsageFrameGeneration;
}

/*
 * D3DMetal DLSS-compatible unreported usage for the automatic/MetalFX
 * provider: zero is not a measured footprint.  V2 only checks the basic
 * create contract.
 */
static ffxReturnCode_t query_unreported_memory(const ffxQueryDescHeader *desc)
{
    const struct ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 *query = (const void *)desc;

    if (desc->pNext) return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    if (desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2 &&
        (!query->device || !query->maxRenderSize.width || !query->maxRenderSize.height ||
         !query->displaySize.width || !query->displaySize.height ||
         query->maxRenderSize.width > query->displaySize.width ||
         query->maxRenderSize.height > query->displaySize.height))
        return FFX_API_RETURN_ERROR_PARAMETER;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxQuery(ffxContext *handle, ffxQueryDescHeader *desc)
{
    struct FfxApiEffectMemoryUsage *memory_output = NULL;
    struct fg_context *context;
    enum context_mode mode;
    ffxReturnCode_t result;

    if (!desc) return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE ||
        desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2)
    {
        /* Clear before any validation so no error path leaves stale totals. */
        memory_output = memory_query_output(desc);
        if (!memory_output) return FFX_API_RETURN_ERROR_PARAMETER;
        memset(memory_output, 0, sizeof(*memory_output));
    }
    if (!valid_chain(desc)) return FFX_API_RETURN_ERROR_PARAMETER;

    if (!handle)
    {
        if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS)
            return query_versions(desc);

        if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION)
            return FFX_API_RETURN_ERROR_PARAMETER;

        /* V1 describes a live context; V2 answers for the automatic provider. */
        if (desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE)
            return FFX_API_RETURN_ERROR_PARAMETER;
        if (desc->type == FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2)
            return query_unreported_memory(desc);

        if (!have_native()) return FFX_API_RETURN_NO_PROVIDER;
        return native.query(NULL, desc);
    }

    context = acquire_context(handle);
    if (!context) return FFX_API_RETURN_ERROR_PARAMETER;

    /* Configuration can wait on callbacks which query either this context or
     * another one. Only synchronize original-effect access, never that wait. */
    AcquireSRWLockShared(&context->original_lock);
    mode = context_mode(context);
    if (mode != CONTEXT_METALFX && mode != MODE_PENDING)
    {
        /*
         * Always unwrap context queries, including provider-version queries.
         * A fallback context reports the actual native provider's identity.
         */
        result = native.query(&context->original, desc);
    }
    else if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION)
    {
        struct ffxQueryGetProviderVersion *query = (void *)desc;
        if (desc->pNext)
            result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
        else
        {
            query->versionId = mode == MODE_PENDING ?
                AUTOMATIC_PROVIDER_ID : METALFX_PROVIDER_ID;
            query->versionName = mode == MODE_PENDING ?
                automatic_provider_name : metalfx_provider_name;
            result = FFX_API_RETURN_OK;
        }
    }
    else if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS)
    {
        result = query_versions(desc);
    }
    else if (memory_output)
    {
        result = query_unreported_memory(desc);
    }
    else
    {
        result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    if (memory_output && result != FFX_API_RETURN_OK)
        memset(memory_output, 0, sizeof(*memory_output));

    ReleaseSRWLockShared(&context->original_lock);
    release_context(context);
    return result;
}

ffxReturnCode_t ffxDispatch(ffxContext *handle,
                                  const ffxDispatchDescHeader *desc)
{
    struct fg_context *context;
    ffxReturnCode_t result;

    if (!desc || !valid_chain(desc)) return FFX_API_RETURN_ERROR_PARAMETER;
    context = acquire_context(handle);
    if (!context) return FFX_API_RETURN_ERROR_PARAMETER;

    result = dispatch_validated(context, desc);

    if (result != FFX_API_RETURN_OK)
        report_validation(context, L"Invalid or unsupported frame-generation dispatch.");
    release_context(context);
    return result;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        builtin_instance = instance;
        DisableThreadLibraryCalls(instance);
        callback_tls = TlsAlloc();
        if (callback_tls == TLS_OUT_OF_INDEXES) return FALSE;
        if (__wine_init_unix_call())
        {
            TlsFree(callback_tls);
            callback_tls = TLS_OUT_OF_INDEXES;
            return FALSE;
        }
        break;

    case DLL_PROCESS_DETACH:
        /*
         * Never wait for presenter threads or unload the original module
         * under the loader lock.  At process termination the OS reclaims TLS.
         */
        if (!reserved && callback_tls != TLS_OUT_OF_INDEXES)
        {
            TlsFree(callback_tls);
            callback_tls = TLS_OUT_OF_INDEXES;
        }
        break;
    }
    return TRUE;
}