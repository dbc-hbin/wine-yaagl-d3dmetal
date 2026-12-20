//! Single-flight owner of one native graphics PSO's dynamic pipeline variants.
//! No compilation runs under the state mutex. Native destruction stops
//! admission and drains this owner before freeing the PSO.

use std::collections::BTreeMap;
use std::ffi::c_void;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicPtr, AtomicU32, AtomicU64, AtomicUsize, Ordering, fence};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};

#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub struct Key {
    flags: u32,
    formats: u64,
}

#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Status {
    Pending,
    Ready,
    Failed,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Outcome {
    status: Status,
    /// Borrowed from the native cache, never retained here.
    pipeline: *mut c_void,
}

impl Outcome {
    const PENDING: Self = Self { status: Status::Pending, pipeline: ptr::null_mut() };
    const FAILED: Self = Self { status: Status::Failed, pipeline: ptr::null_mut() };
}

/// The C++ owner that compiles a variant and schedules queued jobs.
#[repr(C)]
pub struct Callbacks {
    context: *mut c_void,
    compile: unsafe extern "C" fn(*mut c_void, Key) -> *mut c_void,
    /// Receives ownership of `job`; release it with `yaagl_async_job_release`.
    enqueue: unsafe extern "C" fn(*mut c_void, *mut Job),
}

/// One completed variant readable without the state mutex. Ready is terminal,
/// so the slot only ever names a variant whose outcome can no longer change.
/// Writers are serialized by the registry mutex; readers retry on a torn
/// sequence instead of observing a mixed key/pipeline pair.
struct ReadySlot {
    sequence: AtomicU64,
    flags: AtomicU32,
    formats: AtomicU64,
    /// Null until the first variant completes.
    pipeline: AtomicPtr<c_void>,
}

impl ReadySlot {
    /// Call with the registry mutex held.
    fn publish(&self, key: Key, pipeline: *mut c_void) {
        let sequence = self.sequence.load(Ordering::Relaxed);
        self.sequence.store(sequence + 1, Ordering::Relaxed);
        fence(Ordering::Release);
        self.flags.store(key.flags, Ordering::Relaxed);
        self.formats.store(key.formats, Ordering::Relaxed);
        self.pipeline.store(pipeline, Ordering::Relaxed);
        self.sequence.store(sequence + 2, Ordering::Release);
    }

    fn read(&self, key: Key) -> Option<*mut c_void> {
        let before = self.sequence.load(Ordering::Acquire);
        if before & 1 != 0 {
            return None;
        }
        let flags = self.flags.load(Ordering::Relaxed);
        let formats = self.formats.load(Ordering::Relaxed);
        let pipeline = self.pipeline.load(Ordering::Relaxed);
        fence(Ordering::Acquire);
        let consistent = self.sequence.load(Ordering::Relaxed) == before;
        (consistent && !pipeline.is_null() && flags == key.flags && formats == key.formats).then_some(pipeline)
    }
}

struct Entry {
    outcome: Outcome,
    claimed: Arc<AtomicBool>,
}

struct Registry {
    results: BTreeMap<Key, Entry>,
    /// The C++ owner is gone. A retained job must not reach its callbacks.
    closed: bool,
}

struct Inner {
    callbacks: Callbacks,
    registry: Mutex<Registry>,
    completed: Condvar,
    /// Written only under the registry mutex; read lock-free by fast paths.
    stopped: AtomicBool,
    active: AtomicUsize,
    revision: AtomicU64,
    published: AtomicU64,
    ready: ReadySlot,
}

// SAFETY: `pipeline` pointers are opaque native handles that are only passed
// back to C++. `callbacks.context` is used only while the C++ owner exists:
// `closed` is set under the registry mutex before that owner is destroyed.
unsafe impl Send for Inner {}
unsafe impl Sync for Inner {}

