//! Rust port of the LatencyFleX controller core:
//! https://github.com/ishitatsuyuki/LatencyFleX/blob/17c061c32594f24be225e69a2aeadf16f959a6fb/latencyflex.h
//!
//! Copyright 2021 Tatsuyuki Ishi
//!
//! Licensed under the Apache License, Version 2.0 (the "License");
//! you may not use this file except in compliance with the License.
//! You may obtain a copy of the License at
//!
//!     https://www.apache.org/licenses/LICENSE-2.0
//!
//! Unless required by applicable law or agreed to in writing, software
//! distributed under the License is distributed on an "AS IS" BASIS,
//! WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//! See the License for the specific language governing permissions and
//! limitations under the License.
//!
//! Changes from the original: tracing removed; internal timestamps are signed,
//! so a pathological negative wait target clamps to "no wait" instead of
//! wrapping to the far future. All times are nanoseconds on one monotonic clock.
//! Access must be externally synchronized.

/// Exponentially weighted moving average.
#[derive(Clone, Copy)]
struct Ewma {
    alpha: f64,
    current: f64,
    weight: f64,
}

impl Ewma {
    /// `full_weight` starts at 0 weighted 100% instead of correcting early samples.
    const fn new(alpha: f64, full_weight: bool) -> Self {
        Self { alpha, current: 0.0, weight: if full_weight { 1.0 } else { 0.0 } }
    }

    fn update(&mut self, value: f64) {
        self.current = (1.0 - self.alpha) * self.current + self.alpha * value;
        self.weight = (1.0 - self.alpha) * self.weight + self.alpha;
    }

    fn get(&self) -> f64 {
        if self.weight == 0.0 { 0.0 } else { self.current / self.weight }
    }
}

const INFLIGHT: usize = 16;
const UP: u64 = 0;
const DOWN: u64 = 1;
const PHASES: u64 = 2;
const NONE: u64 = u64::MAX;

#[derive(Clone)]
pub struct LatencyFlex {
    begin_ts: [i64; INFLIGHT],
    begin_ids: [u64; INFLIGHT],
    projected: [i64; INFLIGHT],
    projection_base: Option<i64>,
    comp_applied: [i64; INFLIGHT],
    prev_begin_id: u64,
    up_factor: f64,
    down_factor: f64,
    prev_prediction_error: i64,
    prev_end_id: u64,
    prev_end_ts: i64,
    latency: Ewma,
    inv_throughput: Ewma,
    proj_correction: Ewma,
}

impl Default for LatencyFlex {
    fn default() -> Self {
        Self {
            begin_ts: [0; INFLIGHT],
            begin_ids: [NONE; INFLIGHT],
            projected: [0; INFLIGHT],
            projection_base: None,
            comp_applied: [0; INFLIGHT],
            prev_begin_id: NONE,
            up_factor: 1.10,
            down_factor: 0.985,
            prev_prediction_error: 0,
            prev_end_id: NONE,
            prev_end_ts: 0,
            latency: Ewma::new(0.3, false),
            inv_throughput: Ewma::new(0.3, false),
            proj_correction: Ewma::new(0.5, true),
        }
    }
}

fn slot(id: u64) -> usize {
    (id % INFLIGHT as u64) as usize
}

impl LatencyFlex {
    pub fn reset(&mut self) {
        *self = Self::default();
    }

    /// Desired wake time for `frame`; 0 means no data, so do not wait.
    /// Must be called exactly once before each `begin_frame`.
    pub fn wait_target(&mut self, frame: u64) -> u64 {
        if self.prev_end_id == NONE {
            return 0;
        }
        let phase = frame % PHASES;
        let invtpt = self.inv_throughput.get();
        let mut comp = 0;
        let base = match self.projection_base {
            None => {
                self.projection_base = Some(self.prev_end_ts);
                self.prev_end_ts
            }
            Some(base) => {
                // Prediction error = actual - expected latency. Only delay
                // increases are compensated, cancelling the previous reaction.
                let error = self.prev_end_ts - (base + self.projected[slot(self.prev_end_id)]);
                let previous = self.comp_applied[slot(self.prev_end_id)];
                self.proj_correction
                    .update((error.max(0) - (self.prev_prediction_error - previous).max(0)) as f64);
                self.prev_prediction_error = error;
                comp = self.proj_correction.get().round() as i64;
                self.comp_applied[slot(frame)] = comp;
                base
            }
        };
        let elapsed = frame.wrapping_sub(self.prev_begin_id) as i64 as f64;
        let up = if phase == UP { 1.0 / self.up_factor } else { 1.0 };
        let target = base
            + self.projected[slot(self.prev_begin_id)]
            + comp
            + ((elapsed + up - 1.0) * invtpt / self.down_factor - self.latency.get()).round() as i64;
        // Always paced at down_factor * throughput, so compensation only
        // kicks in when actually overpacing.
        self.projected[slot(frame)] = self.projected[slot(self.prev_begin_id)]
            + comp
            + (elapsed * invtpt / self.down_factor).round() as i64;
        target.max(0) as u64
    }

