//! The `ark` authority broker.
//!
//! Ark is not ambient superuser mode. Possessing its capability permits a
//! process to ask the kernel for a named operation; the broker still evaluates
//! and either performs or denies that exact operation.

use crate::objects::{AuthorityRecord, EmuruHandle, PolicyId, PrincipalId, TYPE_ID_ARK_BROKER};
use alloc::boxed::Box;
use core::fmt::{self, Write};
use core::sync::atomic::{AtomicPtr, Ordering};

pub const ARK_REQUEST_OPERATION: u8 = 1;
pub const ARK_REQUEST_RIGHT: u64 = 1;
pub const TRACE_READ_RIGHT: u64 = 1 << 1;
pub const TRACE_MARK_RIGHT: u64 = 1 << 2;
pub const MAX_ARK_BUFFER: usize = 512;
static ARK_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

pub fn authority() -> &'static AuthorityRecord {
    let existing = ARK_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_ARK_BROKER, 1);
    let policy = PolicyId::new(0x454d_5552_5541_524b).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match ARK_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        leaked,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*leaked },
        Err(winner) => {
            unsafe { drop(Box::from_raw(leaked)) };
            unsafe { &*winner }
        }
    }
}

struct Reply<'a> {
    bytes: &'a mut [u8],
    length: usize,
}

impl Write for Reply<'_> {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        let count = core::cmp::min(text.len(), self.bytes.len().saturating_sub(self.length));
        self.bytes[self.length..self.length + count].copy_from_slice(&text.as_bytes()[..count]);
        self.length += count;
        Ok(())
    }
}

pub fn request(request: &[u8], principal: PrincipalId, caller_pid: u64, output: &mut [u8]) -> usize {
    let request = core::str::from_utf8(request)
        .unwrap_or("")
        .trim_matches(|character: char| character == '\0' || character.is_ascii_whitespace());
    let mut reply = Reply {
        bytes: output,
        length: 0,
    };
    match request {
        "help" => {
            let _ = write!(
                reply,
                "ark: status | inspect principal | inspect memory | inspect cpus | inspect scheduler | inspect authority | inspect storage | inspect drivers | inspect uptime | inspect latency | inspect process <pid> | terminate <pid>"
            );
        }
        "status" => {
            let _ = write!(
                reply,
                "ark broker active; caller capability and principal verified"
            );
        }
        "inspect principal" => {
            let _ = write!(
                reply,
                "principal={:#x}; authority is caller-scoped; no ambient privilege",
                principal.get(),
            );
        }
        "inspect memory" => {
            if let Some(memory) = crate::memory::get_memory_stats() {
                let physical = crate::memory::pmm::stats();
                let _ = write!(
                    reply,
                    "PMM {} MiB managed, {} MiB free; UEFI reported {} MiB usable",
                    physical.total_frames * 4096 / (1024 * 1024),
                    physical.free_frames * 4096 / (1024 * 1024),
                    memory.total_usable_bytes / (1024 * 1024),
                );
            } else {
                let _ = write!(reply, "memory catalog unavailable");
            }
        }
        "inspect cpus" => {
            let online = (0..crate::scheduler::percpu::MAX_CPUS)
                .filter(|cpu| crate::scheduler::percpu::is_cpu_online(*cpu))
                .count();
            let _ = write!(
                reply,
                "{} CPU(s) online; per-CPU TSS and kernel stacks active",
                online
            );
        }
        "inspect scheduler" => {
            let _ = write!(
                reply,
                "per-CPU priority queues and RT budgets; generation-checked concurrent dispatch; PCID={} contexts={}; 64-entry remote-wake mailboxes; overflow fallbacks={}",
                if crate::scheduler::pcid::enabled() { "enabled" } else { "legacy" },
                crate::scheduler::pcid::allocated(),
                crate::scheduler::remote::overflow_count(),
            );
        }
        "inspect authority" => {
            let _ = write!(
                reply,
                "fixed-capacity capability space; typed object and generation checks enabled"
            );
        }
        "inspect storage" => {
            let _ = write!(reply, "object filesystem v2; checksums, encryption, COW, reflink, and dual-bank checkpoints active");
        }
        "inspect drivers" => {
            let _ = write!(reply, "WASM driver kit active; local memory, fuel, DMA domains, and bounded IRQ delivery enforced");
        }
        "inspect uptime" => {
            let _ = write!(
                reply,
                "{} kernel timer tick(s) since interrupt initialization",
                crate::interrupts::get_system_ticks()
            );
        }
        "inspect latency" => {
            let stats = crate::trace::input_latency_stats();
            let per_us = crate::scheduler::cycles_per_us().max(1);
            let average = if stats.samples == 0 { 0 } else { stats.total_cycles / stats.samples };
            let _ = write!(
                reply,
                "keyboard IRQ to completed glyph frame: samples={} last={}us avg={}us max={}us",
                stats.samples,
                stats.last_cycles / per_us,
                average / per_us,
                stats.max_cycles / per_us,
            );
        }
        _ if request.starts_with("terminate ") || request.starts_with("inspect process ") => {
            let terminate = request.starts_with("terminate ");
            let argument = request.rsplit(' ').next().unwrap_or("");
            match argument.parse::<u64>() {
                Err(_) => {
                    let _ = write!(reply, "ark: expected a numeric pid");
                }
                // Containment (objects.md): a process may act on what it
                // created, directly or transitively, and nothing else. There
                // is no principal that can terminate arbitrary processes.
                Ok(pid) if !crate::process::is_ancestor(caller_pid, pid) => {
                    let _ = write!(
                        reply,
                        "denied: pid {} is not contained by caller pid {}; no ambient authority over other processes",
                        pid, caller_pid
                    );
                }
                Ok(pid) if terminate => match crate::process::request_termination(pid) {
                    Ok(()) => {
                        crate::serial_log!(
                            "ark audit: principal={:#x} pid={} terminate pid={} approved (containment)",
                            principal.get(),
                            caller_pid,
                            pid
                        );
                        let _ = write!(reply, "approved: pid {} terminating (contained by pid {})", pid, caller_pid);
                    }
                    Err(error) => {
                        let _ = write!(reply, "ark: {}", error);
                    }
                },
                Ok(pid) => {
                    let _ = write!(reply, "pid {} is contained by caller pid {}; terminate approved by containment", pid, caller_pid);
                }
            }
        }
        "reboot" | "shutdown" | "mount" | "driver load" => {
            let _ = write!(
                reply,
                "denied: this shell has no capability for that administrative operation"
            );
        }
        "" => {
            let _ = write!(
                reply,
                "ark: an explicit operation is required; try 'ark help'"
            );
        }
        _ => {
            let _ = write!(reply, "ark: unknown or unapproved operation");
        }
    }
    reply.length
}
