#pragma once
/* C ABI of the Rust sidecar state crate (d3dmetal-sidecar/state/src). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct yaagl_async_key { uint32_t flags; uint64_t formats; } yaagl_async_key;
typedef enum yaagl_async_status {
    YAAGL_ASYNC_PENDING, YAAGL_ASYNC_READY, YAAGL_ASYNC_FAILED,
} yaagl_async_status;
typedef struct yaagl_async_outcome { yaagl_async_status status; void* pipeline; } yaagl_async_outcome;
typedef struct yaagl_async_state yaagl_async_state;
typedef struct yaagl_async_job yaagl_async_job;
typedef struct yaagl_async_callbacks {
    void* context;
    void* (*compile)(void* context, yaagl_async_key key);
    /* Takes ownership of job; release it once with yaagl_async_job_release. */
    void (*enqueue)(void* context, yaagl_async_job* job);
} yaagl_async_callbacks;

yaagl_async_state* yaagl_async_state_create(yaagl_async_callbacks callbacks);
void yaagl_async_state_destroy(yaagl_async_state* state);
uint64_t yaagl_async_state_ready_revision(const yaagl_async_state* state, yaagl_async_key key, void** pipeline);
bool yaagl_async_state_matches_revision(const yaagl_async_state* state, uint64_t revision);
yaagl_async_outcome yaagl_async_state_request(const yaagl_async_state* state, yaagl_async_key key, bool asynchronous);
void yaagl_async_state_stop(const yaagl_async_state* state);
void yaagl_async_state_wait(const yaagl_async_state* state);
void yaagl_async_job_run(const yaagl_async_job* job);
void yaagl_async_job_release(yaagl_async_job* job);

typedef struct yaagl_latency yaagl_latency;
typedef struct yaagl_latency_present yaagl_latency_present;
typedef struct yaagl_latency_snapshot {
    bool active;
    size_t pending;
    size_t reservations;
    size_t waiters;
    size_t chains;
    bool sleepCalled;
    uint32_t sleepIntervalUs;
} yaagl_latency_snapshot;

yaagl_latency* yaagl_latency_create(bool force);
void yaagl_latency_destroy(yaagl_latency* limiter);
void yaagl_latency_configure(const yaagl_latency* limiter, void* device, bool enabled);
bool yaagl_latency_enabled(const yaagl_latency* limiter, void* device);
bool yaagl_latency_sleep(const yaagl_latency* limiter, void* device);
void yaagl_latency_exclude(const yaagl_latency* limiter, void* device);
void yaagl_latency_test_present(const yaagl_latency* limiter, void* device);
yaagl_latency_present* yaagl_latency_begin(const yaagl_latency* limiter, void* device, void* swapchain, bool closes_frame);
void yaagl_latency_finish(const yaagl_latency* limiter, const yaagl_latency_present* token, bool advanced, bool allow_wait);
void yaagl_latency_token_release(yaagl_latency_present* token);
void yaagl_latency_complete(const yaagl_latency* limiter, void* swapchain);
void yaagl_latency_retire(const yaagl_latency* limiter, void* swapchain);
void yaagl_latency_destroy_device(const yaagl_latency* limiter, void* device);
yaagl_latency_snapshot yaagl_latency_read_snapshot(const yaagl_latency* limiter, void* device);
bool yaagl_latency_wait_for_waiters(const yaagl_latency* limiter, void* device, size_t count, uint64_t timeout_ms);

/* Completion-driven retirement of recorded FSR executions (state/src/transport.rs). */
typedef struct yaagl_transport_store yaagl_transport_store;
typedef struct yaagl_transport_slot yaagl_transport_slot;
typedef struct yaagl_transport_lease_callbacks {
    void* context;
    /* Releases the lease's GPU resources; called at most once. */
    void (*retire)(void* context);
    /* Frees context after the last slot reference is gone. */
    void (*destroy)(void* context);
} yaagl_transport_lease_callbacks;

const yaagl_transport_store* yaagl_transport_store_create(void);
void yaagl_transport_store_close(const yaagl_transport_store* store);
const yaagl_transport_slot* yaagl_transport_reserve(const yaagl_transport_store* store, void* buffer,
                                                   yaagl_transport_lease_callbacks callbacks);
void yaagl_transport_slot_release(const yaagl_transport_slot* slot);
bool yaagl_transport_has_pending(void);
void yaagl_transport_retire_buffer(void* buffer);

/* Single-item epoch recycling slots for FG scratch/textures (state/src/pool.rs).
 * Items are opaque owned allocations; every call that removes one returns it. */
typedef struct yaagl_pool_slot yaagl_pool_slot;
typedef struct yaagl_pool_taken { void* item; uint64_t epoch; } yaagl_pool_taken;

yaagl_pool_slot* yaagl_pool_create(void);
void* yaagl_pool_destroy(yaagl_pool_slot* slot);
yaagl_pool_taken yaagl_pool_take(const yaagl_pool_slot* slot);
uint64_t yaagl_pool_epoch(const yaagl_pool_slot* slot);
bool yaagl_pool_offer(const yaagl_pool_slot* slot, uint64_t epoch, void* item);
void* yaagl_pool_clear(const yaagl_pool_slot* slot);
void* yaagl_pool_peek(const yaagl_pool_slot* slot);

#ifdef __cplusplus
}
#endif
