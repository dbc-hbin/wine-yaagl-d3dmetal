//! Completion-driven retirement of recorded FSR executions.
//!
//! Each recorded owner keeps a store of execution slots. A slot is registered
//! under the native command buffer that will run it; the GPU completion hook
//! retires every slot of that buffer. The lease itself is an opaque C++ object
//! released through callbacks.
//!
//! Ownership rules enforced here rather than by comments:
//! - A slot is retired at most once (`retired` swap), so its lease is released
//!   exactly once whether completion, owner teardown or both reach it.
//! - Pending registrations hold only `Weak` references: a retired or destroyed
//!   owner never stays alive because a command buffer has not completed.
//! - Lease callbacks and the final slot drop never run while the pending or
//!   store mutex is held; both are collected first and released after unlock.

use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, Ordering};
use std::mem::ManuallyDrop;
use std::sync::{Arc, LazyLock, Mutex, MutexGuard, Weak};

#[repr(C)]
pub struct LeaseCallbacks {
    context: *mut c_void,
    /// Releases the lease's GPU resources. Called at most once.
    retire: unsafe extern "C" fn(*mut c_void),
    /// Frees `context` after the last reference to the slot is gone.
    destroy: unsafe extern "C" fn(*mut c_void),
}

pub struct Slot {
    callbacks: LeaseCallbacks,
    retired: AtomicBool,
    buffer: usize,
    store: Weak<Store>,
}

// SAFETY: `context` is an opaque C++ lease box whose callbacks synchronize
// their own state; this side only passes it back.
unsafe impl Send for Slot {}
unsafe impl Sync for Slot {}

impl Slot {
    fn retire(&self) {
        if !self.retired.swap(true, Ordering::AcqRel) {
            // SAFETY: the context is live until `destroy`, which runs in `drop`.
            unsafe { (self.callbacks.retire)(self.callbacks.context) };
        }
    }
}

impl Drop for Slot {
    fn drop(&mut self) {
        // SAFETY: last reference; no callback can run on this context again.
        unsafe { (self.callbacks.destroy)(self.callbacks.context) };
    }
}

pub struct Store {
    slots: Mutex<Vec<Arc<Slot>>>,
}

impl Store {
    fn remove(&self, slot: &Slot) -> Option<Arc<Slot>> {
        let mut slots = lock(&self.slots);
        let index = slots.iter().position(|value| std::ptr::eq(Arc::as_ptr(value), slot))?;
        Some(slots.swap_remove(index))
    }
}

type Pending = HashMap<usize, Vec<Weak<Slot>>>;

static PENDING: LazyLock<Mutex<Pending>> = LazyLock::new(|| Mutex::new(HashMap::new()));
static NONEMPTY: AtomicBool = AtomicBool::new(false);

// Panics abort at the C ABI boundary, so these mutexes are never poisoned.
fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap()
}

fn unregister(pending: &mut Pending, slot: &Slot) {
    if let Some(list) = pending.get_mut(&slot.buffer) {
        list.retain(|weak| weak.upgrade().is_some_and(|value| !std::ptr::eq(Arc::as_ptr(&value), slot)));
        if list.is_empty() {
            pending.remove(&slot.buffer);
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yaagl_transport_store_create() -> *const Store {
    Arc::into_raw(Arc::new(Store { slots: Mutex::new(Vec::new()) }))
}

/// Owner teardown: unregister every slot still awaiting completion, then drop
/// the store. Unsubmitted or partially encoded work keeps its lease until here.
///
/// # Safety
/// `store` came from `yaagl_transport_store_create` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_transport_store_close(store: *const Store) {
    let store = unsafe { Arc::from_raw(store) };
    let slots = std::mem::take(&mut *lock(&store.slots));
    {
        let mut pending = lock(&PENDING);
        for slot in &slots {
            unregister(&mut pending, slot);
        }
        NONEMPTY.store(!pending.is_empty(), Ordering::Release);
    }
    // Lease destructors return Metal resources to pools: never under a lock.
    drop(slots);
}

/// Registers a slot for `buffer` before any GPU work is appended. Returns a
/// strong reference for the encoding caller; release it when encoding ends.
///
/// # Safety
/// `store` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_transport_reserve(
    store: *const Store,
    buffer: *mut c_void,
    callbacks: LeaseCallbacks,
) -> *const Slot {
    // SAFETY: `store` is a live `Arc` allocation owned by the C++ owner; the
    // ManuallyDrop view borrows it without changing its strong count.
    let owner = ManuallyDrop::new(unsafe { Arc::from_raw(store) });
    let slot = Arc::new(Slot {
        callbacks,
        retired: AtomicBool::new(false),
        buffer: buffer as usize,
        store: Arc::downgrade(&owner),
    });
    lock(&owner.slots).push(Arc::clone(&slot));
    {
        let mut pending = lock(&PENDING);
        pending.entry(buffer as usize).or_default().push(Arc::downgrade(&slot));
        NONEMPTY.store(true, Ordering::Release);
    }
    Arc::into_raw(slot)
}

/// # Safety
/// `slot` came from `yaagl_transport_reserve` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_transport_slot_release(slot: *const Slot) {
    drop(unsafe { Arc::from_raw(slot) });
}

/// Lock-free check for the completion hook's common empty case.
#[unsafe(no_mangle)]
pub extern "C" fn yaagl_transport_has_pending() -> bool {
    NONEMPTY.load(Ordering::Acquire)
}

/// GPU completion for `buffer`: retire every registered slot, then release
/// them from their owners. Runs before the native command buffer is reused.
#[unsafe(no_mangle)]
pub extern "C" fn yaagl_transport_retire_buffer(buffer: *mut c_void) {
    let completed = {
        let mut pending = lock(&PENDING);
        let Some(list) = pending.remove(&(buffer as usize)) else { return };
        NONEMPTY.store(!pending.is_empty(), Ordering::Release);
        list
    };
    let mut released = Vec::with_capacity(completed.len());
    for slot in completed.iter().filter_map(Weak::upgrade) {
        slot.retire();
        if let Some(owner) = slot.store.upgrade() {
            released.extend(owner.remove(&slot));
        }
        released.push(slot);
    }
    // Final drops run their destroy callbacks here, after every lock is released.
    drop(released);
}
