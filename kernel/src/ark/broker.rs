//! Typed ark operations (request version 2).

use super::identity::{self as id, AUTH_BIT, FLAG_AUTOLOGIN, FLAG_OWNER, SYSTEM};
use crate::process::Identity;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;

pub const VERSION: u16 = 2;
pub const HEADER: usize = 24;

pub const OP_WHOAMI: u16 = 1;
pub const OP_SETUP: u16 = 2;
pub const OP_LOGIN: u16 = 3;
pub const OP_ELEVATE: u16 = 4;
pub const OP_DROP: u16 = 5;
pub const OP_USER_ADD: u16 = 6;
pub const OP_USER_DEL: u16 = 7;
pub const OP_USER_LIST: u16 = 8;
pub const OP_PASSWD: u16 = 9;
pub const OP_GUARD_SET: u16 = 10;
pub const OP_GUARD_CLEAR: u16 = 11;
pub const OP_GUARD_LIST: u16 = 12;
pub const OP_GUARD_CHECK: u16 = 13;
pub const OP_TERMINATE: u16 = 14;
pub const OP_INSPECT_PROCESS: u16 = 15;
pub const OP_PROCESSES: u16 = 16;
pub const OP_AUDIT: u16 = 17;
pub const OP_AUTOLOGIN: u16 = 18;
pub const OP_INSPECT: u16 = 19;
pub const OP_POWER: u16 = 20;
pub const OP_USER_FLAGS: u16 = 21;
pub const OP_FS_STATS: u16 = 22;
pub const OP_FS_CHECK: u16 = 23;
pub const OP_FS_DEFRAG: u16 = 24;
pub const OP_AGENT_CREATE: u16 = 25;
pub const OP_AGENT_BIND: u16 = 26;
pub const OP_AGENT_REVOKE: u16 = 27;
pub const OP_AGENT_LIST: u16 = 28;
pub const OP_AGENT_SHOW: u16 = 29;
pub const OP_AGENT_ASK: u16 = 30;
pub const OP_AGENT_ANSWER: u16 = 31;

pub const ERR_PERM: i32 = -13;
pub const ERR_INVALID: i32 = -22;
pub const ERR_NOENT: i32 = -2;
pub const ERR_EXIST: i32 = -17;
pub const ERR_AGAIN: i32 = -11;

/// Default and maximum elevation lease, in seconds.
const LEASE_DEFAULT_S: u64 = 300;
const LEASE_MAX_S: u64 = 1800;

pub struct Request<'a> {
    pub op: u16,
    pub flags: u32,
    pub arg: u64,
    pub a: &'a [u8],
    pub b: &'a [u8],
    pub c: &'a [u8],
}

pub fn parse(bytes: &[u8]) -> Option<Request<'_>> {
    if bytes.len() < HEADER {
        return None;
    }
    let u16_at = |o: usize| u16::from_le_bytes([bytes[o], bytes[o + 1]]);
    if u16_at(0) != VERSION {
        return None;
    }
    let (la, lb, lc) = (
        u16_at(16) as usize,
        u16_at(18) as usize,
        u16_at(20) as usize,
    );
    let end = HEADER.checked_add(la)?.checked_add(lb)?.checked_add(lc)?;
    if end > bytes.len() {
        return None;
    }
    Some(Request {
        op: u16_at(2),
        flags: u32::from_le_bytes(bytes[4..8].try_into().ok()?),
        arg: u64::from_le_bytes(bytes[8..16].try_into().ok()?),
        a: &bytes[HEADER..HEADER + la],
        b: &bytes[HEADER + la..HEADER + la + lb],
        c: &bytes[HEADER + la + lb..end],
    })
}

/// Outcome of one operation: a status and a human/agent-readable reply.
pub struct Outcome {
    pub status: i32,
    pub text: String,
}

fn ok(text: String) -> Outcome {
    Outcome { status: 0, text }
}

fn fail(status: i32, text: &str) -> Outcome {
    Outcome {
        status,
        text: String::from(text),
    }
}

fn text_arg(bytes: &[u8]) -> &str {
    core::str::from_utf8(bytes).unwrap_or("").trim_matches('\0')
}

fn display(principal: u64) -> String {
    id::name_of(principal).unwrap_or_else(|| format!("{:#x}", principal))
}

