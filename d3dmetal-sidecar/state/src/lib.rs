//! Native sidecar state owners that hold no D3DMetal objects of their own.
//! The C ABI is declared in `../sidecar-state.h`; the C++ wrappers keep the
//! existing `async_pipeline::State` and `latency::Limiter` interfaces.

mod async_pipeline;
mod latency;
mod latencyflex;
mod pool;
mod transport;
