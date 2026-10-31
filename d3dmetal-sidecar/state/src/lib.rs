//! Native sidecar state owners that hold no D3DMetal objects of their own.
//! The C ABI is declared in `../sidecar-state.h`; the C++ wrappers keep the
//! existing `async_pipeline::State` interface.

mod async_pipeline;
mod pool;
mod transport;