fn is_owner_session(caller: &Identity) -> bool {
    id::get(caller.session).is_some_and(|p| p.flags & FLAG_OWNER != 0)
}

/// The owner, freshly authenticated: the approval every machine-wide
/// administrative default policy names (`Sole{owner!}`).
fn owner_elevated(caller: &Identity) -> bool {
    caller.elevated() && is_owner_session(caller)
}

/// `proc.terminate` / `proc.inspect` default policy. Explicit,
/// with no ancestry rule:
///   - a session may act on its own processes;
///   - the system may act on sessions it started (auto-login desktops);
///   - the owner may act on anything but pid 1 while elevated.
fn may_control(caller: &Identity, target: &Identity) -> Result<&'static str, &'static str> {
    if target.pid == 1 {
        return Err("pid 1 is the system supervisor; no policy grants ending it");
    }
    if caller.session == target.session {
        return Ok("same session");
    }
    if id::kind_of(target.session) == id::KIND_AGENT && target.origin == caller.session {
        return Ok("sponsor of this agent");
    }
    if caller.session == SYSTEM && target.origin == SYSTEM {
        return Ok("system-started session");
    }
    if owner_elevated(caller) {
        return Ok("owner, elevated");
    }
    Err("the target belongs to another session; elevate as the owner or ask its session")
}

