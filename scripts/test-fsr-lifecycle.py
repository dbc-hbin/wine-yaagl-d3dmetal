#!/usr/bin/env python3
"""Exercise production FSR loader, COM ownership and FG configuration lifetimes.
FG retirement covers exact sparse pending IDs and bounded config ownership when
an orphan Prepare survives thousands of completed frames.
"""

import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def section(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


COMMON = r'''
#include <assert.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "yaagl_fsr_bridge.h"
#include "yaagl_fsr_fg_bridge.h"
static void wait_for(pthread_cond_t *condition, pthread_mutex_t *mutex)
{
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += 10;
    assert(!pthread_cond_timedwait(condition, mutex, &deadline));
}
'''

LOADER = COMMON + r'''
typedef int32_t NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_DLL_NOT_FOUND ((NTSTATUS)0xc0000135)
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int module_available, symbol_available, hold_resolution;
static int resolving, allow_resolution, start_workers;
static unsigned workers_ready;
static unsigned opens, symbols, closes, locks, calls;
static int provider_state;
static uint32_t provider(uint32_t operation, void *packet)
{
    (void)packet;
    assert(provider_state == 73);
    assert(operation == 0);
    __atomic_fetch_add(&calls, 1, __ATOMIC_RELAXED);
    return 42;
}
static int fixture_dladdr(const void *address, Dl_info *info)
{
    (void)address;
#ifdef __aarch64__
    info->dli_fname = "/fixture/lib/wine/aarch64-unix/fsr.so";
#else
    info->dli_fname = "/fixture/lib/wine/x86_64-unix/fsr.so";
#endif
    return 1;
}
static void *fixture_dlopen(const char *path, int flags)
{
#ifdef __aarch64__
    assert(!strcmp(path, "/fixture/lib/wine/aarch64-unix/../../external/libD3DMetalSidecar.dylib"));
    assert(flags == (RTLD_NOW | RTLD_LOCAL));
#else
    assert(strstr(path, "/../../external/D3DMetal.framework/Versions/A/Resources/libD3DMetalSidecar.dylib"));
    assert(flags == (RTLD_NOW | RTLD_NOLOAD));
#endif
    ++opens;
    return module_available ? &provider_state : NULL;
}
static void *fixture_dlsym(void *handle, const char *name)
{
    assert(handle == &provider_state);
    assert(!strcmp(name, API_SYMBOL));
    ++symbols;
    if (!symbol_available) return NULL;
    assert(!pthread_mutex_lock(&gate));
    if (hold_resolution)
    {
        resolving = 1;
        assert(!pthread_cond_broadcast(&changed));
        while (!allow_resolution) wait_for(&changed, &gate);
    }
    provider_state = 73;
    assert(!pthread_mutex_unlock(&gate));
    return (void *)provider;
}
static int fixture_dlclose(void *handle)
{
    assert(handle == &provider_state);
    ++closes;
    return 0;
}
static int loader_lock(pthread_mutex_t *mutex)
{
    __atomic_fetch_add(&locks, 1, __ATOMIC_RELAXED);
    return pthread_mutex_lock(mutex);
}
#define dladdr fixture_dladdr
#define dlopen fixture_dlopen
#define dlsym fixture_dlsym
#define dlclose fixture_dlclose
#define pthread_mutex_lock loader_lock
'''

LOADER_MAIN = r'''
#undef pthread_mutex_lock
static Packet packet(void)
{
    Packet p = {0};
    p.size = sizeof(p);
#ifdef FG
    p.version = YAAGL_FSR_FG_BRIDGE_VERSION;
#endif
    return p;
}
static void *worker(void *unused)
{
    Packet p = packet();
    (void)unused;
    assert(!pthread_mutex_lock(&gate));
    ++workers_ready;
    assert(!pthread_cond_broadcast(&changed));
    while (!start_workers) wait_for(&changed, &gate);
    assert(!pthread_mutex_unlock(&gate));
    assert(API_CALL(&p) == STATUS_SUCCESS && p.result == 42);
    return NULL;
}
static void wave(int cold)
{
    pthread_t threads[8];
    workers_ready = start_workers = 0;
    for (unsigned i = 0; i < sizeof(threads) / sizeof(*threads); ++i)
        assert(!pthread_create(&threads[i], NULL, worker, NULL));
    assert(!pthread_mutex_lock(&gate));
    while (workers_ready != sizeof(threads) / sizeof(*threads)) wait_for(&changed, &gate);
    start_workers = 1;
    assert(!pthread_cond_broadcast(&changed));
    if (cold)
    {
        while (!resolving) wait_for(&changed, &gate);
        allow_resolution = 1;
        assert(!pthread_cond_broadcast(&changed));
    }
    assert(!pthread_mutex_unlock(&gate));
    for (unsigned i = 0; i < sizeof(threads) / sizeof(*threads); ++i)
        assert(!pthread_join(threads[i], NULL));
}
int main(void)
{
    Packet p = packet(), invalid = p;
    invalid.size = 0;
    assert(API_CALL(NULL) == STATUS_INVALID_PARAMETER);
    assert(API_CALL(&invalid) == STATUS_INVALID_PARAMETER);
    assert(!opens && !locks);
    assert(API_CALL(&p) == STATUS_DLL_NOT_FOUND && p.result == 3);
    assert(opens == 1 && symbols == 0 && closes == 0);
    module_available = 1;
    assert(API_CALL(&p) == STATUS_DLL_NOT_FOUND && p.result == 3);
    assert(opens == 2 && symbols == 1 && closes == 1);
    symbol_available = hold_resolution = 1;
    wave(1);
    assert(opens == 3 && symbols == 2 && closes == 1 && calls == 8);
    unsigned cold_locks = locks;
    wave(0);
    assert(opens == 3 && symbols == 2 && closes == 1 && calls == 16);
    assert(locks == cold_locks);
    puts("FSR loader: retry, concurrent publication and warm fast path passed");
}
'''

WAKE = COMMON + r'''
typedef pthread_mutex_t SRWLOCK;
typedef pthread_cond_t CONDITION_VARIABLE;
struct fg_context { long references, closing; };
static SRWLOCK contexts_lock = PTHREAD_MUTEX_INITIALIZER;
static CONDITION_VARIABLE contexts_changed = PTHREAD_COND_INITIALIZER;
static pthread_cond_t waiter_ready = PTHREAD_COND_INITIALIZER;
static unsigned wakes;
static int waiting;
static void AcquireSRWLockExclusive(SRWLOCK *lock) { assert(!pthread_mutex_lock(lock)); }
static void ReleaseSRWLockExclusive(SRWLOCK *lock) { assert(!pthread_mutex_unlock(lock)); }
static void WakeAllConditionVariable(CONDITION_VARIABLE *condition)
{
    ++wakes;
    assert(!pthread_cond_broadcast(condition));
}
'''

WAKE_MAIN = r'''
static void *destroy_waiter(void *argument)
{
    struct fg_context *context = argument;
    AcquireSRWLockExclusive(&contexts_lock);
    waiting = 1;
    assert(!pthread_cond_signal(&waiter_ready));
    while (context->references != 1) wait_for(&contexts_changed, &contexts_lock);
    ReleaseSRWLockExclusive(&contexts_lock);
    return NULL;
}
int main(void)
{
    struct fg_context live = {2, 0}, closing = {3, 1};
    pthread_t thread;
    release_context(&live);
    assert(live.references == 1 && wakes == 0);
    assert(!pthread_create(&thread, NULL, destroy_waiter, &closing));
    AcquireSRWLockExclusive(&contexts_lock);
    while (!waiting) wait_for(&waiter_ready, &contexts_lock);
    ReleaseSRWLockExclusive(&contexts_lock);
    release_context(&closing);
    assert(closing.references == 2 && wakes == 0);
    release_context(&closing);
    assert(!pthread_join(thread, NULL));
    assert(closing.references == 1 && wakes == 1);
    puts("FSR destroy: live/nonfinal release stays quiet; final release wakes waiter");
}
'''


COM = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
static unsigned allocations;
void* operator new(std::size_t size)
{
    ++allocations;
    if (void* value = std::malloc(size)) return value;
    throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
'''

COM_MAIN = r'''
struct Object {
    void** table;
    unsigned references = 1, queries = 0, gets = 0, releases = 0, luids = 0;
    int query_result = 0;
    bool null_result = false, bad_luid = false;
    Object* returned_device = nullptr;
    std::uint32_t adapter_low = 73;
};
static Object device{};
static std::int32_t __attribute__((ms_abi)) query(
    void* value, const TestGuid* guid, void** output)
{
    auto& object = *static_cast<Object*>(value);
    ++object.queries;
    const TestGuid expected{0x189819f1, 0x1db6, 0x4b57,
        {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
    assert(!std::memcmp(guid, &expected, sizeof(expected)));
    *output = nullptr;
    if (object.query_result < 0 || object.null_result) return object.query_result;
    auto* result = object.returned_device ? object.returned_device : &device;
    ++result->references;
    *output = result;
    return object.query_result;
}
static std::int32_t __attribute__((ms_abi)) get(
    void* value, const TestGuid* guid, void** output)
{
    auto& object = *static_cast<Object*>(value);
    ++object.gets;
    return query(value, guid, output);
}
static std::uint32_t __attribute__((ms_abi)) release(void* value)
{
    auto& object = *static_cast<Object*>(value);
    assert(object.references > 1);
    ++object.releases;
    return --object.references;
}
static TestLuid* __attribute__((ms_abi)) luid(void* value, TestLuid* output)
{
    auto& object = *static_cast<Object*>(value);
    ++object.luids;
    *output = {object.adapter_low, -12};
    return object.bad_luid ? nullptr : output;
}
int main()
{
    void* table[44]{};
    table[0] = reinterpret_cast<void*>(query);
    table[2] = reinterpret_cast<void*>(release);
    table[7] = reinterpret_cast<void*>(get);
    table[43] = reinterpret_cast<void*>(luid);
    device.table = table;
    Object child{table};
    const TestLuid expected{73, -12}, wrong{74, -12};
    assert(!testOwner(nullptr, false));
    releaseCom(nullptr);
    TestLuid value{};
    assert(!testLuid(nullptr, value));
    unsigned before = allocations;
    for (unsigned i = 0; i < 32; ++i)
    {
        auto temporary = testOwner(&child, true);
        assert(temporary.get() == &device && device.references == 2);
        assert(testLuid(temporary.get(), value));
        assert(value.low == expected.low && value.high == expected.high);
    }
    assert(allocations == before);
    assert(child.gets == 32 && child.queries == 32);
    assert(device.releases == 32 && device.references == 1 && device.luids == 32);
    assert(testMatches(&child, true, expected));
    assert(!testMatches(&child, true, wrong));
    device.bad_luid = true;
    unsigned released = device.releases;
    assert(!testMatches(&child, true, expected));
    assert(device.references == 1 && device.releases == released + 1);
    device.bad_luid = false;
    for (bool is_child : {false, true})
    {
        Object& object = is_child ? child : device;
        unsigned queries = object.queries, gets = object.gets;
        released = device.releases;
        object.query_result = -1;
        assert(!testOwner(&object, is_child));
        object.query_result = 0;
        object.null_result = true;
        assert(!testOwner(&object, is_child));
        object.null_result = false;
        assert(object.queries == queries + 2 && object.gets == gets + (is_child ? 2 : 0));
        assert(device.references == 1 && device.releases == released);
        std::shared_ptr<void> persistent;
        {
            auto temporary = testOwner(&object, is_child);
            assert(device.references == 2);
            persistent = std::move(temporary);
            assert(!temporary && persistent.get() == &device);
        }
        assert(device.references == 2 && device.releases == released);
        auto copy = persistent;
        persistent.reset();
        assert(device.references == 2 && device.releases == released);
        copy.reset();
        assert(device.references == 1 && device.releases == released + 1);
    }
}
'''

HUD = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
/* Only the Windows export annotation is irrelevant to this native fixture. */
#define __declspec(value)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#define TRUE 1
typedef struct { unsigned references, adds, releases; } IUnknown;
static IUnknown *replacement;
static unsigned IUnknown_AddRef(IUnknown *object)
{
    ++object->adds;
    return ++object->references;
}
static unsigned IUnknown_Release(IUnknown *object)
{
    assert(object->references > 1);
    if (replacement) assert(replacement->references == 2);
    ++object->releases;
    return --object->references;
}
struct fg_context {
    struct FfxApiResource hudless;
    struct ffxConfigureDescFrameGeneration native_config;
    int native_config_valid;
};
'''

HUD_MAIN = r'''
int main(void)
{
    IUnknown first = {1, 0, 0}, second = {1, 0, 0};
    struct fg_context context = {0};
    struct ffxConfigureDescFrameGeneration desc = {0};
    ffxApiHeader extension = {0};
    desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    desc.header.pNext = &extension;
    desc.frameGenerationEnabled = true;
    desc.HUDLessColor.resource = &first;
    desc.HUDLessColor.description.width = 1920;
    desc.frameID = 1;
    store_native_config(&context, &desc);
    assert(first.references == 2 && first.adds == 1 && !first.releases);
    assert(context.native_config_valid && !context.native_config.header.pNext);
    assert(desc.header.pNext == &extension);

    desc.HUDLessColor.description.width = 2560;
    desc.HUDLessColor.description.height = 1440;
    desc.HUDLessColor.description.format = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    desc.HUDLessColor.description.usage = 17;
    desc.HUDLessColor.state = 23;
    desc.frameID = 2;
    desc.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    desc.allowAsyncWorkloads = true;
    desc.onlyPresentGenerated = true;
    desc.generationRect.width = 2560;
    desc.generationRect.height = 1440;
    desc.presentCallbackUserContext = &first;
    desc.frameGenerationCallbackUserContext = &second;
    store_native_config(&context, &desc);
    assert(first.references == 2 && first.adds == 1 && !first.releases);
    assert(context.hudless.resource == &first && context.hudless.state == 23);
    assert(!memcmp(&context.hudless.description, &desc.HUDLessColor.description,
                   sizeof(context.hudless.description)));
    assert(context.native_config.HUDLessColor.state == 23);
    assert(context.native_config.HUDLessColor.description.width == 2560);
    assert(context.native_config.frameID == 2 && context.native_config.flags == desc.flags);
    assert(context.native_config.allowAsyncWorkloads && context.native_config.onlyPresentGenerated);
    assert(context.native_config.generationRect.width == 2560);
    assert(context.native_config.generationRect.height == 1440);
    assert(context.native_config.presentCallbackUserContext == &first);
    assert(context.native_config.frameGenerationCallbackUserContext == &second);
    assert(!context.native_config.header.pNext && desc.header.pNext == &extension);

    replacement = &second;
    desc.HUDLessColor.resource = &second;
    store_native_config(&context, &desc);
    replacement = NULL;
    assert(first.references == 1 && first.releases == 1);
    assert(second.references == 2 && second.adds == 1 && !second.releases);
    assert(context.hudless.resource == &second);
    /* Replay may alias the saved configuration itself. */
    store_native_config(&context, &context.native_config);
    assert(second.references == 2 && second.adds == 1 && !second.releases);

    desc.frameGenerationEnabled = false;
    desc.frameID = 3;
    store_native_config(&context, &desc);
    assert(second.references == 1 && second.releases == 1);
    assert(!context.hudless.resource && !context.hudless.description.width && !context.hudless.state);
    assert(!context.native_config.HUDLessColor.resource);
    assert(!context.native_config.frameGenerationEnabled && context.native_config.frameID == 3);
    store_native_config(&context, &desc);
    assert(second.adds == 1 && second.releases == 1);
    desc.frameGenerationEnabled = true;
    store_native_config(&context, &desc);
    assert(second.references == 2 && second.adds == 2);
    desc.HUDLessColor.resource = NULL;
    store_native_config(&context, &desc);
    assert(second.references == 1 && second.releases == 2);
    assert(!context.hudless.resource && !context.native_config.HUDLessColor.resource);
}
'''


SNAPSHOT = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#define __declspec(value)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#include "yaagl_fsr_fg_bridge.h"
#define TRUE 1
#define FALSE 0
#define ARRAY_SIZE(value) (sizeof(value) / sizeof((value)[0]))
typedef int BOOL;
static unsigned lock_depth, allocations, frees, fail_allocation;
typedef struct { unsigned references; } IUnknown;
static unsigned IUnknown_AddRef(IUnknown *object) { return ++object->references; }
static unsigned IUnknown_Release(IUnknown *object)
{
    assert(!lock_depth && object->references > 1);
    return --object->references;
}
static void EnterCriticalSection(pthread_mutex_t *lock)
{
    assert(!pthread_mutex_lock(lock));
    ++lock_depth;
}
static void LeaveCriticalSection(pthread_mutex_t *lock)
{
    --lock_depth;
    assert(!pthread_mutex_unlock(lock));
}
static void *fixture_alloc(void *user, uint64_t size)
{
    assert(user == &allocations && !lock_depth);
    ++allocations;
    return fail_allocation ? NULL : malloc(size);
}
static void fixture_free(void *user, void *pointer)
{
    assert(user == &allocations && !lock_depth);
    ++frees;
    free(pointer);
}
static uint64_t pending_frames[YAAGL_FSR_FG_MAX_PENDING_FRAMES];
static unsigned pending_count;
static ffxReturnCode_t retire_result;
static ffxReturnCode_t retire_translation_frame(uint64_t context, uint64_t frame,
                                               struct yaagl_fsr_fg_retire_frame_packet *packet)
{
    (void)context;
    assert(lock_depth == 1);
    if (retire_result != FFX_API_RETURN_OK) return retire_result;
    for (unsigned i = 0; i < pending_count; ++i) {
        if (pending_frames[i] != frame) continue;
        pending_frames[i] = pending_frames[--pending_count];
        break;
    }
    packet->pending_frame_count = pending_count;
    memcpy(packet->pending_frame_ids, pending_frames,
           pending_count * sizeof(*pending_frames));
    return retire_result;
}
'''

SNAPSHOT_CONTEXT = r'''
struct fg_context {
    ffxAllocationCallbacks allocation;
    BOOL custom_allocation;
    pthread_mutex_t dispatch_lock;
    FRAME_CONFIG_STORAGE
    uint64_t translated;
    BOOL have_last_prepare_frame_id;
};
'''


def snapshot_fixture(source):
    storage = section(source, "    struct frame_config_snapshot frame_configs[",
                      "    uint32_t display_width;")
    context = SNAPSHOT_CONTEXT.replace("    FRAME_CONFIG_STORAGE", storage)
    return (SNAPSHOT
            + section(source, "struct frame_config_snapshot\n", "struct prepare_desc_prefix\n")
            + context
            + section(source, "static void *allocate_memory(", "static BOOL matching_allocator(")
            + section(source, "static void release_resource(", "static void store_native_config("))


SNAPSHOT_MAIN = r'''
int main(void)
{
    struct fg_context context = {
        .allocation = {&allocations, fixture_alloc, fixture_free},
        .custom_allocation = TRUE, .dispatch_lock = PTHREAD_MUTEX_INITIALIZER
    };
    IUnknown first = {1}, second = {1};
    struct ffxConfigureDescFrameGeneration desc = {0};
    fail_allocation = TRUE;
    assert(!allocate_memory(context_allocator(&context), sizeof(context)));
    fail_allocation = FALSE;
    void *memory = allocate_memory(context_allocator(&context), sizeof(context));
    assert(memory);
    free_memory(context_allocator(&context), memory);
    allocations = frees = 0;
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    assert(!allocations);
    desc.frameGenerationEnabled = true;
    desc.HUDLessColor.resource = &first;
    /* Sparse, nonmonotonic IDs with exact collisions under modulo-64 indexing. */
    for (unsigned i = 0; i < 64; ++i) {
        desc.frameID = 64 * ((i * 17) % 64) + 64;
        assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    }
    assert(first.references == 65);
    assert(!find_frame_config(&context, 63));
    assert(find_frame_config(&context, 191)->frame_id == 128);
    desc.frameID = 4097;
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(first.references == 65);
    desc.frameID = 128;
    desc.HUDLessColor.resource = &second;
    desc.HUDLessColor.state = 23;
    desc.HUDLessColor.description.width = 1920;
    fail_allocation = TRUE;
    /* No allocation can fail during replacement after context creation. */
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    assert(find_frame_config(&context, 128)->hudless.resource == &second);
    assert(!allocations && !frees);
    fail_allocation = FALSE;
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    assert(first.references == 64 && second.references == 2);
    assert(find_frame_config(&context, 191)->hudless.state == 23);
    assert(find_frame_config(&context, 191)->hudless.description.width == 1920);
    pending_count = 1;
    pending_frames[0] = 191;
    retire_frame_configs(&context, 4096);
    assert(!find_frame_config(&context, 127));
    assert(find_frame_config(&context, 191)->frame_id == 128);
    assert(find_frame_config(&context, 4096)->frame_id == 4096);
    assert(context.frame_config_count == 2 && first.references == 2 && second.references == 2);
    retire_result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    pending_count = 0;
    retire_frame_configs(&context, UINT64_MAX);
    assert(find_frame_config(&context, 191)->frame_id == 128);
    assert(context.frame_config_retirement == 4096);
    retire_result = FFX_API_RETURN_OK;
    retire_frame_configs(&context, 4096);
    assert(!find_frame_config(&context, 4095));
    assert(second.references == 1 && first.references == 2);
    /* An older callback must not discard the newer retained fallback. */
    retire_frame_configs(&context, 64);
    assert(find_frame_config(&context, 4096)->frame_id == 4096);
    context.have_last_prepare_frame_id = TRUE;
    clear_frame_configs(&context);
    assert(!find_frame_config(&context, UINT64_MAX) && !context.have_last_prepare_frame_id);
    assert(!context.frame_config_retirement);
    assert(first.references == 1 && second.references == 1);

    /* Every remaining sparse Prepare keeps its exact config regardless of
     * completion order; completed configs do not accumulate above an orphan. */
    IUnknown resources[64];
    uint64_t ids[64];
    BOOL outstanding[64];
    uint64_t newest_completed = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(ids); ++i) {
        resources[i].references = 1;
        ids[i] = i == 63 ? UINT64_MAX : (uint64_t)i << 56;
        outstanding[i] = TRUE;
        pending_frames[i] = ids[i];
        desc.frameID = ids[i];
        desc.HUDLessColor.resource = &resources[i];
        assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    }
    pending_count = ARRAY_SIZE(ids);
    for (unsigned i = 0; i < ARRAY_SIZE(ids); ++i) {
        unsigned index = (i * 17 + 31) % ARRAY_SIZE(ids);
        uint64_t id = ids[index];
        if (id > newest_completed) newest_completed = id;
        outstanding[index] = FALSE;
        retire_frame_configs(&context, id);
        assert(context.frame_config_retirement == newest_completed);
        assert(context.frame_config_count == pending_count + 1);
        for (unsigned j = 0; j < ARRAY_SIZE(ids); ++j) {
            assert(resources[j].references ==
                   (outstanding[j] || ids[j] == newest_completed ? 2u : 1u));
            if (outstanding[j]) {
                struct frame_config_snapshot *config = find_frame_config(&context, ids[j]);
                assert(config && config->frame_id == ids[j] &&
                       config->hudless.resource == &resources[j]);
            }
        }
    }
    clear_frame_configs(&context);
    for (unsigned i = 0; i < ARRAY_SIZE(ids); ++i) assert(resources[i].references == 1);

    desc.HUDLessColor.resource = &first;
    desc.frameID = 200;
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    pending_frames[0] = 201;
    pending_count = 1;
    /* Frame 201 uses config 200, not an exact frame/config-ID match. */
    for (uint64_t id = 202; id != 4298; ++id) {
        desc.frameID = id;
        desc.HUDLessColor.resource = &second;
        assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
        pending_frames[pending_count++] = id;
        retire_frame_configs(&context, id);
        assert(pending_count == 1 && context.frame_config_count == 2);
        assert(find_frame_config(&context, 201)->frame_id == 200);
        assert(find_frame_config(&context, 201)->hudless.resource == &first);
        assert(find_frame_config(&context, id)->frame_id == id);
        assert(first.references == 2 && second.references == 2);
    }
    /* A config newer than every completed frame is still future work. */
    desc.frameID = 5000;
    assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    retire_frame_configs(&context, 201);
    assert(!pending_count && context.frame_config_count == 2);
    assert(!find_frame_config(&context, 201));
    assert(find_frame_config(&context, 4999)->frame_id == 4297);
    assert(find_frame_config(&context, 5000)->frame_id == 5000);
    assert(first.references == 1 && second.references == 3);
    clear_frame_configs(&context);
    assert(first.references == 1 && second.references == 1);
    assert(!allocations && !frees);
    assert(!pthread_mutex_destroy(&context.dispatch_lock));
}
'''


PRESENT_CALLBACK = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define __declspec(value)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#include "yaagl_fsr_fg_bridge.h"
typedef int BOOL;
typedef struct { int unused; } IDXGISwapChain4;
struct stable_swapchain;
struct stable_swapchain_vtbl {
    IDXGISwapChain4 *(*real)(struct stable_swapchain *);
};
struct stable_swapchain { const struct stable_swapchain_vtbl *lpVtbl; };
struct fg_context { struct stable_swapchain *swapchain; uint64_t present_source; };
struct callback_binding {
    struct fg_context *context;
    FfxApiPresentCallbackFunc present;
    void *present_user;
    BOOL only_generated;
};
static struct { FfxApiPresentCallbackFunc default_present; } native;
static IDXGISwapChain4 real_swapchain;
static IDXGISwapChain4 *get_real(struct stable_swapchain *swapchain)
{
    assert(swapchain);
    return &real_swapchain;
}
static struct yaagl_fsr_fg_present_packet observed;
static unsigned notifications;
static ffxReturnCode_t bridge_call(void *packet)
{
    observed = *(struct yaagl_fsr_fg_present_packet *)packet;
    ++notifications;
    return FFX_API_RETURN_OK;
}
'''

PRESENT_CALLBACK_MAIN = r'''
static struct ffxCallbackDescFrameGenerationPresentPremulAlpha extension;
static unsigned app_calls, default_calls;
static ffxReturnCode_t default_present(ffxCallbackDescFrameGenerationPresent *desc, void *user)
{
    assert(!user && desc->header.pNext == &extension.header && extension.usePremulAlpha);
    ++default_calls;
    return FFX_API_RETURN_OK;
}
static ffxReturnCode_t app_present(ffxCallbackDescFrameGenerationPresent *desc, void *user)
{
    assert(user == &app_calls);
    ++app_calls;
    /* A nested presentation occurs before the outer callback returns.
     * Descriptor edits must not change the outer native packet's identity.
     */
    struct yaagl_fsr_fg_present_packet nested = {0};
    nested.frame_id = 99;
    bridge_call(&nested);
    desc->frameID = 99;
    desc->isGeneratedFrame = false;
    return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
}
int main(void)
{
    const struct stable_swapchain_vtbl vtbl = {get_real};
    struct stable_swapchain swapchain = {&vtbl};
    struct fg_context context = {&swapchain, 7};
    struct callback_binding binding = {&context, app_present, &app_calls, 1};
    ffxCallbackDescFrameGenerationPresent desc = {0};
    native.default_present = default_present;
    desc.frameID = 3;
    desc.isGeneratedFrame = true;
    assert(compose_present(&binding, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(app_calls == 1 && notifications == 2);
    assert(observed.frame_id == 3 && observed.generated && observed.source == 7 &&
           observed.only_generated);
    assert(observed.swapchain == (uintptr_t)&real_swapchain);
    binding.present = NULL;
    extension.usePremulAlpha = true;
    desc.header.pNext = &extension.header;
    assert(compose_present(&binding, &desc) == FFX_API_RETURN_OK);
    assert(default_calls == 1 && notifications == 3 && !observed.generated);
    native.default_present = NULL;
    binding.present = app_present;
    assert(compose_present(&binding, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(app_calls == 2 && notifications == 4 && observed.frame_id == 99);
}
'''


BINDINGS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#define __declspec(value)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
typedef int BOOL;
struct fg_context;
'''

BINDINGS_NATIVE = r'''
struct stable_swapchain;
struct stable_swapchain_vtbl {
    bool (*wait_for_presents)(struct stable_swapchain *);
};
struct stable_swapchain { const struct stable_swapchain_vtbl *lpVtbl; };
struct fg_context {
    ffxContext original;
    struct stable_swapchain *swapchain;
    struct callback_binding *native_bindings, *active_native_binding;
};
static struct callback_binding *installed;
static unsigned allocations, frees, waits;
static bool drained = true;
static bool wait_presenter(struct stable_swapchain *swapchain)
{
    assert(swapchain);
    ++waits;
    return drained;
}
static const ffxAllocationCallbacks *context_allocator(struct fg_context *context)
{
    (void)context;
    return NULL;
}
static void *allocate_memory(const ffxAllocationCallbacks *callbacks, size_t size)
{
    (void)callbacks;
    ++allocations;
    return calloc(1, size);
}
static void free_memory(const ffxAllocationCallbacks *callbacks, void *memory)
{
    (void)callbacks;
    assert(memory != installed); /* Draining does not uninstall a callback. */
    ++frees;
    free(memory);
}
static ffxReturnCode_t native_present_callback(ffxCallbackDescFrameGenerationPresent *desc, void *user)
{
    (void)desc; (void)user;
    return FFX_API_RETURN_OK;
}
static ffxReturnCode_t native_generation_callback(ffxDispatchDescFrameGeneration *desc, void *user)
{
    (void)desc; (void)user;
    return FFX_API_RETURN_OK;
}
static ffxReturnCode_t configure_native(ffxContext *context, const ffxConfigureDescHeader *header)
{
    const struct ffxConfigureDescFrameGeneration *desc = (const void *)header;
    (void)context;
    if (!(desc->flags & FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY))
        installed = desc->presentCallbackUserContext;
    return FFX_API_RETURN_OK;
}
static struct {
    FfxApiPresentCallbackFunc default_present;
    ffxReturnCode_t (*configure)(ffxContext *, const ffxConfigureDescHeader *);
} native = {native_present_callback, configure_native};
'''

BINDINGS_MAIN = r'''
int main(void)
{
    const struct stable_swapchain_vtbl vtbl = {wait_presenter};
    struct stable_swapchain swapchain = {&vtbl};
    struct fg_context context = {0};
    struct ffxConfigureDescFrameGeneration desc = {0};
    context.swapchain = &swapchain;
    assert(configure_native_callbacks(&context, &desc) == FFX_API_RETURN_OK);
    struct callback_binding *first = installed;
    assert(first && context.active_native_binding == first && allocations == 1 && !frees);
    unsigned previous_waits = waits;
    desc.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    desc.frameGenerationCallback = native_generation_callback;
    desc.onlyPresentGenerated = true;
    assert(configure_native_callbacks(&context, &desc) == FFX_API_RETURN_OK);
    assert(installed == first && context.active_native_binding == first);
    assert(allocations == 1 && !frees && waits == previous_waits && !first->only_generated);
    desc.flags = 0;
    drained = false;
    assert(configure_native_callbacks(&context, &desc) == FFX_API_RETURN_OK);
    assert(installed != first && installed->only_generated && allocations == 2 && !frees);
    drained = true;
    desc.frameGenerationCallback = NULL;
    assert(configure_native_callbacks(&context, &desc) == FFX_API_RETURN_OK);
    assert(allocations == 3 && frees == 2 && installed->only_generated);
    desc.onlyPresentGenerated = false;
    assert(configure_native_callbacks(&context, &desc) == FFX_API_RETURN_OK);
    assert(allocations == 4 && frees == 3 && !installed->only_generated);
    installed = context.active_native_binding = NULL;
    reclaim_native_bindings(&context);
    assert(!context.native_bindings && frees == allocations);
}
'''


CONFIGURE = r'''
#include "yaagl_fsr_fg_bridge.h"
typedef int LONG;
typedef pthread_mutex_t CRITICAL_SECTION;
typedef pthread_mutex_t SRWLOCK;
#define AcquireSRWLockExclusive EnterCriticalSection
#define ReleaseSRWLockExclusive LeaveCriticalSection
static LONG InterlockedCompareExchange(LONG *value, LONG replacement, LONG expected)
{
    LONG old = *value;
    if (old == expected) *value = replacement;
    return old;
}
static LONG InterlockedExchange(LONG *value, LONG replacement)
{
    LONG old = *value;
    *value = replacement;
    return old;
}
struct stable_swapchain;
struct stable_swapchain_vtbl {
    void (*set_config)(struct stable_swapchain *, const FfxFrameGenerationConfig *);
    bool (*wait_for_presents)(struct stable_swapchain *);
};
struct stable_swapchain { const struct stable_swapchain_vtbl *lpVtbl; };
'''

CONFIGURE_BOUNDARIES = r'''
static SRWLOCK contexts_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fg_context *contexts;
static unsigned bridge_on, bridge_off, notifications, swapchain_references = 1;
static BOOL translator_enabled, reject_activation;
static FfxFrameGenerationConfig installed_config;
static struct stable_swapchain *get_stable_swapchain(void *object)
{
    ++swapchain_references;
    return object;
}
static void release_swapchain(struct stable_swapchain *swapchain)
{
    assert(swapchain && swapchain_references > 1);
    --swapchain_references;
}
static bool wait_presenter(struct stable_swapchain *swapchain)
{
    assert(swapchain && !lock_depth);
    return true;
}
static void set_config(struct stable_swapchain *swapchain, const FfxFrameGenerationConfig *config)
{
    struct callback_binding *binding = config->frameGenerationCallbackContext;
    assert(swapchain && !lock_depth);
    /* The native boundary consumes the snapshot synchronously, before enabled
     * is published by configure_frame_generation. */
    if (config->frameGenerationEnabled) {
        assert(binding && translator_enabled);
        struct frame_config_snapshot *snapshot = find_frame_config(binding->context, config->frameID);
        assert(snapshot && snapshot->frame_id == config->frameID);
        assert(snapshot->hudless.resource == config->HUDLessColor.resource);
        assert(snapshot->hudless.state == config->HUDLessColor.state);
    }
    installed_config = *config;
    ++notifications;
}
static ffxReturnCode_t bridge_call(void *opaque)
{
    const struct yaagl_fsr_fg_configure_packet *packet = opaque;
    assert(packet->header.operation == YAAGL_FSR_FG_CONFIGURE);
    assert(packet->header.context == 7);
    if (packet->enabled) {
        ++bridge_on;
        if (reject_activation) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    } else ++bridge_off;
    translator_enabled = packet->enabled;
    return FFX_API_RETURN_OK;
}
/* Callback execution and the native provider are outside this configuration
 * fixture. Trap accidental entry instead of returning invented success. */
static ffxReturnCode_t present_callback(ffxCallbackDescFrameGenerationPresent *desc, void *user)
{
    (void)desc; (void)user;
    abort();
}
static ffxReturnCode_t generation_callback(ffxDispatchDescFrameGeneration *desc, void *user)
{
    (void)desc; (void)user;
    abort();
}
#define native_present_callback present_callback
#define native_generation_callback generation_callback
static ffxReturnCode_t native_configure(ffxContext *context, const ffxConfigureDescHeader *desc)
{
    (void)context; (void)desc;
    abort();
}
static struct {
    FfxApiPresentCallbackFunc default_present;
    ffxReturnCode_t (*configure)(ffxContext *, const ffxConfigureDescHeader *);
} native = {NULL, native_configure};
'''

CONFIGURE_MAIN = r'''
static void exercise_configuration(BOOL notify)
{
    const struct stable_swapchain_vtbl vtbl = {set_config, wait_presenter};
    struct stable_swapchain swapchain = {&vtbl};
    struct fg_context context = {
        .allocation = {&allocations, fixture_alloc, fixture_free},
        .custom_allocation = TRUE, .dispatch_lock = PTHREAD_MUTEX_INITIALIZER,
        .mode = CONTEXT_METALFX, .translated = 7
    };
    IUnknown first = {1}, second = {1};
    struct ffxConfigureDescFrameGeneration desc = {0};
    desc.swapChain = &swapchain;
    desc.flags = notify ? 0 : FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    desc.frameGenerationEnabled = true;
    desc.HUDLessColor.resource = &first;
    desc.frameID = 1;
    bridge_on = bridge_off = notifications = 0;
    contexts = &context;
    reject_activation = TRUE;
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(!context.enabled && !translator_enabled && !context.native_config_valid);
    assert(!context.frame_config_count && !context.swapchain && first.references == 1);
    reject_activation = FALSE;
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(context.enabled && translator_enabled && first.references == 3);
    struct callback_binding *binding = context.binding;
    desc.frameID = 2;
    desc.HUDLessColor.resource = &second;
    desc.HUDLessColor.state = 23;
    desc.HUDLessColor.description.width = 1920;
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(context.binding == binding && bridge_on == 2 && !bridge_off);
    assert(context.native_config.frameID == 2 && context.hudless.resource == &second);
    assert(find_frame_config(&context, 2)->hudless.state == 23);
    assert(first.references == 2 && second.references == 3);
    assert(notifications == (notify ? 2u : 0u));
    if (notify) {
        assert(installed_config.frameID == 2 && installed_config.HUDLessColor.resource == &second);
        assert(installed_config.HUDLessColor.description.width == 1920);
        assert(installed_config.frameGenerationCallbackContext == binding);
    }
    /* Fill the real fixed snapshot storage, then fail a repeated ON. */
    for (desc.frameID = 3; desc.frameID <= 64; ++desc.frameID)
        assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(context.enabled && translator_enabled && bridge_on == 2 && !bridge_off);
    assert(context.native_config.frameID == 2 && context.frame_config_count == 64);
    assert(notifications == (notify ? 2u : 0u));
    desc.frameGenerationEnabled = false;
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(!context.enabled && !translator_enabled && !context.frame_config_count);
    assert(!context.hudless.resource && first.references == 1 && second.references == 1);
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(bridge_off == 2 && notifications == (notify ? 4u : 0u));
    desc.frameGenerationEnabled = true;
    /* A full snapshot table while disabled forces initial-activation rollback. */
    for (desc.frameID = 1; desc.frameID <= 64; ++desc.frameID)
        assert(snapshot_frame_config(&context, &desc) == FFX_API_RETURN_OK);
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    assert(!context.enabled && !translator_enabled && bridge_on == 3 && bridge_off == 3);
    assert(!context.native_config.frameGenerationEnabled && !context.hudless.resource);
    clear_frame_configs(&context);
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(context.enabled && translator_enabled && bridge_on == 4);
    assert(context.native_config.frameID == 65 && find_frame_config(&context, 65));
    desc.frameGenerationEnabled = false;
    assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
    assert(!context.enabled && !translator_enabled && second.references == 1);
    assert(detach_swapchain(&context) == FFX_API_RETURN_OK);
    assert(swapchain_references == 1);
    /* Pending configurations deliberately notify on every call, including OFF,
     * without publishing selected-mode enabled state or snapshots. */
    context.mode = MODE_PENDING;
    unsigned on = bridge_on, off = bridge_off, notified = notifications;
    for (unsigned i = 0; i < 4; ++i) {
        desc.frameGenerationEnabled = i < 2;
        desc.frameID = 100 + i;
        assert(configure_frame_generation(&context, &desc) == FFX_API_RETURN_OK);
        assert(context_mode(&context) == MODE_PENDING && !context.enabled);
        assert(context.native_config.frameID == desc.frameID && !context.frame_config_count);
        assert(translator_enabled == desc.frameGenerationEnabled);
    }
    assert(bridge_on == on + 2 && bridge_off == off + 2 && notifications == notified);
    assert(second.references == 1 && !context.hudless.resource);
    retire_frame_configs(&context, desc.frameID);
    assert(!pthread_mutex_destroy(&context.dispatch_lock));
    contexts = NULL;
}
int main(void)
{
    exercise_configuration(TRUE);
    exercise_configuration(FALSE);
    assert(allocations == frees);
}
'''


NATIVE_CREATE = COMMON + r'''
#include <stdlib.h>
#define __declspec(attribute)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
typedef unsigned char BYTE;
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef int BOOL;
typedef void *HMODULE;
typedef struct { uint32_t a; uint16_t b, c; BYTE d[8]; } GUID;
typedef struct { int32_t e_lfanew; } IMAGE_DOS_HEADER;
typedef struct { DWORD VirtualAddress, Size; } IMAGE_DATA_DIRECTORY;
typedef struct {
    struct {
        uint16_t Magic;
        DWORD SizeOfImage;
        IMAGE_DATA_DIRECTORY DataDirectory[16];
    } OptionalHeader;
} IMAGE_NT_HEADERS64;
typedef struct { DWORD Type, SizeOfData, AddressOfRawData; } IMAGE_DEBUG_DIRECTORY;
#define TRUE 1
#define FALSE 0
#define IMAGE_NT_OPTIONAL_HDR64_MAGIC 0x20b
#define IMAGE_DIRECTORY_ENTRY_DEBUG 6
#define IMAGE_DEBUG_TYPE_CODEVIEW 2
#define FG_METHOD
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
#define GET_MODULE_HANDLE_EX_FLAG_PIN 1
#define PAGE_READWRITE 4
#define ERR(...) ((void)0)
struct native_api {
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
};
static struct native_api native;
typedef ffxReturnCode_t (*native_swapchain_create_func)(
    void *, ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks **);
static ffxReturnCode_t native_swapchain_create(
    void *, ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks **);
static const BYTE *native_swapchain_base;
static native_swapchain_create_func native_swapchain_create_original;
static int allow_pin = 1, allow_protection = 1;
static unsigned pins, protection_restores;
static BOOL GetModuleHandleExW(DWORD flags, const WCHAR *address, HMODULE *module)
{
    assert(flags == (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN));
    assert((const void *)address == (const void *)native_swapchain_create);
    *module = NULL;
    if (!allow_pin) return FALSE;
    ++pins;
    return TRUE;
}
static BOOL VirtualProtect(void *address, size_t size, DWORD protection, DWORD *previous)
{
    (void)address;
    assert(size == sizeof(void *));
    *previous = 2;
    if (protection != PAGE_READWRITE) { assert(protection == 2); ++protection_restores; }
    return allow_protection;
}
static void *InterlockedCompareExchangePointer(void **slot, void *exchange, void *compare)
{ return __sync_val_compare_and_swap(slot, compare, exchange); }
static _Thread_local const void *callback_return;
#define __builtin_return_address(depth) callback_return
'''

NATIVE_CREATE_MAIN = r'''
enum scenario { REJECT, SUCCEED, PUBLISHED_ERROR, FREED_ERROR, OTHER_OWNER, OTHER_CALLSITE, EARLY };
struct ledger {
    void *pointers[8], *resource;
    unsigned count, allocs, frees, native_allocs, native_frees, gpu_owners;
    ffxAllocationCallbacks surviving_callbacks;
    int nested;
};
struct descriptor {
    ffxApiHeader header;
    struct ledger *ledger;
    enum scenario scenario;
    int concurrent;
};
static _Thread_local struct ledger *active_ledger;
static pthread_mutex_t create_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t creates_changed = PTHREAD_COND_INITIALIZER;
static unsigned creates_ready;
static ffxReturnCode_t create_native_swapchain(
    ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks *);

static void *user_allocate(void *opaque, uint64_t size)
{
    struct ledger *ledger = opaque;
    void *memory = malloc(size);
    assert(ledger == active_ledger && memory && ledger->count < 8);
    ledger->pointers[ledger->count++] = memory;
    ++ledger->allocs;
    if (ledger->nested)
    {
        struct ledger nested = {0};
        struct descriptor desc = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12, NULL},
                                  &nested, REJECT, 0};
        ffxAllocationCallbacks callbacks = {&nested, user_allocate, NULL};
        ffxContext context = NULL;
        callbacks.dealloc = ledger->surviving_callbacks.dealloc;
        ledger->nested = 0;
        active_ledger = &nested;
        assert(create_native_swapchain(&context, &desc.header, &callbacks) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        assert(!context && nested.allocs == 1 && nested.frees == 1 && !nested.count);
        active_ledger = ledger;
    }
    return memory;
}

static void user_deallocate(void *opaque, void *memory)
{
    struct ledger *ledger = opaque;
    unsigned i;
    assert(ledger == active_ledger);
    assert(memory != ledger->resource || !ledger->gpu_owners);
    for (i = 0; i < ledger->count && ledger->pointers[i] != memory; ++i) {}
    assert(i < ledger->count);
    ledger->pointers[i] = ledger->pointers[--ledger->count];
    ++ledger->frees;
    free(memory);
}

static void *native_allocate(size_t size)
{
    ++active_ledger->native_allocs;
    return user_allocate(active_ledger, size);
}

static void native_deallocate(void *memory)
{
    ++active_ledger->native_frees;
    user_deallocate(active_ledger, memory);
}

static unsigned return_offset(uint64_t type)
{
    if (type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12) return 0x1230d;
    if (type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12) return 0x12458;
    return 0x12579;
}

static ffxReturnCode_t provider_create(
    void *provider, ffxContext *output, ffxCreateContextDescHeader *header,
    const ffxAllocationCallbacks **allocator)
{
    struct descriptor *desc = (void *)header;
    struct ledger *ledger = desc->ledger;
    const ffxAllocationCallbacks *callbacks = *allocator;
    void *memory;
    (void)provider;
    assert(ledger == active_ledger);
    if (desc->scenario == EARLY) return FFX_API_RETURN_ERROR_PARAMETER;
    if (!native_swapchain_base ||
        header->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)
    {
        assert(callbacks && callbacks->pUserData == ledger && callbacks->alloc == user_allocate);
        /* A partial effect/backend owner may keep callbacks after create returns. */
        ledger->surviving_callbacks = *callbacks;
        ledger->resource = callbacks->alloc(callbacks->pUserData, 24);
        ledger->gpu_owners = 1;
        return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    callback_return = native_swapchain_base + return_offset(header->type);
    if (desc->scenario == OTHER_CALLSITE) callback_return = native_swapchain_base + 0x12457;
    memory = callbacks->alloc(callbacks->pUserData, 24);
    if (desc->scenario == OTHER_OWNER)
    {
        callback_return = native_swapchain_base + 0x104190;
        ledger->resource = callbacks->alloc(callbacks->pUserData, 24);
        ledger->gpu_owners = 1;
    }
    if (desc->concurrent)
    {
        assert(!pthread_mutex_lock(&create_gate));
        ++creates_ready;
        assert(!pthread_cond_broadcast(&creates_changed));
        while (creates_ready != 8) wait_for(&creates_changed, &create_gate);
        assert(!pthread_mutex_unlock(&create_gate));
    }
    if (desc->scenario == FREED_ERROR) callbacks->dealloc(callbacks->pUserData, memory);
    if (desc->scenario == SUCCEED || desc->scenario == PUBLISHED_ERROR) *output = memory;
    return desc->scenario == SUCCEED ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
}

static ffxReturnCode_t create_native_swapchain(
    ffxContext *output, ffxCreateContextDescHeader *header, const ffxAllocationCallbacks *callbacks)
{
    /* The real export selects either the patched SDK vtable or an untouched
     * external/effect provider before passing its local Allocator by reference. */
    if (!native_swapchain_base || header->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)
        return provider_create(NULL, output, header, &callbacks);
    return native_swapchain_create(NULL, output, header, &callbacks);
}

static ffxReturnCode_t provider_destroy(ffxContext *context, const ffxAllocationCallbacks *callbacks)
{
    assert(*context);
    if (callbacks)
    {
        assert(callbacks->pUserData == active_ledger && callbacks->dealloc == user_deallocate);
        callbacks->dealloc(callbacks->pUserData, *context);
    }
    else native_deallocate(*context);
    *context = NULL;
    return FFX_API_RETURN_OK;
}

static void run_create(uint64_t type, enum scenario scenario, int custom, int concurrent, int nested)
{
    struct ledger ledger = {0};
    struct descriptor desc = {{type, NULL}, &ledger, scenario, concurrent};
    ffxAllocationCallbacks callbacks = {&ledger, user_allocate, user_deallocate};
    ffxContext output = NULL;
    ffxReturnCode_t result;
    ledger.nested = nested;
    ledger.surviving_callbacks = callbacks;
    active_ledger = &ledger;
    result = create_native_swapchain(&output, &desc.header, custom ? &callbacks : NULL);
    if (scenario == SUCCEED || scenario == PUBLISHED_ERROR)
    {
        assert(output && ledger.count == 1 && !ledger.frees);
        assert(result == (scenario == SUCCEED ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR));
        assert(native.destroy(&output, custom ? &callbacks : NULL) == FFX_API_RETURN_OK);
    }
    else if (scenario == OTHER_OWNER)
    {
        assert(!output && ledger.allocs == 2 && ledger.frees == 1 && ledger.count == 1 && ledger.gpu_owners == 1);
        ledger.gpu_owners = 0;
        if (custom) callbacks.dealloc(callbacks.pUserData, ledger.resource);
        else native_deallocate(ledger.resource);
    }
    else if (scenario == OTHER_CALLSITE)
    {
        assert(!output && ledger.allocs == 1 && !ledger.frees && ledger.count == 1);
        if (custom) callbacks.dealloc(callbacks.pUserData, ledger.pointers[0]);
        else native_deallocate(ledger.pointers[0]);
    }
    else
    {
        assert(!output && result != FFX_API_RETURN_OK && !ledger.count);
        assert(ledger.allocs == ledger.frees);
    }
    assert(!ledger.count && ledger.allocs == ledger.frees);
    assert(custom ? !ledger.native_allocs : ledger.native_allocs == ledger.allocs);
    assert(custom ? !ledger.native_frees : ledger.native_frees == ledger.frees);
}

static void *create_worker(void *argument)
{
    uintptr_t index = (uintptr_t)argument;
    const uint64_t types[] = {
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12,
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12,
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12
    };
    run_create(types[index % 3], index % 2 ? REJECT : SUCCEED, index % 3 != 0, 1, 0);
    return NULL;
}

int main(void)
{
    static const GUID pdb = {0xf977ea5e, 0xeaed, 0x467f,
        {0x80, 0x0d, 0xe4, 0x37, 0xac, 0x3b, 0x9e, 0x74}};
    static const BYTE allocation[] = {0x48,0x8b,0x41,0x08,0xba,0x18,0,0,0,0x48,0x8b,0x09,0xff,0xd0,0xeb,0x0b};
    static const BYTE failure[] = {0x85,0xc0,0x0f,0x84,0x37,0xff,0xff,0xff,0xb8,3,0,0,0,0xeb,5};
    const uint64_t types[] = {
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12,
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12,
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12
    };
    BYTE *image = calloc(1, 0x247a000);
    IMAGE_DOS_HEADER *dos = (void *)image;
    IMAGE_NT_HEADERS64 *nt = (void *)(image + 128);
    IMAGE_DEBUG_DIRECTORY *debug = (void *)(image + 4096);
    DWORD age = 1;
    void *(*allocate)(size_t) = native_allocate;
    void (*deallocate)(void *) = native_deallocate;
    pthread_t workers[8];
    assert(image);
    dos->e_lfanew = 128;
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.SizeOfImage = 0x247a000;
    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG] =
        (IMAGE_DATA_DIRECTORY){4096, sizeof(*debug)};
    *debug = (IMAGE_DEBUG_DIRECTORY){IMAGE_DEBUG_TYPE_CODEVIEW, 24, 8192};
    memcpy(image + 8192, "RSDS", 4);
    memcpy(image + 8196, &pdb, sizeof(pdb));
    memcpy(image + 8212, &age, sizeof(age));
    memcpy(image + 0x122ff, allocation, sizeof(allocation));
    memcpy(image + 0x1244a, allocation, sizeof(allocation));
    memcpy(image + 0x1256b, allocation, sizeof(allocation));
    memcpy(image + 0x125d1, failure, sizeof(failure));
    *(void **)(image + 0x24657c8) = image + 0x12290;
    *(void **)(image + 0x106458) = image + 0x6d40;
    *(void **)(image + 0x24674b0) = image + 0xf25c0;
    native.create = (PfnFfxCreateContext)(image + 0x1040d0);
    native.destroy = (PfnFfxDestroyContext)(image + 0x1042b0);
    assert(native_swapchain_create_base(image, &native) == image);
    image[8196] ^= 1;
    assert(!native_swapchain_create_base(image, &native));
    image[8196] ^= 1;
    image[8212] = 2;
    assert(!native_swapchain_create_base(image, &native));
    image[8212] = 1;
    ++nt->OptionalHeader.SizeOfImage;
    assert(!native_swapchain_create_base(image, &native));
    --nt->OptionalHeader.SizeOfImage;
    debug->AddressOfRawData = 0x247a000;
    assert(!native_swapchain_create_base(image, &native));
    debug->AddressOfRawData = 8192;
    for (unsigned i = 0; i < 3; ++i)
    {
        unsigned offset = return_offset(types[i]) - 14;
        image[offset] ^= 1;
        assert(!native_swapchain_create_base(image, &native));
        image[offset] ^= 1;
    }
    image[0x125d9] ^= 1;
    assert(!native_swapchain_create_base(image, &native));
    image[0x125d9] ^= 1;
    native.create = create_native_swapchain;
    assert(!native_swapchain_create_base(image, &native));
    native.create = (PfnFfxCreateContext)(image + 0x1040d0);
    allow_pin = 0;
    install_native_swapchain_rollback(image, &native);
    assert(!native_swapchain_base && *(void **)(image + 0x24657c8) == image + 0x12290);
    allow_pin = 1;
    allow_protection = 0;
    install_native_swapchain_rollback(image, &native);
    assert(!native_swapchain_base && *(void **)(image + 0x24657c8) == image + 0x12290);
    allow_protection = 1;
    install_native_swapchain_rollback(image, &native);
    assert(native_swapchain_base == image && pins == 2 && protection_restores == 1);
    assert(*(void **)(image + 0x24657c8) == (void *)native_swapchain_create);
    assert(*(void **)(image + 0x106458) == image + 0x6d40);
    assert(*(void **)(image + 0x24674b0) == image + 0xf25c0);
    assert((void *)native_swapchain_create_original == image + 0x12290);
    native.create = create_native_swapchain;
    native.destroy = provider_destroy;
    native_swapchain_create_original = provider_create;
    memcpy(image + 0x106260, &allocate, sizeof(allocate));
    memcpy(image + 0x106258, &deallocate, sizeof(deallocate));
    for (unsigned i = 0; i < 3; ++i)
        for (int custom = 0; custom < 2; ++custom)
            for (int scenario = REJECT; scenario <= EARLY; ++scenario)
                run_create(types[i], scenario, custom, 0, 0);
    run_create(types[0], REJECT, 1, 0, 1);
    for (uintptr_t i = 0; i < 8; ++i) assert(!pthread_create(&workers[i], NULL, create_worker, (void *)i));
    for (unsigned i = 0; i < 8; ++i) assert(!pthread_join(workers[i], NULL));
    for (unsigned i = 0; i < 2; ++i)
    {
        struct ledger ledger = {0};
        struct descriptor desc = {{i ? types[1] : FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, NULL},
                                  &ledger, REJECT, 0};
        ffxAllocationCallbacks callbacks = {&ledger, user_allocate, user_deallocate};
        ffxContext output = NULL;
        native_swapchain_base = i ? NULL : image;
        active_ledger = &ledger;
        assert(create_native_swapchain(&output, &desc.header, &callbacks) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        assert(!output && ledger.count == 1 && !ledger.frees && ledger.gpu_owners == 1);
        ledger.gpu_owners = 0;
        ledger.surviving_callbacks.dealloc(ledger.surviving_callbacks.pUserData, ledger.resource);
        assert(!ledger.count && ledger.allocs == ledger.frees);
    }
    free(image);
    puts("Native FG create: exact unpublished rollback, allocator identity, publication and concurrent calls passed");
}
'''


def compile_and_run(code, cxx=False, flags=()):
    with tempfile.TemporaryDirectory(prefix="yaagl-fsr-lifecycle-") as directory:
        source = pathlib.Path(directory) / ("lifecycle.cpp" if cxx else "lifecycle.c")
        binary = pathlib.Path(directory) / "lifecycle"
        source.write_text(code)
        compiler = ("clang++", "-std=c++20", "-arch", "x86_64", "-Wl,-adhoc_codesign") if cxx else ("clang", "-std=c11")
        subprocess.run((*compiler, *flags, "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra",
                        "-Werror", "-pthread", "-I", str(ROOT / "include"),
                        "-iquote", str(ROOT),
                        str(source), "-o", str(binary)), check=True, timeout=60)
        subprocess.run((str(binary),), check=True, timeout=30)


class FsrLifecycleTest(unittest.TestCase):
    def test_query_from_exclusive_configure_callback(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        query = section(source, "ffxReturnCode_t ffxQuery(", "ffxReturnCode_t ffxDispatch(")
        retirement = section(source,
            "                InterlockedExchange(&context->mode, CONTEXT_METALFX);",
            "                if (context->native_config_valid)")
        compile_and_run(COMMON + r'''
#include <wchar.h>
#define __declspec(attribute)
#include "yaagl_fsr3_lifetime.h"
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#define TRUE 1
#define FALSE 0
#define AUTOMATIC_PROVIDER_ID UINT64_C(1)
#define METALFX_PROVIDER_ID UINT64_C(2)
typedef int BOOL;
typedef pthread_rwlock_t SRWLOCK;
enum context_mode { CONTEXT_NATIVE, MODE_PENDING, CONTEXT_METALFX, CONTEXT_SWAPCHAIN };
struct fg_context {
    SRWLOCK configure_lock, original_lock;
    enum context_mode mode;
    ffxContext original;
    BOOL original_source;
    ffxApiMessage message;
    uint32_t debug_level;
};
static struct fg_context contexts[2];
static unsigned native_calls, retirement_queries;
static const char automatic_provider_name[] = "automatic", metalfx_provider_name[] = "metalfx";
static void AcquireSRWLockShared(SRWLOCK *lock) {
    /* Real exclusive ownership must reject the old recursive/cross-context
     * configure-lock acquisition immediately, rather than hang this test. */
    assert(!pthread_rwlock_tryrdlock(lock));
}
static void ReleaseSRWLockShared(SRWLOCK *lock) { assert(!pthread_rwlock_unlock(lock)); }
static void AcquireSRWLockExclusive(SRWLOCK *lock) { assert(!pthread_rwlock_trywrlock(lock)); }
static void ReleaseSRWLockExclusive(SRWLOCK *lock) { assert(!pthread_rwlock_unlock(lock)); }
static BOOL in_context_callback(struct fg_context *context) { (void)context; return FALSE; }
static enum context_mode context_mode(const struct fg_context *context) { return context->mode; }
static void InterlockedExchange(enum context_mode *mode, enum context_mode value) { *mode = value; }
static struct fg_context *acquire_context(ffxContext *handle) {
    assert(handle && (*handle == &contexts[0] || *handle == &contexts[1]));
    return *handle;
}
static void release_context(struct fg_context *context) { (void)context; }
static BOOL valid_chain(const ffxQueryDescHeader *desc) { return desc != NULL; }
static BOOL have_native(void) { return TRUE; }
static ffxReturnCode_t query_versions(ffxQueryDescHeader *desc) { (void)desc; return FFX_API_RETURN_OK; }
static struct FfxApiEffectMemoryUsage *memory_query_output(ffxQueryDescHeader *desc) {
    return ((struct ffxQueryDescFrameGenerationGetGPUMemoryUsage *)desc)->gpuMemoryUsageFrameGeneration;
}
static ffxReturnCode_t query_unreported_memory(const ffxQueryDescHeader *desc) {
    (void)desc; return FFX_API_RETURN_OK;
}
static const ffxAllocationCallbacks *context_allocator(const struct fg_context *context) {
    (void)context; return NULL;
}
ffxReturnCode_t ffxQuery(ffxContext *, ffxQueryDescHeader *);
static void debug_query(struct fg_context *context, uint64_t expected) {
    ffxContext handle = context;
    struct ffxQueryGetProviderVersion query = {0};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    assert(ffxQuery(&handle, &query.header) == FFX_API_RETURN_OK);
    assert(query.versionId == expected);
}
static ffxReturnCode_t native_query(ffxContext *original, ffxQueryDescHeader *desc) {
    assert(original == &contexts[0].original || original == &contexts[1].original);
    ++native_calls;
    ((struct ffxQueryGetProviderVersion *)desc)->versionId = 99;
    return FFX_API_RETURN_OK;
}
static ffxReturnCode_t native_retire(ffxContext *original, const ffxConfigureDescHeader *desc) {
    struct fg_context *context = original == &contexts[0].original ? &contexts[0] : &contexts[1];
    assert(desc->type == YAAGL_FSR3_CONFIGURE_RETIRE && context->mode == CONTEXT_METALFX);
    /* Destroy can synchronously emit a debug message that queries this same
     * context. The original-effect barrier must already have been released. */
    debug_query(context, METALFX_PROVIDER_ID);
    ++retirement_queries;
    return FFX_API_RETURN_OK;
}
static struct {
    ffxReturnCode_t (*query)(ffxContext *, ffxQueryDescHeader *);
    ffxReturnCode_t (*configure)(ffxContext *, const ffxConfigureDescHeader *);
} native = {native_query, native_retire};
''' + query + r'''
static void select_translation(struct fg_context *context) {
    ffxReturnCode_t result = FFX_API_RETURN_OK;
''' + retirement + r'''
    assert(result == FFX_API_RETURN_OK);
}
static void *delegated_debug_query(void *context) {
    debug_query(context, 99);
    return NULL;
}
int main(void) {
    (void)wait_for;
    (void)in_context_callback;
    (void)AcquireSRWLockExclusive;
    (void)ReleaseSRWLockExclusive;
    for (unsigned i = 0; i < 2; ++i) {
        assert(!pthread_rwlock_init(&contexts[i].configure_lock, NULL));
        assert(!pthread_rwlock_init(&contexts[i].original_lock, NULL));
        contexts[i].mode = CONTEXT_NATIVE;
        contexts[i].original = &contexts[i];
        contexts[i].original_source = TRUE;
        assert(!pthread_rwlock_wrlock(&contexts[i].configure_lock));
    }
    /* Same-context native warning, cross-context presenter query, and a query
     * delegated to another thread all encounter real exclusive config owners. */
    debug_query(&contexts[0], 99);
    debug_query(&contexts[1], 99);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, delegated_debug_query, &contexts[0]));
    assert(!pthread_join(worker, NULL));
    select_translation(&contexts[0]);
    debug_query(&contexts[1], 99);
    select_translation(&contexts[1]);
    debug_query(&contexts[0], METALFX_PROVIDER_ID);
    assert(native_calls == 4 && retirement_queries == 2);
    for (unsigned i = 0; i < 2; ++i) {
        assert(!pthread_rwlock_unlock(&contexts[i].configure_lock));
        assert(!pthread_rwlock_destroy(&contexts[i].configure_lock));
        assert(!pthread_rwlock_destroy(&contexts[i].original_lock));
    }
    puts("FG query: exclusive configure owners and retirement debug reentrancy passed");
}
''')

    def test_query_selection_retirement(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        query = section(source, "ffxReturnCode_t ffxQuery(", "ffxReturnCode_t ffxDispatch(")
        compile_and_run(r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#define __declspec(attribute)
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"
#define TRUE 1
#define FALSE 0
#define AUTOMATIC_PROVIDER_ID UINT64_C(1)
#define METALFX_PROVIDER_ID UINT64_C(2)
typedef int BOOL;
typedef int SRWLOCK;
enum context_mode { CONTEXT_NATIVE, MODE_PENDING, CONTEXT_METALFX, CONTEXT_SWAPCHAIN };
struct fg_context { SRWLOCK original_lock; enum context_mode mode; ffxContext original; };
static struct fg_context context;
static unsigned readers, mode_reads, native_calls, references;
static BOOL retire_requested, retired;
static const char automatic_provider_name[] = "automatic", metalfx_provider_name[] = "metalfx";
static void complete_retirement(void) {
    assert(!readers);
    retired = TRUE;
    context.mode = CONTEXT_METALFX;
    context.original = NULL;
}
static void AcquireSRWLockShared(SRWLOCK *lock) { assert(lock == &context.original_lock); ++readers; }
static void ReleaseSRWLockShared(SRWLOCK *lock) {
    assert(lock == &context.original_lock && readers == 1);
    --readers;
    if (retire_requested) complete_retirement();
}
static enum context_mode context_mode(const struct fg_context *value) {
    enum context_mode observed = value->mode;
    ++mode_reads;
    /* Schedule selection immediately after the first pending observation. A
     * shared lock must defer retirement until this query finishes routing. */
    if (retire_requested && mode_reads == 1 && !readers) complete_retirement();
    return observed;
}
static struct fg_context *acquire_context(ffxContext *handle) {
    assert(handle && *handle == &context); ++references; return &context;
}
static void release_context(struct fg_context *value) { assert(value == &context && references); --references; }
static BOOL valid_chain(const ffxQueryDescHeader *desc) { return desc != NULL; }
static BOOL have_native(void) { return TRUE; }
static ffxReturnCode_t query_versions(ffxQueryDescHeader *desc) { (void)desc; return FFX_API_RETURN_OK; }
static struct FfxApiEffectMemoryUsage *memory_query_output(ffxQueryDescHeader *desc) {
    return ((struct ffxQueryDescFrameGenerationGetGPUMemoryUsage *)desc)->gpuMemoryUsageFrameGeneration;
}
static ffxReturnCode_t query_unreported_memory(const ffxQueryDescHeader *desc) {
    (void)desc; return FFX_API_RETURN_OK;
}
static ffxReturnCode_t native_query(ffxContext *original, ffxQueryDescHeader *desc) {
    assert(original == &context.original && *original && !retired);
    assert(readers == 1);
    ++native_calls;
    memory_query_output(desc)->totalUsageInBytes = 4096;
    return FFX_API_RETURN_OK;
}
static struct { ffxReturnCode_t (*query)(ffxContext *, ffxQueryDescHeader *); } native = {native_query};
static void reset(enum context_mode mode) {
    memset(&context, 0, sizeof(context));
    context.mode = mode; context.original = &context;
    readers = mode_reads = native_calls = references = 0;
    retire_requested = retired = FALSE;
}
''' + query + r'''
int main(void) {
    ffxContext handle = &context;
    struct FfxApiEffectMemoryUsage usage;
    struct ffxQueryDescFrameGenerationGetGPUMemoryUsage memory = {0};
    struct ffxQueryGetProviderVersion version = {0};
    memory.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
    memory.gpuMemoryUsageFrameGeneration = &usage;
    reset(MODE_PENDING); retire_requested = TRUE;
    memset(&usage, 0xff, sizeof(usage));
    assert(ffxQuery(&handle, &memory.header) == FFX_API_RETURN_OK);
    assert(retired && mode_reads == 1 && !native_calls && !usage.totalUsageInBytes &&
        !usage.aliasableUsageInBytes && !readers && !references);
    reset(MODE_PENDING); retire_requested = TRUE;
    version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    assert(ffxQuery(&handle, &version.header) == FFX_API_RETURN_OK);
    assert(retired && mode_reads == 1 && version.versionId == AUTOMATIC_PROVIDER_ID &&
        version.versionName == automatic_provider_name && !readers && !references);
    assert(ffxQuery(&handle, &version.header) == FFX_API_RETURN_OK);
    assert(version.versionId == METALFX_PROVIDER_ID && version.versionName == metalfx_provider_name);
    for (unsigned swapchain = 0; swapchain < 2; ++swapchain) {
        reset(swapchain ? CONTEXT_SWAPCHAIN : CONTEXT_NATIVE);
        assert(ffxQuery(&handle, &memory.header) == FFX_API_RETURN_OK);
        assert(native_calls == 1 && mode_reads == 1 && usage.totalUsageInBytes == 4096 &&
            !readers && !references);
    }
    puts("FG query: one mode snapshot, original-effect exclusion and native routing passed");
}
''')

    def test_native_effect_retirement(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/fsr3-lifetime.cpp").read_text()
        owner = section(source, "struct RetiredContext {", "template<class T> T nativeFunction(")
        invoke = section(source, "template<class Operation>", "// This provider is permanently pinned")
        operations = section(source, "ffxReturnCode_t destroy(void*", "ffxReturnCode_t query(")
        compile_and_run(r'''
#define __declspec(attribute)
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <map>
#include "yaagl_fsr3_lifetime.h"
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/api/internal/ffx_api_helper.h"
#include "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/api/internal/ffx_error.h"
struct ffxProvider {};
struct InternalContextHeader { ffxProvider* provider; };
struct Provider {} retiredProxy, originalProxy;
static std::map<void*, uint64_t> allocations;
static bool refuse;
static unsigned destroyed, forwarded, debugCalls, gpuOwners;
static ffxReturnCode_t destroyResult;
static ffxMessageCallback debugMessage;
static uint32_t debugLevel;
static void* allocate(void*, uint64_t size) {
    if (refuse) return nullptr;
    auto* result = std::malloc(size);
    assert(result && allocations.emplace(result, size).second);
    return result;
}
static void deallocate(void*, void* pointer) {
    assert(allocations.erase(pointer) == 1);
    std::free(pointer);
}
struct Original {
    InternalContextHeader header;
    Allocator allocator;
};
struct SourceProvider {
    ffxReturnCode_t DestroyContext(ffxContext* handle, Allocator&) {
        auto* original = static_cast<Original*>(*handle);
        assert(original->header.provider == reinterpret_cast<ffxProvider*>(&originalProxy));
        Allocator creator = original->allocator;
        *handle = nullptr;
        gpuOwners = 0;
        ++destroyed;
        creator.destruct(original);
        return destroyResult;
    }
    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) {
        ++forwarded;
        return FFX_API_RETURN_OK;
    }
} sourceProvider;
static FfxErrorCode ffxFrameInterpolationSetGlobalDebugMessage(ffxMessageCallback message, uint32_t level) {
    ++debugCalls; debugMessage = message; debugLevel = level; return FFX_OK;
}
static void message(uint32_t, const wchar_t*) {}
''' + owner + invoke + operations + r'''
int main() {
    ffxAllocationCallbacks callbacks{nullptr, allocate, deallocate};
    for (auto result : {FFX_API_RETURN_OK, FFX_API_RETURN_ERROR_RUNTIME_ERROR}) {
        destroyResult = result;
        Allocator creator{&callbacks};
        auto* original = creator.construct<Original>();
        original->allocator = creator;
        original->header.provider = reinterpret_cast<ffxProvider*>(&originalProxy);
        ffxContext context = original;
        gpuOwners = 17;
        yaagl_fsr3_retire_desc request{};
        request.header.type = YAAGL_FSR3_CONFIGURE_RETIRE;
        request.allocation = &callbacks;
        request.message = message;
        request.debug_level = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_ERRORS;
        request.header.pNext = &request.header;
        assert(configure(nullptr, &context, &request.header) == FFX_API_RETURN_ERROR_PARAMETER);
        assert(context == original && gpuOwners == 17 && allocations.size() == 1);
        request.header.pNext = nullptr;
        refuse = true;
        assert(configure(nullptr, &context, &request.header) == FFX_API_RETURN_ERROR_MEMORY);
        assert(context == original && gpuOwners == 17 && allocations.size() == 1);
        refuse = false;
        const auto oldDestroyed = destroyed;
        assert(configure(nullptr, &context, &request.header) == result);
        assert(context != original && gpuOwners == 0 && destroyed == oldDestroyed + 1);
        assert(allocations.size() == 1 && allocations.begin()->second == sizeof(RetiredContext));
        auto* retired = static_cast<RetiredContext*>(context);
        assert(retired->message == message && retired->debugLevel == request.debug_level);
        assert(configure(nullptr, &context, &request.header) == FFX_API_RETURN_OK);
        assert(allocations.size() == 1 && destroyed == oldDestroyed + 1);
        ffxConfigureDescGlobalDebug1 debug{};
        debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
        debug.fpMessage = message;
        debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
        assert(configure(nullptr, &context, &debug.header) == FFX_API_RETURN_OK);
        assert(debugMessage == message && debugLevel == debug.debugLevel);
        assert(retired->message == message && retired->debugLevel == debug.debugLevel);
        ffxConfigureDescHeader unsupported{};
        assert(configure(nullptr, &context, &unsupported) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);
        const ffxAllocationCallbacks* unused = nullptr;
        assert(destroy(nullptr, &context, &unused) == FFX_API_RETURN_OK);
        assert(!context && allocations.empty() && destroyed == oldDestroyed + 1);
    }
    assert(debugCalls == 2 && forwarded == 0);
}
''', cxx=True, flags=("-fms-extensions",))

    def test_native_swapchain_failed_create(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        sdk = ROOT / "d3dmetal-sidecar/third-party/fidelityfx/Kits/FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
        descriptor_types = "\n".join(line for line in sdk.read_text().splitlines()
                                   if line.startswith("#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_")
                                   and any(name in line.split()[1] for name in ("WRAP_", "NEW_", "FOR_HWND_")))
        image = section(source, "static BOOL native_image_matches(", "static FfxApiPresentCallbackFunc native_default_present(")
        identity = section(source, "static const BYTE *native_swapchain_create_base(", "static BOOL CALLBACK initialize_native(")
        create = section(source, "struct native_swapchain_create\n", "static void *allocate_memory(")
        compile_and_run(NATIVE_CREATE + descriptor_types + "\n" + image + identity + create + NATIVE_CREATE_MAIN)

    def test_selected_metalfx_configuration(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        declarations = section(source, "enum context_mode\n", "static SRWLOCK contexts_lock")
        snapshots = section(source, "static void release_resource(", "static struct fg_context *acquire_context(")
        initialize = section(source, "static void initialize_packet(", "static ffxReturnCode_t bridge_call(")
        translation = section(source, "static ffxReturnCode_t configure_translation(", "static ffxReturnCode_t destroy_translation(")
        allocation = section(source, "static void *allocate_memory(", "static BOOL matching_allocator(")
        claims = section(source, "static BOOL claim_swapchain(", "struct normalized_dispatch\n")
        reclaim = section(source, "static void reclaim_native_bindings(", "static ffxReturnCode_t compose_present(")
        native = section(source, "static ffxReturnCode_t configure_native_callbacks(", "static void release_swapchain(")
        select = section(source, "static ffxReturnCode_t configure_frame_generation(", "static ffxReturnCode_t validate_public_dispatch(")
        configure = section(source, "static void build_swapchain_config(", "static void free_context_storage(")
        compile_and_run(SNAPSHOT + CONFIGURE + declarations + allocation + snapshots
                        + CONFIGURE_BOUNDARIES + initialize + translation + claims
                        + reclaim + native + select + configure + CONFIGURE_MAIN)

    def test_native_binding_installation(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        binding = section(source, "struct callback_binding\n", "struct callback_scope\n")
        matches = section(source, "static BOOL binding_matches(", "struct frame_config_snapshot\n")
        reclaim = section(source, "static void reclaim_native_bindings(", "static ffxReturnCode_t compose_present(")
        configure = section(source, "static ffxReturnCode_t configure_native_callbacks(", "static void release_swapchain(")
        compile_and_run(BINDINGS + binding + matches + BINDINGS_NATIVE + reclaim + configure + BINDINGS_MAIN)

    def test_present_callback_identity(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        initialize = section(source, "static void initialize_packet(", "static ffxReturnCode_t bridge_call(")
        compose = section(source, "static ffxReturnCode_t compose_present(", "static ffxReturnCode_t native_present_callback(")
        compile_and_run(PRESENT_CALLBACK + initialize + compose + PRESENT_CALLBACK_MAIN)

    def test_sr_dispatch_device_validation(self):
        source = (ROOT / "d3dmetal-sidecar/fsr-translator.mm").read_text()
        ownership = section(source, "struct ComGuid {", "struct State {")
        command = section(source, "    auto commandDevice = deviceOwner(commandList, true);",
                          "    const bool newGeneration =")
        resource = section(source, "        auto resourceDevice = deviceOwner(resources[i], true);",
                           "        const auto access = i == 3")
        fixture = section(COM_MAIN, "struct Object {", "int main()")
        compile_and_run(COM + ownership + '''
using TestGuid = ComGuid;
using TestLuid = AdapterLuid;
''' + fixture + '''
constexpr unsigned kParameter = 6, kOk = 0;
struct DispatchState {
    AdapterLuid adapter{73, -12};
    std::shared_ptr<void> executionDevice;
};
static unsigned validate(DispatchState* state, void* commandList, void* input) {
''' + command + '''
    void* resources[]{input};
    unsigned i = 0;
''' + resource + '''
    return kOk;
}
int main() {
    void* table[44]{};
    table[0] = reinterpret_cast<void*>(query);
    table[2] = reinterpret_cast<void*>(release);
    table[7] = reinterpret_cast<void*>(get);
    table[43] = reinterpret_cast<void*>(luid);
    device.table = table;
    Object command{table}, resource{table}, other{table};
    DispatchState state;
    assert(validate(&state, &command, &resource) == kOk);
    assert(state.executionDevice.get() == &device);
    assert(device.luids == 1 && device.references == 2 && device.releases == 1);
    assert(command.gets == 1 && resource.gets == 1);
    // Exercise the path where commandDevice is not moved into persistent state.
    assert(validate(&state, &command, &resource) == kOk);
    assert(device.luids == 2 && device.references == 2 && device.releases == 3);
    resource.returned_device = &other;
    assert(validate(&state, &command, &resource) == kOk);
    assert(other.luids == 1 && other.references == 1 && other.releases == 1);
    other.adapter_low = 74;
    assert(validate(&state, &command, &resource) == kParameter);
    assert(other.luids == 2 && other.references == 1 && other.releases == 2);
    other.adapter_low = 73;
    other.bad_luid = true;
    assert(validate(&state, &command, &resource) == kParameter);
    assert(other.luids == 3 && other.references == 1 && other.releases == 3);
    resource.query_result = -1;
    assert(validate(&state, &command, &resource) == kParameter);
    resource.query_result = 0;
    resource.null_result = true;
    assert(validate(&state, &command, &resource) == kParameter);
    assert(other.luids == 3 && other.references == 1 && other.releases == 3);
    unsigned resourceGets = resource.gets;
    command.query_result = -1;
    assert(validate(&state, &command, &resource) == kParameter);
    command.query_result = 0;
    device.adapter_low = 74;
    assert(validate(&state, &command, &resource) == kParameter);
    assert(resource.gets == resourceGets && device.references == 2);
    state.executionDevice.reset();
    assert(device.references == 1);
}
''', cxx=True)

    def test_frame_configuration_snapshots(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        compile_and_run(snapshot_fixture(source) + SNAPSHOT_MAIN)

    def test_scoped_com_ownership(self):
        for fg in (False, True):
            with self.subTest(framegeneration=fg):
                name = "fsr-framegeneration.mm" if fg else "fsr-translator.mm"
                source = (ROOT / "d3dmetal-sidecar" / name).read_text()
                if fg:
                    body = section(source, "struct Guid {", "struct Command {")
                    aliases = '''
using TestGuid = Guid;
using TestLuid = Luid;
#define testOwner owner
#define testLuid getLuid
#define testMatches matches
'''
                else:
                    body = section(source, "struct ComGuid {", "struct State {")
                    aliases = '''
using TestGuid = ComGuid;
using TestLuid = AdapterLuid;
#define testOwner deviceOwner
#define testLuid adapterLuid
static bool testMatches(void* object, bool child, const TestLuid& expected)
{
    auto device = deviceOwner(object, child);
    TestLuid value{};
    return device && adapterLuid(device.get(), value) && sameAdapter(value, expected);
}
'''
                compile_and_run(COM + body + aliases + COM_MAIN, cxx=True)

    def test_hud_configuration_retention(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        resources = section(source, "static void release_resource(", "static ffxReturnCode_t snapshot_frame_config(")
        store = section(source, "static void store_native_config(", "static struct fg_context *acquire_context(")
        compile_and_run(HUD + resources + store + HUD_MAIN)

    def test_loader_publication(self):
        for fg in (False, True):
            with self.subTest(framegeneration=fg):
                name = "amd_fidelityfx_framegeneration_dx12" if fg else "amd_fidelityfx_upscaler_dx12"
                source = (ROOT / "dlls" / name / "unixlib.c").read_text()
                prefix = ('#define FG 1\n' if fg else '')
                prefix += '#define API_SYMBOL "' + ("yaagl_fsr_fg_api" if fg else "yaagl_fsr_api") + '"\n'
                prefix += '#define API_CALL ' + ("fsr_fg_api" if fg else "fsr_api") + '\n'
                packet = "yaagl_fsr_fg_packet_header" if fg else "yaagl_fsr_packet_header"
                body = section(source, "typedef uint32_t (*", "const unixlib_entry_t")
                compile_and_run(prefix + LOADER + body + '\ntypedef struct ' + packet + ' Packet;\n' + LOADER_MAIN)

    def test_destroy_wakeup(self):
        source = (ROOT / "dlls/amd_fidelityfx_framegeneration_dx12/main.c").read_text()
        body = section(source, "static void release_context(", "static void report_validation(")
        compile_and_run(WAKE + body + WAKE_MAIN)


if __name__ == "__main__":
    unittest.main()