    /// `timestamp` is the target when a wait was performed, else the current time.
    pub fn begin_frame(&mut self, frame: u64, target: u64, timestamp: u64) {
        let i = slot(frame);
        self.begin_ids[i] = frame;
        self.begin_ts[i] = timestamp as i64;
        self.prev_begin_id = frame;
        if target != 0 {
            let forced = timestamp as i64 - target as i64;
            self.projected[i] += forced;
            self.comp_applied[i] += forced;
            self.prev_prediction_error += forced;
        }
    }

    /// Completion of `frame`'s work at `timestamp`. Unknown frames are ignored.
    pub fn end_frame(&mut self, frame: u64, timestamp: u64) {
        let i = slot(frame);
        if self.begin_ids[i] != frame {
            return;
        }
        self.begin_ids[i] = NONE;
        let phase = frame % PHASES;
        let timestamp = timestamp as i64;
        if phase == DOWN {
            self.latency.update((timestamp - self.begin_ts[i]) as f64);
        }
        if self.prev_end_id != NONE && frame > self.prev_end_id {
            let frame_time = ((timestamp - self.prev_end_ts) / (frame - self.prev_end_id) as i64)
                .clamp(1_000_000, 50_000_000);
            if phase == UP {
                self.inv_throughput.update(frame_time as f64);
            }
        }
        self.prev_end_id = frame;
        self.prev_end_ts = timestamp;
    }
}

#[cfg(test)]
mod tests {
    use super::LatencyFlex;

    /// One CPU thread admits frames, then a GPU executes them in order.
    /// Returns (mean admission-to-completion latency, mean completion interval)
    /// over the last half of `frames`, in nanoseconds.
    fn simulate(adaptive: bool, cpu: u64, gpu: u64, frames: u64) -> (f64, f64) {
        const DEPTH: usize = 2;
        let mut controller = LatencyFlex::default();
        let mut ends: Vec<u64> = Vec::new();
        let mut latencies = Vec::new();
        let mut now = 1_000_000_000u64;
        let mut gpu_free = 0u64;
        let mut unreported = std::collections::VecDeque::new();
        let mut cpu_estimate = 0u64;
        // Newest frame-closing Present, as the limiter observes it.
        let mut closed: Option<u64> = None;
        let mut last_duration: Option<u64> = None;
        for frame in 1..=frames {
            // Fixed-two capacity backstop: wait for the frame two back to complete.
            if ends.len() >= DEPTH {
                now = now.max(ends[ends.len() - DEPTH]);
            }
            // A completion is observable only once it has happened.
            while let Some(&(id, end, presented)) = unreported.front() {
                if end > now {
                    break;
                }
                controller.end_frame(id, end);
                last_duration = Some(end - presented);
                unreported.pop_front();
            }
            let mut begin = now;
            if adaptive {
                let target = controller.wait_target(frame);
                // Same cap as the limiter: never admit later than the newest
                // frame in flight is expected to complete, less this frame's CPU time.
                let drain = match (unreported.is_empty(), closed, last_duration) {
                    (false, Some(at), Some(duration)) => (at + duration).saturating_sub(cpu_estimate),
                    _ => 0,
                };
                let deadline = target.min(drain);
                if deadline > now {
                    begin = deadline;
                }
                controller.begin_frame(frame, target, if begin >= target { target } else { begin });
                cpu_estimate = cpu;
            }
            let submitted = begin + cpu;
            let end = submitted.max(gpu_free) + gpu;
            gpu_free = end;
            if adaptive {
                unreported.push_back((frame, end, submitted));
                closed = Some(submitted);
            }
            ends.push(end);
            latencies.push(end - begin);
            now = submitted;
        }
        let half = (frames / 2) as usize;
        let tail = &latencies[half..];
        let latency = tail.iter().sum::<u64>() as f64 / tail.len() as f64;
        let interval = (ends[ends.len() - 1] - ends[half]) as f64 / (ends.len() - 1 - half) as f64;
        (latency, interval)
    }

    #[test]
    fn gpu_bound_queue_drains_without_throughput_loss() {
        let (cpu, gpu) = (2_000_000, 20_000_000);
        let (fixed_latency, fixed_interval) = simulate(false, cpu, gpu, 600);
        let (latency, interval) = simulate(true, cpu, gpu, 600);
        // Fixed two keeps one whole frame queued behind the GPU.
        assert!(fixed_latency > 1.8 * gpu as f64, "fixed {fixed_latency}");
        // The controller admits close to when the GPU frees up.
        assert!(latency < 1.5 * gpu as f64, "adaptive {latency}");
        assert!(interval < 1.03 * fixed_interval, "interval {interval} vs {fixed_interval}");
    }

    #[test]
    fn cpu_bound_frames_are_not_delayed() {
        let (cpu, gpu) = (16_000_000, 4_000_000);
        let (fixed_latency, fixed_interval) = simulate(false, cpu, gpu, 600);
        let (latency, interval) = simulate(true, cpu, gpu, 600);
        assert!(interval < 1.03 * fixed_interval, "interval {interval} vs {fixed_interval}");
        assert!(latency < 1.03 * fixed_latency, "latency {latency} vs {fixed_latency}");
    }

    #[test]
    fn reset_drops_history() {
        let mut controller = LatencyFlex::default();
        controller.begin_frame(1, 0, 10);
        controller.end_frame(1, 20_000_010);
        assert_ne!(controller.wait_target(2), 0);
        controller.reset();
        assert_eq!(controller.wait_target(3), 0);
    }
}