pub fn execute(
    request: &Request<'_>,
    caller: Identity,
    caller_handle: crate::objects::TypedHandle<crate::objects::ProcessObject>,
) -> Outcome {
    let a = text_arg(request.a);
    let b = request.b;
    let c = request.c;
    let audit = |allowed: bool, text: &str| id::audit(caller.session, caller.pid, allowed, text);
    // An agent asks about itself and acts on its own processes. Everything
    // else in this broker changes the machine or reads about other people.
    if let Some(agent) = crate::agent::get(caller.session) {
        if !matches!(
            request.op,
            OP_WHOAMI
                | OP_GUARD_CHECK
                | OP_TERMINATE
                | OP_INSPECT_PROCESS
                | OP_AGENT_SHOW
                | OP_AGENT_ASK
        ) {
            agent
                .denied
                .fetch_add(1, core::sync::atomic::Ordering::Relaxed);
            audit(false, &format!("ark operation {}", request.op));
            return fail(ERR_PERM, "ark: agents do not administer the machine");
        }
        if request.op == OP_AGENT_SHOW {
            return ok(crate::agent::describe(agent));
        }
        if request.op == OP_AGENT_ASK {
            // arg 0 puts the question; arg 1 looks for the answer.
            if request.arg == 0 {
                if let Err(e) = agent.ask(a, text_arg(b)) {
                    return fail(ERR_INVALID, e);
                }
                audit(true, &format!("asks for: {}", a));
            }
            return ok(String::from(agent.answer_text()));
        }
    }
    match request.op {
        OP_AGENT_CREATE => match crate::agent::create(a, caller.session, text_arg(b)) {
            Ok(agent) => {
                audit(true, &format!("agent {} created", a));
                ok(crate::agent::describe(agent))
            }
            Err(e) => fail(ERR_INVALID, e),
        },
        // The caller's next children run as the agent. Only the sponsor may
        // lend itself out this way, and `a` empty takes it back.
        OP_AGENT_BIND => {
            if a.is_empty() {
                crate::process::set_spawn_session(caller_handle, 0);
                return ok(String::new());
            }
            match crate::agent::find(a) {
                Some(agent) if agent.sponsor == caller.session && agent.active() => {
                    crate::process::set_spawn_session(caller_handle, agent.id);
                    ok(String::new())
                }
                Some(_) => fail(ERR_PERM, "ark: only its sponsor starts an agent, and only while it is active"),
                None => fail(ERR_NOENT, "ark: no such agent"),
            }
        }
        OP_AGENT_REVOKE => {
            let Some(agent) = crate::agent::find(a) else { return fail(ERR_NOENT, "ark: no such agent") };
            // The owner needs no password for this one: taking authority
            // away from a program must never wait for a prompt.
            if agent.sponsor != caller.session && !is_owner_session(&caller) {
                audit(false, &format!("revoke {}", a));
                return fail(ERR_PERM, "ark: an agent is revoked by its sponsor or the owner");
            }
            let started = crate::scheduler::executor::read_tsc();
            match crate::agent::end(agent, crate::agent::REVOKED) {
                Ok(stopped) => {
                    let ns = (crate::scheduler::executor::read_tsc() - started) * 1000 / crate::scheduler::cycles_per_us().max(1);
                    audit(true, &format!("agent {} revoked", a));
                    ok(format!("agent={}\nactuators_stopped={}\nnanoseconds={}\n", a, stopped, ns))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        // Only the person an agent acts for, or the machine's owner, widens it.
        OP_AGENT_ANSWER => {
            let Some(agent) = crate::agent::find(a) else { return fail(ERR_NOENT, "ark: no such agent") };
            if agent.sponsor != caller.session && !is_owner_session(&caller) {
                audit(false, &format!("answer {}", a));
                return fail(ERR_PERM, "ark: an agent is answered by its sponsor or the owner");
            }
            let allow = request.arg == 1;
            match agent.answer(text_arg(b), allow) {
                Ok(()) => {
                    audit(true, &format!("{} {}: {}", if allow { "allowed" } else { "refused" }, a, text_arg(b)));
                    ok(String::new())
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_AGENT_ASK => fail(ERR_INVALID, "ark: only an agent asks"),
        OP_AGENT_LIST => ok(crate::agent::list()),
        OP_AGENT_SHOW => match crate::agent::find(a) {
            Some(agent) => ok(crate::agent::describe(agent)),
            None => fail(ERR_NOENT, "ark: no such agent"),
        },
        OP_WHOAMI => {
            let p = id::get(caller.session);
            let left = caller.lease_until.saturating_sub(crate::sleep::now_us()) / 1_000_000;
            ok(format!(
                "session={}\nkind={}\nowner={}\nelevated={}\nlease_seconds={}\norigin={}\npid={}\nmachine_owner={}\n",
                display(caller.session),
                id::kind_name(caller.session),
                p.as_ref().is_some_and(|p| p.flags & FLAG_OWNER != 0) as u8,
                caller.elevated() as u8,
                if caller.elevated() { left } else { 0 },
                display(caller.origin),
                caller.pid,
                id::owner().map(|o| o.name).unwrap_or_else(|| String::from("(none: run 'ark setup')")),
            ))
        }
        OP_SETUP => {
            // First boot only: whoever runs setup on an unowned machine claims
            // it, exactly like an operating system's first-run assistant.
            if id::has_owner() {
                return fail(ERR_EXIST, "ark: this machine already has an owner");
            }
            match id::create_human(a, b, FLAG_OWNER | FLAG_AUTOLOGIN) {
                Ok(owner) => {
                    crate::process::set_session(caller_handle, owner, owner);
                    audit(true, &format!("setup: owner {} created", a));
                    id::flush_audit();
                    ok(format!("ark: {} now owns this machine; home is /home/{}\n", a, a))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_LOGIN => {
            let Some(p) = id::find(a) else {
                audit(false, &format!("login: unknown principal {}", a));
                return fail(ERR_PERM, "ark: login failed");
            };
            match id::verify(p.id, b) {
                Ok(()) => {
                    crate::process::set_session(caller_handle, p.id, p.id);
                    audit(true, &format!("login {}", a));
                    ok(format!("ark: logged in as {}\n", a))
                }
                Err(e) => {
                    audit(false, &format!("login {}: {}", a, e));
                    fail(ERR_PERM, e)
                }
            }
        }
        OP_ELEVATE => {
            if id::kind_of(caller.session) != id::KIND_HUMAN {
                return fail(ERR_PERM, "ark: only a human session can elevate");
            }
            match id::verify(caller.session, b) {
                Ok(()) => {
                    let seconds = if request.arg == 0 { LEASE_DEFAULT_S } else { request.arg.min(LEASE_MAX_S) };
                    crate::process::set_lease(caller_handle, crate::sleep::now_us() + seconds * 1_000_000);
                    audit(true, &format!("elevate {}s", seconds));
                    id::flush_audit();
                    ok(format!("ark: elevated as {}! for {} s; 'ark drop' ends it\n", display(caller.session), seconds))
                }
                Err(e) => {
                    audit(false, &format!("elevate: {}", e));
                    fail(ERR_PERM, e)
                }
            }
        }
        OP_DROP => {
            crate::process::set_lease(caller_handle, 0);
            ok(String::from("ark: elevation dropped\n"))
        }
        OP_USER_ADD => {
            if !owner_elevated(&caller) {
                audit(false, &format!("user add {}", a));
                return fail(ERR_PERM, "ark: user.create needs the owner, elevated (run 'ark elevate')");
            }
            match id::create_human(a, b, 0) {
                Ok(_) => {
                    audit(true, &format!("user add {}", a));
                    id::flush_audit();
                    ok(format!("ark: created {} (home /home/{}, readable only by {})\n", a, a, a))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_USER_DEL => {
            let Some(p) = id::find(a) else { return fail(ERR_NOENT, "ark: no such principal") };
            if !owner_elevated(&caller) || p.flags & FLAG_OWNER != 0 {
                audit(false, &format!("user del {}", a));
                return fail(ERR_PERM, "ark: user.delete needs the owner, elevated, and cannot remove the owner");
            }
            match id::delete_principal(p.id) {
                Ok(()) => {
                    audit(true, &format!("user del {}", a));
                    id::flush_audit();
                    ok(format!("ark: removed {}; /home/{} keeps its guard\n", a, a))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_USER_FLAGS => {
            // arg: bit 0 = autologin on, bit 1 = autologin off
            let Some(p) = id::find(a) else { return fail(ERR_NOENT, "ark: no such principal") };
            let self_or_owner = caller.session == p.id && caller.elevated() || owner_elevated(&caller);
            if !self_or_owner {
                return fail(ERR_PERM, "ark: changing a principal needs that principal or the owner, elevated");
            }
            let (set, clear) = match request.arg {
                1 => (FLAG_AUTOLOGIN, 0),
                2 => (0, FLAG_AUTOLOGIN),
                _ => return fail(ERR_INVALID, "ark: unknown flag change"),
            };
            match id::set_flags(p.id, set, clear) {
                Ok(()) => {
                    audit(true, &format!("autologin {} {}", a, if set != 0 { "on" } else { "off" }));
                    ok(String::from("ark: updated\n"))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_USER_LIST => {
            let mut out = String::new();
            for p in id::list() {
                let _ = writeln!(
                    out,
                    "{}\t{}\t{}{}",
                    p.name,
                    id::kind_name(p.id),
                    if p.flags & FLAG_OWNER != 0 { "owner " } else { "" },
                    if p.flags & FLAG_AUTOLOGIN != 0 { "autologin" } else { "" },
                );
            }
            let _ = writeln!(out, "system\tsystem\t");
            ok(out)
        }
        OP_PASSWD => {
            // a = name, b = old password (own account), c = new password.
            let target = if a.is_empty() { id::get(caller.session) } else { id::find(a) };
            let Some(p) = target else { return fail(ERR_NOENT, "ark: no such principal") };
            let allowed = if p.id == caller.session {
                id::verify(p.id, b).is_ok()
            } else {
                owner_elevated(&caller)
            };
            if !allowed {
                audit(false, &format!("passwd {}", p.name));
                return fail(ERR_PERM, "ark: wrong current password, or not your account and not the owner elevated");
            }
            match id::set_password(p.id, c) {
                Ok(()) => {
                    audit(true, &format!("passwd {}", p.name));
                    id::flush_audit();
                    ok(String::from("ark: password changed\n"))
                }
                Err(e) => fail(ERR_INVALID, e),
            }
        }
        OP_GUARD_SET => guard_set(a, text_arg(b), &caller),
        OP_GUARD_CLEAR => {
            let approvals = caller.approvals();
            match id::may_change_guard(a, &approvals) {
                None => fail(ERR_NOENT, "ark: no guard at that path"),
                Some(false) => {
                    audit(false, &format!("unlock {}", a));
                    fail(ERR_PERM, "ark: this guard's own rule does not approve you (elevate?)")
                }
                Some(true) => match id::clear_guard(a) {
                    Ok(()) => {
                        audit(true, &format!("unlock {}", a));
                        id::flush_audit();
                        ok(format!("ark: {} unlocked\n", a))
                    }
                    Err(e) => fail(ERR_INVALID, e),
                },
            }
        }
        OP_GUARD_LIST => ok(id::describe_guards()),
        OP_GUARD_CHECK => {
            let ops = id::parse_ops(text_arg(b)).unwrap_or(id::OP_WRITE);
            let near = id::nearest_guard(a).unwrap_or_else(|| String::from("(none)"));
            match id::check(a, ops, &caller.approvals()) {
                Ok(()) => ok(format!("allowed\nguard={}\n", near)),
                Err(guard) => Outcome { status: ERR_PERM, text: format!("denied\nguard={}\n", guard) },
            }
        }
        OP_TERMINATE | OP_INSPECT_PROCESS => {
            let pid = request.arg;
            let Some(target) = crate::process::identity_of_pid(pid) else {
                return fail(ERR_NOENT, "ark: no such pid");
            };
            match may_control(&caller, &target) {
                Err(reason) => {
                    // Looking is not an attempt to end anything, and monitors
                    // look every second: only refused actions are recorded.
                    if request.op == OP_TERMINATE {
                        audit(false, &format!("terminate {}: {}", pid, reason));
                    }
                    Outcome { status: ERR_PERM, text: format!("denied: {}\n", reason) }
                }
                Ok(reason) if request.op == OP_TERMINATE => match crate::process::request_termination(pid) {
                    Ok(()) => {
                        audit(true, &format!("terminate {} ({})", pid, reason));
                        ok(format!("approved: pid {} terminating ({})\n", pid, reason))
                    }
                    Err(e) => fail(ERR_AGAIN, e),
                },
                Ok(reason) => ok(format!(
                    "pid={}\nsession={}\norigin={}\nelevated={}\ncontrol={}\n",
                    pid,
                    display(target.session),
                    display(target.origin),
                    target.elevated() as u8,
                    reason
                )),
            }
        }
        OP_PROCESSES => {
            let mut out = String::new();
            for p in crate::process::identities() {
                let _ = writeln!(out, "{}\t{}\t{}", p.pid, display(p.session), if p.elevated() { "elevated" } else { "" });
            }
            ok(out)
        }
        OP_AUDIT => {
            if !is_owner_session(&caller) {
                return fail(ERR_PERM, "ark: audit.read belongs to the owner");
            }
            let mut out = String::new();
            let records = id::audit_records();
            let skip = records.len().saturating_sub(request.arg.clamp(1, 200) as usize);
            for r in &records[skip..] {
                let text = core::str::from_utf8(&r.text[..r.length as usize]).unwrap_or("");
                let _ = writeln!(
                    out,
                    "{:>6}.{:03}s {} {} pid={} {}",
                    r.time_us / 1_000_000,
                    (r.time_us / 1000) % 1000,
                    if r.allowed { "allow" } else { "DENY " },
                    display(r.principal),
                    r.pid,
                    text
                );
            }
            ok(out)
        }
        OP_AUTOLOGIN => {
            // The system may start the owner's desktop session, and only if
            // the owner opted in (flag set at setup, `ark autologin off`).
            if caller.session != SYSTEM {
                return fail(ERR_PERM, "ark: only the system principal starts auto-login sessions");
            }
            let Some(owner) = id::owner() else { return fail(ERR_NOENT, "ark: no owner yet (first boot)") };
            if owner.flags & FLAG_AUTOLOGIN == 0 {
                return fail(ERR_PERM, "ark: the owner turned auto-login off");
            }
            crate::process::set_spawn_session(caller_handle, owner.id);
            audit(true, &format!("auto-login session for {}", owner.name));
            ok(format!("session={}\nhome=/home/{}\n", owner.name, owner.name))
        }
        OP_POWER => {
            // Whoever is the owner and present at their session may power the
            // machine off (the desktop's power menu); other humans must have
            // the owner elevate. Agents never can.
            if !is_owner_session(&caller) && caller.session != SYSTEM {
                audit(false, "power");
                return fail(ERR_PERM, "ark: power belongs to the owner's session");
            }
            audit(true, if request.arg == 2 { "power reboot" } else { "power off" });
            id::flush_audit();
            crate::platform::power(request.arg == 2);
            fail(ERR_AGAIN, "ark: the platform ignored the power request")
        }
        OP_FS_STATS => match crate::storage::runtime::stats() {
            Some((st, block)) => ok(format!(
                "block_size={}\ntotal_blocks={}\nfree_blocks={}\nobjects={}\ntransaction={}\njournal_used={}\njournal_total={}\njournal_bank={}\ncheckpoints={}\nfragmentation_bp={}\n",
                block, st.total_blocks, st.free_blocks, st.object_count, st.transaction, st.log_blocks_used,
                st.log_blocks_total, st.active_journal_bank, st.checkpoints, st.fragmentation
            )),
            None => fail(ERR_NOENT, "ark: no root filesystem"),
        },
        // fs.check: the owner's session (it reads every file, but reports only
        // counts and the paths of damaged objects).
        OP_FS_CHECK => {
            if !is_owner_session(&caller) && caller.session != SYSTEM {
                audit(false, "fsck");
                return fail(ERR_PERM, "ark: fs.check belongs to the owner's session");
            }
            match crate::storage::runtime::check() {
                Ok((r, corrupt, orphans)) => {
                    audit(true, &format!("fsck: {} corrupt, {} orphans", corrupt.len(), orphans.len()));
                    let mut out = format!(
                        "objects={}\nfiles={}\ndirectories={}\nblocks_verified={}\nextents={}\nfragmented_files={}\ncorrupt={}\norphans={}\n",
                        r.objects, r.files, r.directories, r.blocks, r.extents, r.fragmented, corrupt.len(), orphans.len()
                    );
                    for p in corrupt {
                        let _ = writeln!(out, "corrupt_path={}", core::str::from_utf8(&p).unwrap_or("?"));
                    }
                    for p in orphans {
                        let _ = writeln!(out, "orphan_path={}", core::str::from_utf8(&p).unwrap_or("?"));
                    }
                    ok(out)
                }
                Err(e) => fail(ERR_AGAIN, e),
            }
        }
        // fs.defrag: rewriting the volume needs the owner, elevated; a dry run
        // (arg = 1) only needs the owner's session.
        OP_FS_DEFRAG => {
            let dry = request.arg == 1;
            let allowed = if dry { is_owner_session(&caller) } else { owner_elevated(&caller) };
            if !allowed && caller.session != SYSTEM {
                audit(false, "defrag");
                return fail(ERR_PERM, "ark: fs.defrag needs the owner, elevated (run 'ark elevate'); --dry-run needs the owner");
            }
            match crate::storage::runtime::defragment_all(dry) {
                Ok((candidates, rewritten, before, after)) => {
                    if !dry {
                        audit(true, &format!("defrag: {} of {} files rewritten", rewritten, candidates));
                    }
                    ok(format!(
                        "fragmented_files={}\nrewritten={}\nfree_space_fragmentation_before_bp={}\nfree_space_fragmentation_after_bp={}\ndry_run={}\n",
                        candidates, rewritten, before, after, dry as u8
                    ))
                }
                Err(e) => fail(ERR_AGAIN, e),
            }
        }
        OP_INSPECT => inspect(a, &caller),
        _ => {
            let _ = c;
            fail(ERR_INVALID, "ark: unknown operation")
        }
    }
}

/// `ark lock`: b = "ops=write,delete;rule=any|all|N;with=alice,bob!"
fn guard_set(path: &str, spec: &str, caller: &Identity) -> Outcome {
    let Some(key) = id::normalize(path) else {
        return fail(ERR_INVALID, "ark: guard paths are absolute");
    };
    if key == "/" || key.starts_with("/system") {
        return fail(
            ERR_PERM,
            "ark: /system is package-owned and immutable; guard paths outside it",
        );
    }
    if id::kind_of(caller.session) != id::KIND_HUMAN {
        return fail(ERR_PERM, "ark: guards are set by human sessions");
    }
    let approvals = caller.approvals();
    // Replacing a guard needs that guard's own approval; adding one needs the
    // right to write at that place (the nearest guard above it, if any).
    let allowed = match id::may_change_guard(&key, &approvals) {
        Some(may) => may,
        None => id::check(&key, id::OP_WRITE, &approvals).is_ok(),
    };
    if !allowed {
        id::audit(caller.session, caller.pid, false, &format!("lock {}", key));
        return fail(
            ERR_PERM,
            "ark: the current guard does not approve you (elevate?)",
        );
    }
    let mut ops = id::OP_WRITE | id::OP_CREATE | id::OP_DELETE;
    let mut kind = id::RuleKind::Any;
    let mut members: Vec<u64> = Vec::new();
    for field in spec.split(';').map(str::trim).filter(|f| !f.is_empty()) {
        let (k, v) = field.split_once('=').unwrap_or((field, ""));
        match k {
            "ops" => match id::parse_ops(v) {
                Some(o) => ops = o,
                None => return fail(ERR_INVALID, "ark: ops are read,write,create,delete,all"),
            },
            "rule" => match id::parse_rule(v) {
                Some(r) => kind = r,
                None => return fail(ERR_INVALID, "ark: rule is any, all, or a threshold number"),
            },
            "with" => {
                for name in v.split(',').map(str::trim).filter(|n| !n.is_empty()) {
                    let (base, auth) = match name.strip_suffix('!') {
                        Some(base) => (base, AUTH_BIT),
                        None => (name, 0),
                    };
                    let principal = if base == "me" {
                        Some(caller.session)
                    } else if base == "system" {
                        Some(SYSTEM)
                    } else {
                        id::find(base).map(|p| p.id)
                    };
                    let Some(principal) = principal else {
                        return fail(ERR_NOENT, "ark: unknown principal in 'with'");
                    };
                    if !members.contains(&(principal | auth)) {
                        members.push(principal | auth);
                    }
                }
            }
            _ => return fail(ERR_INVALID, "ark: lock spec fields are ops=, rule=, with="),
        }
    }
    if members.is_empty() {
        // Default lock: changes need *me, freshly authenticated*.
        members.push(caller.session | AUTH_BIT);
    }
    if let id::RuleKind::Threshold(k) = kind {
        if k as usize > members.len() {
            return fail(ERR_INVALID, "ark: threshold is larger than the member list");
        }
    }
    match id::set_guard(&key, caller.session, ops, members, kind) {
        Ok(()) => {
            id::audit(caller.session, caller.pid, true, &format!("lock {}", key));
            id::flush_audit();
            ok(format!("ark: {} locked\n", key))
        }
        Err(e) => fail(ERR_INVALID, e),
    }
}

fn inspect(topic: &str, caller: &Identity) -> Outcome {
    let text = match topic {
        "principal" | "" => format!(
            "session={} kind={} elevated={}; authority is per-grant, no ambient privilege",
            display(caller.session),
            id::kind_name(caller.session),
            caller.elevated() as u8
        ),
        "memory" => match crate::memory::get_memory_stats() {
            Some(memory) => {
                let physical = crate::memory::pmm::stats();
                format!(
                    "PMM {} MiB managed, {} MiB free; UEFI reported {} MiB usable",
                    physical.total_frames * 4096 / (1024 * 1024),
                    physical.free_frames * 4096 / (1024 * 1024),
                    memory.total_usable_bytes / (1024 * 1024),
                )
            }
            None => String::from("memory catalog unavailable"),
        },
        "cpus" => format!(
            "{} CPU(s) online; per-CPU TSS and kernel stacks active",
            (0..crate::scheduler::percpu::MAX_CPUS)
                .filter(|cpu| crate::scheduler::percpu::is_cpu_online(*cpu))
                .count()
        ),
        "scheduler" => format!(
            "per-CPU priority queues and RT budgets; PCID={} contexts={}; remote-wake overflow fallbacks={}",
            if crate::scheduler::pcid::enabled() { "enabled" } else { "legacy" },
            crate::scheduler::pcid::allocated(),
            crate::scheduler::remote::overflow_count(),
        ),
        "authority" => String::from(
            "fixed-capacity capability spaces; typed object and generation checks; per-path guards with any/all/threshold rules; elevation leases",
        ),
        "storage" => String::from("object filesystem v2; checksums, encryption, COW, reflink, and dual-bank checkpoints active"),
        "drivers" => String::from("WASM driver kit active; local memory, fuel, DMA domains, and bounded IRQ delivery enforced"),
        "uptime" => format!("{} kernel timer tick(s) since interrupt initialization", crate::interrupts::get_system_ticks()),
        "latency" => {
            let stats = crate::trace::input_latency_stats();
            let per_us = crate::scheduler::cycles_per_us().max(1);
            let average = if stats.samples == 0 { 0 } else { stats.total_cycles / stats.samples };
            format!(
                "keyboard IRQ to completed glyph frame: samples={} last={}us avg={}us max={}us",
                stats.samples,
                stats.last_cycles / per_us,
                average / per_us,
                stats.max_cycles / per_us,
            )
        }
        _ => return fail(ERR_INVALID, "ark: inspect principal|memory|cpus|scheduler|authority|storage|drivers|uptime|latency"),
    };
    ok(text + "\n")
}
