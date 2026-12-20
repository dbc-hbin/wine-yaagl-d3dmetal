//! Present admission for one swapchain per device. The native owner must
//! retire a chain only after its completion callbacks drain. A non-advancing
//! Present must not produce its own completion callback. Callbacks for other
//! Presents can race with begin/finish and can arrive out of order.
//!
//! Capacity is two simulation frames. A frame closes at its real Present, or
//! at its generated Present when frame generation presents only generated
//! frames; an interpolated Present before the real one is GPU work of the same
//! frame. Within that cap, a requested Sleep paces input admission with the
//! LatencyFleX controller (`latencyflex.rs`), fed by frame-closing completions.
//!
//! An ambiguous observation suspends pacing until every Present begun before
//! it, plus two more, has retired. A cause that repeats every frame keeps
//! moving that boundary, so pacing stays suspended while it persists.
//!
//! All state lives in one `Registry` behind one mutex, and the condition
//! variable waits on that same mutex. Every mutation therefore needs
//! `&mut Registry`, so a change cannot be made without the guard that waiters
//! evaluate their predicates under.
//!
//! Devices and chains are named by generation ids that are never reused.
//! A token whose chain was retired, or whose device was destroyed, finds no
//! entry; that replaces the previous shared `alive` flags.

use std::collections::{HashMap, VecDeque};
use std::ffi::c_void;
use std::hash::{BuildHasherDefault, Hasher};
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Condvar, Mutex, MutexGuard, OnceLock};
use std::time::{Duration, Instant};

use crate::latencyflex::LatencyFlex;

type Id = u64;

/// Keys are native addresses or never-reused ids, not attacker-chosen input,
/// so a multiplicative hash replaces the default `SipHash` on the Present path.
#[derive(Default)]
struct KeyHasher(u64);

impl Hasher for KeyHasher {
    fn finish(&self) -> u64 {
        self.0
    }

    fn write(&mut self, bytes: &[u8]) {
        for &byte in bytes {
            self.0 = (self.0.rotate_left(8) ^ u64::from(byte)).wrapping_mul(0x9e37_79b9_7f4a_7c15);
        }
    }

    fn write_u64(&mut self, value: u64) {
        self.0 = (value ^ (value >> 29)).wrapping_mul(0x9e37_79b9_7f4a_7c15);
    }

    fn write_usize(&mut self, value: usize) {
        self.write_u64(value as u64);
    }
}

type Map<K, V> = HashMap<K, V, BuildHasherDefault<KeyHasher>>;

/// Monotonic nanoseconds; one clock for controller admission and completion receipt.
fn now() -> u64 {
    static EPOCH: OnceLock<Instant> = OnceLock::new();
    u64::try_from(EPOCH.get_or_init(Instant::now).elapsed().as_nanos()).unwrap_or(u64::MAX)
}

/// Who owns admission for a device. Cancellation always returns to `Unowned`.
#[derive(Clone, Copy, Default, PartialEq, Eq)]
enum Admission {
    /// No input admission. In force mode Present pacing applies.
    #[default]
    Unowned,
    /// A requested Sleep owns admission: cooperative synchronization, or in
    /// force mode the Reflex handoff from Present pacing.
    Sleep {
        /// A TEST Present followed the single outstanding reservation.
        tested: bool,
    },
}

/// The controller frame a frame-closing Present completes.
#[derive(Clone, Copy)]
struct Frame {
    generation: u64,
    sequence: u64,
}

struct Device {
    requested: bool,
    /// Pacing resumes once `retired` reaches this count.
    suspended_until: Option<u64>,
    admission: Admission,
    /// Admitted controller frames not yet closed by a Present, oldest first,
    /// with their admission time.
    admitted: VecDeque<(u64, u64)>,
    /// Admission to frame-closing Present begin, from the last frame.
    cpu_ns: u64,
    /// Begin time of the newest frame-closing Present.
    closed_at: Option<u64>,
    /// Frame-closing Present begin to its completion receipt, from the last frame.
    close_to_complete: Option<u64>,
    chains: usize,
    pending: usize,
    waiters: usize,
    epoch: usize,
    begun: u64,
    retired: u64,
    /// Native Presents per simulation frame, observed at the last frame close.
    per_frame: usize,
    since_close: usize,
    controller: LatencyFlex,
    controller_generation: u64,
    next_sequence: u64,
    last_sleep_us: Option<u32>,
}