impl Inner {
    fn lock(&self) -> MutexGuard<'_, Registry> {
        // Panics abort at the C ABI boundary, so the mutex is never poisoned.
        self.registry.lock().unwrap()
    }

    fn ready_revision(&self, key: Key, pipeline: Option<&mut *mut c_void>) -> u64 {
        // Keep one exact completed key on the owner. Other keys use the
        // tree, never a traversal proportional to the owner's variant count.
        let revision = self.published.load(Ordering::Acquire);
        if revision == 0 {
            return 0;
        }
        if let Some(ready) = self.ready.read(key) {
            if self.published.load(Ordering::Acquire) != revision {
                return 0;
            }
            if let Some(out) = pipeline {
                *out = ready;
            }
            return revision;
        }
        let registry = self.lock();
        if self.stopped.load(Ordering::Relaxed) || self.active.load(Ordering::Relaxed) != 0 {
            return 0;
        }
        let Some(entry) = registry.results.get(&key) else { return 0 };
        if entry.outcome.status != Status::Ready {
            return 0;
        }
        self.ready.publish(key, entry.outcome.pipeline);
        if let Some(out) = pipeline {
            *out = entry.outcome.pipeline;
        }
        self.revision.load(Ordering::Relaxed)
    }

    fn matches_revision(&self, revision: u64) -> bool {
        revision != 0 && self.revision.load(Ordering::Acquire) == revision
    }

    fn request(self: &Arc<Self>, key: Key, asynchronous: bool) -> Outcome {
        // A Ready variant has no admission side effects. While other variants
        // compile, its draws must not serialize on the registry mutex.
        if let Some(pipeline) = self.ready.read(key)
            && !self.stopped.load(Ordering::Acquire)
        {
            return Outcome { status: Status::Ready, pipeline };
        }
        let mut registry = self.lock();
        if self.stopped.load(Ordering::Relaxed) {
            return Outcome::FAILED;
        }
        let inserted = !registry.results.contains_key(&key);
        if inserted {
            registry.results.insert(key, Entry {
                outcome: Outcome::PENDING,
                claimed: Arc::new(AtomicBool::new(false)),
            });
            // Invalidate cached readiness before any new owner work can run,
            // including a variant that can publish owner-wide native failure.
            self.published.store(0, Ordering::Release);
            self.revision.fetch_add(1, Ordering::Release);
            self.active.fetch_add(1, Ordering::Relaxed);
            self.completed.notify_all();
        }
        let entry = &registry.results[&key];
        match entry.outcome.status {
            Status::Ready => {
                self.ready.publish(key, entry.outcome.pipeline);
                return entry.outcome;
            }
            Status::Failed => return entry.outcome,
            Status::Pending => {}
        }
        if asynchronous {
            if !inserted {
                return entry.outcome;
            }
            let job = Box::new(Job { owner: Arc::clone(self), key, claimed: Arc::clone(&entry.claimed) });
            drop(registry);
            // SAFETY: the C++ owner is alive for the duration of this call.
            unsafe { (self.callbacks.enqueue)(self.callbacks.context, Box::into_raw(job)) };
            // A very fast compiler may already have completed. The next draw
            // observes it; this draw is allowed to be skipped without waiting.
            return Outcome::PENDING;
        }
        if !entry.claimed.swap(true, Ordering::Relaxed) {
            drop(registry);
            self.complete(key);
            registry = self.lock();
        }
        let registry = self
            .completed
            .wait_while(registry, |registry| registry.results[&key].outcome.status == Status::Pending)
            .unwrap();
        registry.results[&key].outcome
    }

    fn stop(&self) {
        let _registry = self.lock();
        self.stopped.store(true, Ordering::Release);
        self.published.store(0, Ordering::Release);
        self.revision.fetch_add(1, Ordering::Release);
    }

    fn wait(&self) {
        let mut registry = self.lock();
        while self.active.load(Ordering::Relaxed) != 0 {
            // Drain every owner variant, but claim only the one being executed.
            // Workers remain free to compile the other queued variants.
            let claimed = registry.results.iter().find_map(|(key, entry)| {
                (entry.outcome.status == Status::Pending && !entry.claimed.swap(true, Ordering::Relaxed))
                    .then_some(*key)
            });
            let Some(key) = claimed else {
                registry = self.completed.wait(registry).unwrap();
                continue;
            };
            drop(registry);
            self.complete(key);
            registry = self.lock();
        }
    }

    fn complete(&self, key: Key) {
        // SAFETY: the caller won this variant's claim while the C++ owner is
        // alive; native retirement drains every claim before destroying it.
        let pipeline = unsafe { (self.callbacks.compile)(self.callbacks.context, key) };
        let mut registry = self.lock();
        let entry = registry.results.get_mut(&key).expect("claimed variant is registered");
        if pipeline.is_null() {
            entry.outcome = Outcome::FAILED;
        } else {
            entry.outcome = Outcome { status: Status::Ready, pipeline };
            self.ready.publish(key, pipeline);
        }
        if self.active.fetch_sub(1, Ordering::Relaxed) == 1 && !self.stopped.load(Ordering::Relaxed) {
            self.published.store(self.revision.load(Ordering::Relaxed), Ordering::Release);
        }
        self.completed.notify_all();
    }
}

