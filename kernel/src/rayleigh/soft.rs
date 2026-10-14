//! Software Rayleigh backend: executes the built-in pipeline set on the CPU.
//! (Filled in after the hardware path is verified.)

use super::State;
use crate::usr::{ERR_NOMEM, ERR_NOSYS};
use alloc::vec::Vec;

pub fn worker_count() -> usize {
    (0..crate::scheduler::percpu::MAX_CPUS)
        .filter(|cpu| crate::scheduler::percpu::is_cpu_online(*cpu))
        .count()
        .max(1)
}

pub fn prepare_image(
    pixels: &mut Option<Vec<u32>>,
    usage: u32,
    _format: u32,
    width: u32,
    height: u32,
) -> Result<(), u64> {
    if usage & super::USAGE_RENDER != 0 {
        let count = width as usize * height as usize;
        let mut buffer = Vec::new();
        buffer.try_reserve_exact(count).map_err(|_| ERR_NOMEM)?;
        buffer.resize(count, 0);
        *pixels = Some(buffer);
    }
    Ok(())
}

pub fn execute(_state: &mut State, _pid: u64, _words: &[u32]) -> Result<u64, u64> {
    Err(ERR_NOSYS)
}
