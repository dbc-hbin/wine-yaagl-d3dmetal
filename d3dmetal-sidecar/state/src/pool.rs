//! Single-item recycling slots for frame-generation scratch and textures.
//!
//! A slot holds at most one retired allocation. Every acquisition records the
//! slot epoch; `clear` advances it on OFF/DESTROY, and a retirement is
//! accepted only when its epoch is still current and the slot is empty. Items
//! are opaque C++ allocations: this module never frees them. Every operation
//! that removes an item returns it, so the caller releases it after the slot
//! mutex is gone. That makes "never release Metal objects under the slot lock"
//! a property of the API instead of a comment.

use std::ffi::c_void;
use std::ptr;
use std::sync::{Mutex, MutexGuard};

struct Inner {
    epoch: u64,
    idle: *mut c_void,
}

pub struct Slot(Mutex<Inner>);

// SAFETY: `idle` is an opaque owned allocation that is only moved between the
// slot and its caller under the mutex; it is never dereferenced here.
unsafe impl Send for Slot {}
unsafe impl Sync for Slot {}

#[repr(C)]
pub struct Taken {
    item: *mut c_void,
    epoch: u64,
}

impl Slot {
    fn lock(&self) -> MutexGuard<'_, Inner> {
        // Panics abort at the C ABI boundary, so the mutex is never poisoned.
        self.0.lock().unwrap()
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yaagl_pool_create() -> *mut Slot {
    Box::into_raw(Box::new(Slot(Mutex::new(Inner { epoch: 0, idle: ptr::null_mut() }))))
}

/// Returns the remaining idle item, which the caller must release.
///
/// # Safety
/// `slot` came from `yaagl_pool_create` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_destroy(slot: *mut Slot) -> *mut c_void {
    let slot = unsafe { Box::from_raw(slot) };
    slot.0.into_inner().unwrap().idle
}

/// Moves out the idle item (possibly null) with the epoch it must be returned under.
///
/// # Safety
/// `slot` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_take(slot: *const Slot) -> Taken {
    let mut inner = unsafe { (*slot).lock() };
    Taken { item: std::mem::replace(&mut inner.idle, ptr::null_mut()), epoch: inner.epoch }
}

/// # Safety
/// `slot` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_epoch(slot: *const Slot) -> u64 {
    unsafe { (*slot).lock().epoch }
}

/// Offers a retired item acquired under `epoch`. Returns true when the slot
/// took ownership; otherwise the caller still owns and must release `item`.
///
/// # Safety
/// `slot` is live; `item` is non-null and owned by the caller.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_offer(slot: *const Slot, epoch: u64, item: *mut c_void) -> bool {
    let mut inner = unsafe { (*slot).lock() };
    let accepted = inner.epoch == epoch && inner.idle.is_null();
    if accepted {
        inner.idle = item;
    }
    accepted
}

/// Invalidates every outstanding acquisition. Returns the previous idle item,
/// which the caller must release.
///
/// # Safety
/// `slot` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_clear(slot: *const Slot) -> *mut c_void {
    let mut inner = unsafe { (*slot).lock() };
    inner.epoch += 1;
    std::mem::replace(&mut inner.idle, ptr::null_mut())
}

/// Borrows the idle item for diagnostics. Valid only while no other thread
/// can take, clear or destroy the slot.
///
/// # Safety
/// `slot` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_pool_peek(slot: *const Slot) -> *mut c_void {
    unsafe { (*slot).lock().idle }
}