/// One queued compilation. Copies of the scheduler callback may run it more
/// than once; only the first to win the variant's claim compiles.
pub struct Job {
    owner: Arc<Inner>,
    key: Key,
    claimed: Arc<AtomicBool>,
}

/// The C++ owner's handle. Dropping it closes the shared state for late jobs.
pub struct State(Arc<Inner>);

impl Drop for State {
    fn drop(&mut self) {
        self.0.lock().closed = true;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yaagl_async_state_create(callbacks: Callbacks) -> *mut State {
    Box::into_raw(Box::new(State(Arc::new(Inner {
        callbacks,
        registry: Mutex::new(Registry { results: BTreeMap::new(), closed: false }),
        completed: Condvar::new(),
        stopped: AtomicBool::new(false),
        active: AtomicUsize::new(0),
        revision: AtomicU64::new(1),
        published: AtomicU64::new(0),
        ready: ReadySlot {
            sequence: AtomicU64::new(0),
            flags: AtomicU32::new(0),
            formats: AtomicU64::new(0),
            pipeline: AtomicPtr::new(ptr::null_mut()),
        },
    }))))
}

/// # Safety
/// `state` came from `yaagl_async_state_create` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_destroy(state: *mut State) {
    drop(unsafe { Box::from_raw(state) });
}

/// # Safety
/// `state` is live; `pipeline` is null or writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_ready_revision(
    state: *const State,
    key: Key,
    pipeline: *mut *mut c_void,
) -> u64 {
    unsafe { (*state).0.ready_revision(key, pipeline.as_mut()) }
}

/// # Safety
/// `state` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_matches_revision(state: *const State, revision: u64) -> bool {
    unsafe { (*state).0.matches_revision(revision) }
}

/// # Safety
/// `state` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_request(state: *const State, key: Key, asynchronous: bool) -> Outcome {
    unsafe { (*state).0.request(key, asynchronous) }
}

/// # Safety
/// `state` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_stop(state: *const State) {
    unsafe { (*state).0.stop() }
}

/// # Safety
/// `state` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_state_wait(state: *const State) {
    unsafe { (*state).0.wait() }
}

/// # Safety
/// `job` came from an enqueue callback and has not been released.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_job_run(job: *const Job) {
    let job = unsafe { &*job };
    // A synchronous consumer may have completed this job and closed the owner
    // before the scheduler delivers it. Only a won claim reaches the owner.
    if job.claimed.swap(true, Ordering::Relaxed) || job.owner.lock().closed {
        return;
    }
    job.owner.complete(job.key);
}

/// # Safety
/// `job` came from an enqueue callback and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_async_job_release(job: *mut Job) {
    drop(unsafe { Box::from_raw(job) });
}