impl Default for Device {
    fn default() -> Self {
        Self {
            requested: false,
            suspended_until: None,
            admission: Admission::Unowned,
            admitted: VecDeque::new(),
            cpu_ns: 0,
            closed_at: None,
            close_to_complete: None,
            chains: 0,
            pending: 0,
            waiters: 0,
            epoch: 0,
            begun: 0,
            retired: 0,
            per_frame: 1,
            since_close: 0,
            controller: LatencyFlex::default(),
            controller_generation: 0,
            next_sequence: 0,
            last_sleep_us: None,
        }
    }
}

impl Device {
    fn cancel(&mut self) {
        self.epoch += 1;
        self.admission = Admission::Unowned;
        self.admitted.clear();
        // Target calculation consumed controller state; start a fresh history.
        self.controller.reset();
        self.controller_generation += 1;
    }

    fn invalidate(&mut self) {
        self.suspended_until = Some(self.begun + 2);
        self.cancel();
    }

    fn retire_presents(&mut self, count: usize) {
        self.pending -= count;
        self.retired += count as u64;
        if self.suspended_until.is_some_and(|until| self.retired >= until) {
            self.suspended_until = None;
        }
    }

    fn active(&self, force: bool) -> bool {
        (self.requested || force) && self.suspended_until.is_none() && self.chains == 1
    }

    fn owned_by_sleep(&self) -> bool {
        matches!(self.admission, Admission::Sleep { .. })
    }

    fn tested(&self) -> bool {
        matches!(self.admission, Admission::Sleep { tested: true })
    }

    fn forced(&self, force: bool) -> bool {
        force && !self.owned_by_sleep() && self.active(force)
    }

    /// Simulation frames with unfinished Presents; a partly retired frame still counts.
    fn frames_in_flight(&self) -> usize {
        self.pending.div_ceil(self.per_frame)
    }

    fn saturated(&self) -> bool {
        self.frames_in_flight() + self.admitted.len() >= 2 && !self.tested()
    }
}

struct Entry {
    id: Id,
    frame: Option<Frame>,
    /// Begin time of a frame-closing Present.
    closed_at: Option<u64>,
}

struct Chain {
    device: Id,
    /// Presents awaiting completion, in begin order.
    entries: VecDeque<Entry>,
    in_progress: usize,
}

/// One native Present between `begin` and `finish`.
pub struct Present {
    chain: Id,
    entry: Id,
    closes_frame: bool,
    finished: AtomicBool,
}

#[repr(C)]
#[derive(Default)]
pub struct Snapshot {
    active: bool,
    pending: usize,
    reservations: usize,
    waiters: usize,
    chains: usize,
    sleep_called: bool,
    sleep_interval_us: u32,
}

#[derive(Default)]
struct Registry {
    device_ids: Map<usize, Id>,
    devices: Map<Id, Device>,
    chain_ids: Map<usize, Id>,
    chains: Map<Id, Chain>,
    next: Id,
}

impl Registry {
    fn device_id(&mut self, key: *mut c_void) -> Id {
        if let Some(&id) = self.device_ids.get(&(key as usize)) {
            return id;
        }
        let id = self.allocate();
        self.device_ids.insert(key as usize, id);
        self.devices.insert(id, Device::default());
        id
    }

    fn find_device(&self, key: *mut c_void) -> Option<Id> {
        self.device_ids.get(&(key as usize)).copied()
    }

    fn allocate(&mut self) -> Id {
        self.next += 1;
        self.next
    }

    fn device(&mut self, id: Id) -> &mut Device {
        self.devices.get_mut(&id).expect("live chain names a live device")
    }
}

pub struct Limiter {
    force: bool,
    registry: Mutex<Registry>,
    changed: Condvar,
}

impl Limiter {
    fn lock(&self) -> MutexGuard<'_, Registry> {
        // Panics abort at the C ABI boundary, so the mutex is never poisoned.
        self.registry.lock().unwrap()
    }

    fn configure(&self, device: *mut c_void, enabled: bool) {
        if device.is_null() {
            return;
        }
        let mut registry = self.lock();
        let id = registry.device_id(device);
        let d = registry.device(id);
        if d.requested == enabled {
            return;
        }
        d.requested = enabled;
        d.cancel();
        self.changed.notify_all();
    }

    fn enabled(&self, device: *mut c_void) -> bool {
        let registry = self.lock();
        registry.find_device(device).is_some_and(|id| registry.devices[&id].active(self.force))
    }

    fn sleep(&self, device: *mut c_void) -> bool {
        let started = Instant::now();
        let mut registry = self.lock();
        let Some(id) = registry.find_device(device) else { return false };
        let recorded = |d: &mut Device, reserved: bool| {
            d.last_sleep_us = Some(u32::try_from(started.elapsed().as_micros()).unwrap_or(u32::MAX));
            reserved
        };
        let d = registry.device(id);
        if !d.active(self.force) || !d.requested {
            return recorded(d, false);
        }
        if self.force && !d.owned_by_sleep() {
            // A setting alone does not prove that the game calls Sleep.
            // Transfer ownership only at the actual input admission call.
            d.cancel();
            d.admission = Admission::Sleep { tested: false };
            self.changed.notify_all();
        }
        let epoch = d.epoch;
        let force = self.force;
        let current = move |registry: &Registry| -> bool {
            // A destroyed device has no entry and wakes its waiters.
            registry.devices.get(&id).is_some_and(|d| d.epoch == epoch && d.active(force))
        };
        if d.saturated() {
            d.waiters += 1;
            self.changed.notify_all();
            registry = self
                .changed
                .wait_while(registry, |registry| current(registry) && registry.devices[&id].saturated())
                .unwrap();
            let Some(d) = registry.devices.get_mut(&id) else { return false };
            d.waiters -= 1;
            self.changed.notify_all();
        }
        let Some(d) = registry.devices.get_mut(&id) else { return false };
        if d.epoch != epoch || !d.active(self.force) {
            return recorded(d, false);
        }
        if d.tested() {
            // A new input iteration followed TEST without a real Present.
            // There will be no GPU completion to retire that reservation.
            d.invalidate();
            self.changed.notify_all();
            return recorded(d, false);
        }
        d.next_sequence += 1;
        let sequence = d.next_sequence;
        let target = d.controller.wait_target(sequence);
        let mut admitted = now();
        // Never admit later than the newest frame in flight is expected to
        // complete, less this frame's CPU time to its Present. Waiting longer
        // only idles the GPU; with nothing in flight there is no queue to drain.
        let drain = match (d.frames_in_flight(), d.closed_at, d.close_to_complete) {
            (0, ..) | (_, None, _) | (_, _, None) => 0,
            (_, Some(at), Some(duration)) => (at + duration).saturating_sub(d.cpu_ns),
        };
        let deadline = target.min(drain);
        if deadline > admitted {
            while admitted < deadline {
                let timeout = Duration::from_nanos(deadline - admitted);
                registry = self.changed.wait_timeout(registry, timeout).unwrap().0;
                if !current(&registry) {
                    // Cancellation already reset the controller generation.
                    let Some(d) = registry.devices.get_mut(&id) else { return false };
                    return recorded(d, false);
                }
                admitted = now();
            }
        }
        let d = registry.device(id);
        // Reached the target: report it, so the controller compensates OS wake latency.
        d.controller.begin_frame(sequence, target, if admitted >= target { target } else { admitted });
        d.admitted.push_back((sequence, admitted));
        d.admission = Admission::Sleep { tested: false };
        recorded(d, true)
    }

    fn exclude(&self, device: *mut c_void) {
        if device.is_null() {
            return;
        }
        let mut registry = self.lock();
        let id = registry.device_id(device);
        registry.device(id).invalidate();
        self.changed.notify_all();
    }

    fn test_present(&self, device: *mut c_void) {
        let mut registry = self.lock();
        let Some(id) = registry.find_device(device) else { return };
        let d = registry.device(id);
        if !d.active(self.force) || !d.owned_by_sleep() {
            return;
        }
        match d.admitted.len() {
            // Without frame IDs, multiple outstanding CPU admissions cannot
            // identify which TEST may be followed by a real Present.
            0 => {}
            1 => d.admission = Admission::Sleep { tested: true },
            _ => d.invalidate(),
        }
        self.changed.notify_all();
    }

    fn begin(&self, device: *mut c_void, swapchain: *mut c_void, closes_frame: bool) -> Option<Box<Present>> {
        if device.is_null() || swapchain.is_null() {
            return None;
        }
        let mut registry = self.lock();
        let device = registry.device_id(device);
        let chain = if let Some(&chain) = registry.chain_ids.get(&(swapchain as usize)) {
            let owner = registry.chains[&chain].device;
            if owner != device {
                registry.device(device).invalidate();
                registry.device(owner).invalidate();
                self.changed.notify_all();
                return None;
            }
            chain
        } else {
            let chain = registry.allocate();
            registry.chain_ids.insert(swapchain as usize, chain);
            registry.chains.insert(chain, Chain { device, entries: VecDeque::new(), in_progress: 0 });
            let d = registry.device(device);
            d.chains += 1;
            d.cancel();
            chain
        };
        let entry = registry.allocate();
        let overlapping = registry.chains[&chain].in_progress != 0;
        let d = registry.device(device);
        // Count this Present first, so an invalidation it causes also waits for it.
        d.begun += 1;
        d.pending += 1;
        // A shared native counter cannot attribute advancement across
        // overlapping Present calls, including failed/empty calls.
        if overlapping {
            d.invalidate();
        }
        let mut frame = None;
        let mut closed_at = None;
        if closes_frame {
            d.per_frame = d.since_close + 1;
            d.since_close = 0;
            closed_at = Some(now());
            d.closed_at = closed_at;
            if d.active(self.force) && (!self.force || d.owned_by_sleep()) {
                match d.admitted.pop_front() {
                    Some((sequence, admitted)) => {
                        d.cpu_ns = closed_at.unwrap_or_default().saturating_sub(admitted);
                        d.admission = Admission::Sleep { tested: false };
                        frame = Some(Frame { generation: d.controller_generation, sequence });
                    }
                    // No reservation, including during the first Sleep's wait:
                    // restore Present pacing and cancel that input admission.
                    None if self.force => d.cancel(),
                    None if d.owned_by_sleep() => d.invalidate(),
                    None => {}
                }
            }
        } else {
            d.since_close += 1;
        }
        let c = registry.chains.get_mut(&chain).expect("chain was just resolved");
        c.in_progress += 1;
        c.entries.push_back(Entry { id: entry, frame, closed_at });
        self.changed.notify_all();
        Some(Box::new(Present { chain, entry, closes_frame, finished: AtomicBool::new(false) }))
    }

    fn finish(&self, token: &Present, advanced: bool, allow_wait: bool) {
        let mut registry = self.lock();
        if token.finished.swap(true, Ordering::Relaxed) {
            return;
        }
        // A retired chain or destroyed device leaves nothing to account for.
        let Some(c) = registry.chains.get_mut(&token.chain) else { return };
        let device = c.device;
        if !advanced {
            let found = c.entries.iter().position(|e| e.id == token.entry);
            if let Some(index) = found {
                c.entries.remove(index);
            }
            let d = registry.device(device);
            match found {
                Some(_) => d.retire_presents(1),
                // Violated completion contract: do not debit another generation.
                None => d.invalidate(),
            }
            self.changed.notify_all();
        }
        let d = registry.device(device);
        if advanced && allow_wait && token.closes_frame && d.forced(self.force) && d.frames_in_flight() >= 2 {
            // Leave one frame for the next frame's input/render work. Native
            // Present has returned and released its own lock before this wait.
            // Only a frame-closing Present waits, so FG cannot stall mid-frame.
            d.waiters += 1;
            self.changed.notify_all();
            registry = self
                .changed
                .wait_while(registry, |registry| {
                    registry.chains.contains_key(&token.chain) && {
                        let d = &registry.devices[&device];
                        d.forced(self.force) && d.frames_in_flight() >= 2
                    }
                })
                .unwrap();
            if let Some(d) = registry.devices.get_mut(&device) {
                d.waiters -= 1;
                self.changed.notify_all();
            }
        }
        if let Some(c) = registry.chains.get_mut(&token.chain) {
            c.in_progress -= 1;
        }
    }

    fn complete(&self, swapchain: *mut c_void) {
        let received = now();
        let mut registry = self.lock();
        let Some(&chain) = registry.chain_ids.get(&(swapchain as usize)) else { return };
        let c = registry.chains.get_mut(&chain).expect("indexed chain exists");
        let device = c.device;
        // Completion order is not guaranteed; attribute to the oldest Present.
        let entry = c.entries.pop_front();
        let d = registry.device(device);
        match entry {
            Some(entry) => {
                d.retire_presents(1);
                if let Some(at) = entry.closed_at {
                    d.close_to_complete = Some(received.saturating_sub(at));
                }
                if let Some(frame) = entry.frame.filter(|f| f.generation == d.controller_generation) {
                    d.controller.end_frame(frame.sequence, received);
                }
            }
            None => d.invalidate(),
        }
        self.changed.notify_all();
    }

    fn retire(&self, swapchain: *mut c_void) {
        let mut registry = self.lock();
        let Some(chain) = registry.chain_ids.remove(&(swapchain as usize)) else { return };
        let c = registry.chains.remove(&chain).expect("indexed chain exists");
        let d = registry.device(c.device);
        d.retire_presents(c.entries.len());
        d.chains -= 1;
        d.cancel();
        self.changed.notify_all();
    }

    fn destroy(&self, device: *mut c_void) {
        let mut registry = self.lock();
        let Some(id) = registry.device_ids.remove(&(device as usize)) else { return };
        registry.devices.remove(&id);
        let mut retired = Vec::new();
        registry.chains.retain(|&chain, c| {
            let owned = c.device == id;
            if owned {
                retired.push(chain);
            }
            !owned
        });
        registry.chain_ids.retain(|_, chain| !retired.contains(chain));
        self.changed.notify_all();
    }

    fn snapshot(&self, device: *mut c_void) -> Snapshot {
        let registry = self.lock();
        let Some(id) = registry.find_device(device) else { return Snapshot::default() };
        let d = &registry.devices[&id];
        Snapshot {
            active: d.active(self.force),
            pending: d.pending,
            reservations: d.admitted.len(),
            waiters: d.waiters,
            chains: d.chains,
            sleep_called: d.last_sleep_us.is_some(),
            sleep_interval_us: d.last_sleep_us.unwrap_or(0),
        }
    }

    // Allows tests/diagnostics to subscribe before triggering a wakeup.
    fn wait_for_waiters(&self, device: *mut c_void, count: usize, timeout: Duration) -> bool {
        let registry = self.lock();
        let Some(id) = registry.find_device(device) else { return false };
        let (registry, _) = self
            .changed
            .wait_timeout_while(registry, timeout, |registry| {
                registry.devices.get(&id).is_some_and(|d| d.waiters < count)
            })
            .unwrap();
        registry.devices.get(&id).is_some_and(|d| d.waiters >= count)
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yaagl_latency_create(force: bool) -> *mut Limiter {
    Box::into_raw(Box::new(Limiter { force, registry: Mutex::default(), changed: Condvar::new() }))
}

/// # Safety
/// `limiter` came from `yaagl_latency_create`, has no callers, and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_destroy(limiter: *mut Limiter) {
    drop(unsafe { Box::from_raw(limiter) });
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_configure(limiter: *const Limiter, device: *mut c_void, enabled: bool) {
    unsafe { (*limiter).configure(device, enabled) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_enabled(limiter: *const Limiter, device: *mut c_void) -> bool {
    unsafe { (*limiter).enabled(device) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_sleep(limiter: *const Limiter, device: *mut c_void) -> bool {
    unsafe { (*limiter).sleep(device) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_exclude(limiter: *const Limiter, device: *mut c_void) {
    unsafe { (*limiter).exclude(device) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_test_present(limiter: *const Limiter, device: *mut c_void) {
    unsafe { (*limiter).test_present(device) }
}

/// Returns null when the Present is not tracked.
///
/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_begin(
    limiter: *const Limiter,
    device: *mut c_void,
    swapchain: *mut c_void,
    closes_frame: bool,
) -> *mut Present {
    unsafe { (*limiter).begin(device, swapchain, closes_frame) }.map_or(ptr::null_mut(), Box::into_raw)
}

/// Idempotent per token.
///
/// # Safety
/// `limiter` is live; `token` is a live token from the same limiter.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_finish(
    limiter: *const Limiter,
    token: *const Present,
    advanced: bool,
    allow_wait: bool,
) {
    unsafe { (*limiter).finish(&*token, advanced, allow_wait) }
}

/// # Safety
/// `token` came from `yaagl_latency_begin` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_token_release(token: *mut Present) {
    drop(unsafe { Box::from_raw(token) });
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_complete(limiter: *const Limiter, swapchain: *mut c_void) {
    unsafe { (*limiter).complete(swapchain) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_retire(limiter: *const Limiter, swapchain: *mut c_void) {
    unsafe { (*limiter).retire(swapchain) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_destroy_device(limiter: *const Limiter, device: *mut c_void) {
    unsafe { (*limiter).destroy(device) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_read_snapshot(limiter: *const Limiter, device: *mut c_void) -> Snapshot {
    unsafe { (*limiter).snapshot(device) }
}

/// # Safety
/// `limiter` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn yaagl_latency_wait_for_waiters(
    limiter: *const Limiter,
    device: *mut c_void,
    count: usize,
    timeout_ms: u64,
) -> bool {
    unsafe { (*limiter).wait_for_waiters(device, count, Duration::from_millis(timeout_ms)) }
}
