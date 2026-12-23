//! Ark identity: principals, credentials, guards and the audit ring.
//!
//! Principals are stable 64-bit identities whose top byte is their kind, so
//! a principal can never change kind. Bit 55 marks the *authenticated* form of
//! a principal: a policy member written `samuel!` is satisfied only while the
//! caller holds a fresh elevation lease for `samuel`. That one bit is how ark
//! expresses "the owner, and they just proved it" without any superuser.
//!
//! The database lives in `/system/ark/db`, a namespace no file capability can
//! open (see `is_private_path`). It is loaded lazily and rewritten whole on
//! change; it is small (one line per principal or guard).
//!
//! Guards are per-path policies evaluated by the existing capability core's
//! `CompiledPolicy`, one operation id per guarded file operation.

use crate::objects::{
    ApprovalRule, CompiledPolicy, OperationId, OwnershipSet, PolicyId, PrincipalId,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;

pub const KIND_SYSTEM: u64 = 0x01;
pub const KIND_HUMAN: u64 = 0x02;
pub const KIND_AGENT: u64 = 0x03;
pub const KIND_RECOVERY: u64 = 0x05;
/// The system principal: owns services and auto-login, not a superuser.
pub const SYSTEM: u64 = (KIND_SYSTEM << 56) | 1;
pub const AUTH_BIT: u64 = 1 << 55;

pub const FLAG_OWNER: u32 = 1;
pub const FLAG_AUTOLOGIN: u32 = 2;
pub const FLAG_DISABLED: u32 = 4;

/// File operations a guard can restrict (bit index = policy operation id).
pub const OP_READ: u32 = 1 << 0;
pub const OP_WRITE: u32 = 1 << 1;
pub const OP_CREATE: u32 = 1 << 2;
pub const OP_DELETE: u32 = 1 << 3;
pub const OP_GUARD: u32 = 1 << 4;
const OP_NAMES: [&str; 5] = ["read", "write", "create", "delete", "guard"];

/// OWASP 2023 minimum for PBKDF2-HMAC-SHA-256. Stored per record so hashes
/// can be upgraded (Argon2id) on the next successful login.
pub const PBKDF2_ITERATIONS: u32 = 600_000;
const DB_PATH: &str = "/system/ark/db";
const AUDIT_PATH: &str = "/system/ark/audit";

pub fn kind_of(principal: u64) -> u64 {
    principal >> 56
}

pub fn kind_name(principal: u64) -> &'static str {
    match kind_of(principal & !AUTH_BIT) {
        KIND_SYSTEM => "system",
        KIND_HUMAN => "human",
        KIND_AGENT => "agent",
        KIND_RECOVERY => "recovery",
        0x10 => "process",
        _ => "unknown",
    }
}

#[derive(Clone)]
pub struct Principal {
    pub id: u64,
    pub name: String,
    pub flags: u32,
    pub iterations: u32,
    pub salt: [u8; 16],
    pub hash: [u8; 32],
    pub failures: u32,
    pub retry_after_us: u64,
}

/// Approval rule kinds, as written in the database and on the command line.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum RuleKind {
    Any,
    All,
    Threshold(u8),
}

pub struct Guard {
    pub by: u64,
    pub ops: u32,
    pub members: Vec<u64>,
    pub kind: RuleKind,
    policy: Box<CompiledPolicy>,
    owners: OwnershipSet,
}

impl Guard {
    fn new(by: u64, ops: u32, members: Vec<u64>, kind: RuleKind) -> Result<Self, &'static str> {
        let ids: Vec<PrincipalId> = members
            .iter()
            .map(|m| PrincipalId::new(*m).ok_or("ark: invalid guard member"))
            .collect::<Result<_, _>>()?;
        let owners =
            OwnershipSet::new(&ids).map_err(|_| "ark: a guard needs 1..64 distinct members")?;
        let all = owners.all_owners();
        let rule = match kind {
            RuleKind::Any => ApprovalRule::AnyOf(all),
            RuleKind::All => ApprovalRule::AllOf(all),
            RuleKind::Threshold(k) => ApprovalRule::Threshold {
                eligible: all,
                required: k,
            },
        };
        let mut policy = Box::new(CompiledPolicy::new(
            PolicyId::new(0x4755_4152_44).unwrap(),
            &owners,
        ));
        for bit in 0..OP_NAMES.len() {
            if ops & (1 << bit) != 0 {
                policy
                    .set_rule(OperationId::new(bit as u8), rule)
                    .map_err(|_| "ark: invalid guard rule (threshold larger than members?)")?;
            }
        }
        Ok(Self {
            by,
            ops,
            members,
            kind,
            policy,
            owners,
        })
    }

    /// Evaluates one guarded operation for a caller's approval set.
    fn permits(&self, op: u32, approvals: &[u64]) -> bool {
        if self.ops & op == 0 {
            return true;
        }
        let present: Vec<PrincipalId> = approvals
            .iter()
            .filter(|a| self.members.contains(a))
            .filter_map(|a| PrincipalId::new(*a))
            .collect();
        let Ok(mask) = self.owners.approval_mask(&present) else {
            return false;
        };
        self.policy
            .evaluate(OperationId::new(op.trailing_zeros() as u8), mask)
            .is_ok()
    }
}

#[derive(Clone, Copy)]
pub struct AuditRecord {
    pub time_us: u64,
    pub principal: u64,
    pub pid: u64,
    pub allowed: bool,
    pub text: [u8; 72],
    pub length: u8,
}

const AUDIT_CAPACITY: usize = 1024;

struct Db {
    loaded: bool,
    next_serial: u64,
    principals: Vec<Principal>,
    guards: BTreeMap<String, Guard>,
    audit: Vec<AuditRecord>,
    audit_head: usize,
    audit_total: u64,
}

static DB: IrqSafeSpinlock<Db> = IrqSafeSpinlock::new(Db {
    loaded: false,
    next_serial: 1,
    principals: Vec::new(),
    guards: BTreeMap::new(),
    audit: Vec::new(),
    audit_head: 0,
    audit_total: 0,
});

/// `/system/ark/**` is the broker's own store: no file capability may open,
/// list, create or delete anything there.
pub fn is_private_path(path: &str) -> bool {
    let mut parts = path.split('/').filter(|p| !p.is_empty() && *p != ".");
    parts.next() == Some("system") && parts.next() == Some("ark")
}

/// Canonical form used as the guard key: "/a/b", never a trailing slash.
pub fn normalize(path: &str) -> Option<String> {
    if !path.starts_with('/') {
        return None;
    }
    let mut out = String::new();
    for part in path.split('/').filter(|p| !p.is_empty() && *p != ".") {
        if part == ".." {
            return None;
        }
        out.push('/');
        out.push_str(part);
    }
    if out.is_empty() {
        out.push('/');
    }
    Some(out)
}

fn ensure_loaded() {
    if DB.lock().loaded {
        return;
    }
    // Storage I/O happens outside the spinlock.
    let bytes = crate::storage::runtime::read(DB_PATH).ok();
    let mut db = DB.lock();
    if db.loaded {
        return;
    }
    if let Some(bytes) = bytes {
        if let Ok(text) = core::str::from_utf8(&bytes) {
            parse_into(&mut db, text);
        }
    }
    if db.audit.capacity() == 0 {
        db.audit.reserve_exact(AUDIT_CAPACITY);
    }
    db.loaded = true;
}

fn hex_decode<const N: usize>(text: &str) -> Option<[u8; N]> {
    if text.len() != N * 2 {
        return None;
    }
    let mut out = [0u8; N];
    for i in 0..N {
        out[i] = u8::from_str_radix(&text[i * 2..i * 2 + 2], 16).ok()?;
    }
    Some(out)
}

fn hex_encode(bytes: &[u8], out: &mut String) {
    for b in bytes {
        let _ = write!(out, "{:02x}", b);
    }
}

fn parse_kind(text: &str) -> Option<RuleKind> {
    match text {
        "any" => Some(RuleKind::Any),
        "all" => Some(RuleKind::All),
        _ => text
            .strip_prefix("threshold:")
            .and_then(|k| k.parse().ok())
            .map(RuleKind::Threshold),
    }
}

fn kind_text(kind: RuleKind) -> String {
    match kind {
        RuleKind::Any => String::from("any"),
        RuleKind::All => String::from("all"),
        RuleKind::Threshold(k) => format!("threshold:{}", k),
    }
}

fn parse_into(db: &mut Db, text: &str) {
    for line in text.lines() {
        let mut f = line.splitn(7, ' ');
        match f.next() {
            Some("next") => {
                if let Some(n) = f.next().and_then(|v| v.parse().ok()) {
                    db.next_serial = n;
                }
            }
            // p <id> <flags> <iterations> <salt> <hash> <name>
            Some("p") => {
                let (Some(id), Some(flags), Some(iter), Some(salt), Some(hash), Some(name)) =
                    (f.next(), f.next(), f.next(), f.next(), f.next(), f.next())
                else {
                    continue;
                };
                let (Ok(id), Ok(flags), Ok(iterations)) =
                    (u64::from_str_radix(id, 16), flags.parse(), iter.parse())
                else {
                    continue;
                };
                let (Some(salt), Some(hash)) = (hex_decode::<16>(salt), hex_decode::<32>(hash))
                else {
                    continue;
                };
                db.principals.push(Principal {
                    id,
                    name: String::from(name),
                    flags,
                    iterations,
                    salt,
                    hash,
                    failures: 0,
                    retry_after_us: 0,
                });
            }
            // g <by> <ops> <kind> <members,...> <path>
            Some("g") => {
                let (Some(by), Some(ops), Some(kind), Some(members), Some(path)) =
                    (f.next(), f.next(), f.next(), f.next(), f.next())
                else {
                    continue;
                };
                let (Ok(by), Ok(ops), Some(kind)) =
                    (u64::from_str_radix(by, 16), ops.parse(), parse_kind(kind))
                else {
                    continue;
                };
                let members: Vec<u64> = members
                    .split(',')
                    .filter_map(|m| u64::from_str_radix(m, 16).ok())
                    .collect();
                if let Ok(guard) = Guard::new(by, ops, members, kind) {
                    db.guards.insert(String::from(path), guard);
                }
            }
            _ => {}
        }
    }
}

fn serialize(db: &Db) -> Vec<u8> {
    let mut out = String::from("ark-db 1\n");
    let _ = writeln!(out, "next {}", db.next_serial);
    for p in &db.principals {
        let _ = write!(out, "p {:x} {} {} ", p.id, p.flags, p.iterations);
        hex_encode(&p.salt, &mut out);
        out.push(' ');
        hex_encode(&p.hash, &mut out);
        let _ = writeln!(out, " {}", p.name);
    }
    for (path, g) in &db.guards {
        let _ = write!(out, "g {:x} {} {} ", g.by, g.ops, kind_text(g.kind));
        for (i, m) in g.members.iter().enumerate() {
            let _ = write!(out, "{}{:x}", if i == 0 { "" } else { "," }, m);
        }
        let _ = writeln!(out, " {}", path);
    }
    out.into_bytes()
}

/// Writes the database. Callers mutate under the lock, then persist outside it.
fn persist() -> Result<(), &'static str> {
    let bytes = serialize(&DB.lock());
    crate::storage::runtime::write_private(DB_PATH, &bytes)
}

pub fn audit(principal: u64, pid: u64, allowed: bool, text: &str) {
    let mut record = AuditRecord {
        time_us: crate::sleep::now_us(),
        principal,
        pid,
        allowed,
        text: [0; 72],
        length: 0,
    };
    let n = core::cmp::min(text.len(), record.text.len());
    record.text[..n].copy_from_slice(&text.as_bytes()[..n]);
    record.length = n as u8;
    crate::serial_log!(
        "ark audit: {} principal={:#x} pid={} {}",
        if allowed { "allow" } else { "DENY" },
        principal,
        pid,
        text
    );
    let mut db = DB.lock();
    if db.audit.len() < AUDIT_CAPACITY {
        db.audit.push(record);
    } else {
        let head = db.audit_head;
        db.audit[head] = record;
        db.audit_head = (head + 1) % AUDIT_CAPACITY;
    }
    db.audit_total += 1;
}

/// Oldest-first copy of the audit ring.
pub fn audit_records() -> Vec<AuditRecord> {
    let db = DB.lock();
    let mut out = Vec::with_capacity(db.audit.len());
    out.extend_from_slice(&db.audit[db.audit_head..]);
    out.extend_from_slice(&db.audit[..db.audit_head]);
    out
}

/// Persists the audit ring as text (capped by the ring size).
pub fn flush_audit() {
    let records = audit_records();
    let mut out = String::new();
    for r in records {
        let text = core::str::from_utf8(&r.text[..r.length as usize]).unwrap_or("");
        let _ = writeln!(
            out,
            "{}.{:06} {} {} pid={} {}",
            r.time_us / 1_000_000,
            r.time_us % 1_000_000,
            if r.allowed { "allow" } else { "deny" },
            name_of(r.principal).unwrap_or_else(|| format!("{:#x}", r.principal)),
            r.pid,
            text
        );
    }
    let _ = crate::storage::runtime::write_private(AUDIT_PATH, out.as_bytes());
}

pub fn has_owner() -> bool {
    ensure_loaded();
    DB.lock()
        .principals
        .iter()
        .any(|p| p.flags & FLAG_OWNER != 0)
}

pub fn find(name: &str) -> Option<Principal> {
    ensure_loaded();
    DB.lock()
        .principals
        .iter()
        .find(|p| p.name == name)
        .cloned()
}

pub fn get(id: u64) -> Option<Principal> {
    ensure_loaded();
    let id = id & !AUTH_BIT;
    DB.lock().principals.iter().find(|p| p.id == id).cloned()
}

pub fn name_of(id: u64) -> Option<String> {
    let base = id & !AUTH_BIT;
    let suffix = if id & AUTH_BIT != 0 { "!" } else { "" };
    if base == SYSTEM {
        return Some(format!("system{}", suffix));
    }
    if let Some(agent) = crate::agent::get(base) {
        return Some(agent.name.clone());
    }
    get(base).map(|p| format!("{}{}", p.name, suffix))
}

pub fn owner() -> Option<Principal> {
    ensure_loaded();
    DB.lock()
        .principals
        .iter()
        .find(|p| p.flags & FLAG_OWNER != 0)
        .cloned()
}

pub fn list() -> Vec<Principal> {
    ensure_loaded();
    DB.lock().principals.clone()
}

pub fn valid_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 31
        && name
            .bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'_' || b == b'-')
        && name.as_bytes()[0].is_ascii_lowercase()
        && !matches!(name, "system" | "recovery" | "root" | "everyone")
}

fn derive(password: &[u8], salt: &[u8; 16], iterations: u32) -> [u8; 32] {
    super::crypto::pbkdf2_sha256(password, salt, iterations)
}

fn new_salt() -> [u8; 16] {
    let mut salt = [0u8; 16];
    salt[..8].copy_from_slice(&crate::random::u64().to_le_bytes());
    salt[8..].copy_from_slice(&crate::random::u64().to_le_bytes());
    salt
}

/// Creates a human principal. The caller has already been authorized.
pub fn create_human(name: &str, password: &[u8], flags: u32) -> Result<u64, &'static str> {
    if !valid_name(name) {
        return Err("ark: names are 1-31 of a-z 0-9 _ - and start with a letter");
    }
    if password.len() < 4 {
        return Err("ark: password must be at least 4 characters");
    }
    if find(name).is_some() {
        return Err("ark: that principal already exists");
    }
    let salt = new_salt();
    let hash = derive(password, &salt, PBKDF2_ITERATIONS);
    let id = {
        let mut db = DB.lock();
        if flags & FLAG_OWNER != 0 && db.principals.iter().any(|p| p.flags & FLAG_OWNER != 0) {
            return Err("ark: this machine already has an owner");
        }
        let id = (KIND_HUMAN << 56) | db.next_serial;
        db.next_serial += 1;
        db.principals.push(Principal {
            id,
            name: String::from(name),
            flags,
            iterations: PBKDF2_ITERATIONS,
            salt,
            hash,
            failures: 0,
            retry_after_us: 0,
        });
        id
    };
    let home = format!("/home/{}", name);
    let _ = crate::storage::runtime::create_directory(&home);
    // A new person gets the standard folders and a note on how their files
    // are protected, the way any operating system's first login does.
    for folder in ["Documents", "Pictures", "Videos", "Desktop"] {
        let _ = crate::storage::runtime::create_directory(&format!("{}/{}", home, folder));
    }
    let welcome = format!(
        "Welcome to Emuru, {}.\n\nThis home is yours alone: no other person, the machine's owner and the system\nincluded, can read it. To make a folder need your password even for you:\n\n    ark lock ~/Documents\n    ark elevate          (or: sudo)\n\nark whoami shows who you are acting as; ark audit shows what was allowed and denied.\n",
        name
    );
    let _ = crate::storage::runtime::write(
        &format!("{}/Documents/welcome.txt", home),
        welcome.as_bytes(),
        true,
    );
    // The home belongs to its human alone: no other principal, the owner and
    // the system included, may read it or change its guard. Sharing is an
    // explicit `ark lock --with` by that human.
    let _ = set_guard_unchecked(
        &home,
        id,
        OP_READ | OP_WRITE | OP_CREATE | OP_DELETE,
        alloc::vec![id],
        RuleKind::Any,
    );
    persist()?;
    Ok(id)
}

pub fn delete_principal(id: u64) -> Result<(), &'static str> {
    {
        let mut db = DB.lock();
        let before = db.principals.len();
        db.principals.retain(|p| p.id != id);
        if db.principals.len() == before {
            return Err("ark: no such principal");
        }
    }
    persist()
}

/// Verifies a password with back-off on failure (1 s doubling to 5 min).
pub fn verify(id: u64, password: &[u8]) -> Result<(), &'static str> {
    let Some(p) = get(id) else {
        return Err("ark: no such principal");
    };
    let now = crate::sleep::now_us();
    if p.flags & FLAG_DISABLED != 0 {
        return Err("ark: principal is disabled");
    }
    if now < p.retry_after_us {
        return Err("ark: too many failed attempts; wait and try again");
    }
    let hash = derive(password, &p.salt, p.iterations);
    let ok = super::crypto::constant_time_eq(&hash, &p.hash);
    let mut db = DB.lock();
    if let Some(entry) = db.principals.iter_mut().find(|e| e.id == p.id) {
        if ok {
            entry.failures = 0;
            entry.retry_after_us = 0;
        } else {
            entry.failures = entry.failures.saturating_add(1);
            let delay = core::cmp::min(
                1_000_000u64 << core::cmp::min(entry.failures - 1, 9),
                300_000_000,
            );
            entry.retry_after_us = now + delay;
        }
    }
    if ok {
        Ok(())
    } else {
        Err("ark: wrong password")
    }
}

pub fn set_password(id: u64, password: &[u8]) -> Result<(), &'static str> {
    if password.len() < 4 {
        return Err("ark: password must be at least 4 characters");
    }
    let salt = new_salt();
    let hash = derive(password, &salt, PBKDF2_ITERATIONS);
    {
        let mut db = DB.lock();
        let entry = db
            .principals
            .iter_mut()
            .find(|e| e.id == id)
            .ok_or("ark: no such principal")?;
        entry.salt = salt;
        entry.hash = hash;
        entry.iterations = PBKDF2_ITERATIONS;
    }
    persist()
}

pub fn set_flags(id: u64, set: u32, clear: u32) -> Result<(), &'static str> {
    {
        let mut db = DB.lock();
        let entry = db
            .principals
            .iter_mut()
            .find(|e| e.id == id)
            .ok_or("ark: no such principal")?;
        entry.flags = (entry.flags | set) & !clear;
    }
    persist()
}

fn set_guard_unchecked(
    path: &str,
    by: u64,
    ops: u32,
    members: Vec<u64>,
    kind: RuleKind,
) -> Result<(), &'static str> {
    let key = normalize(path).ok_or("ark: guard paths are absolute, without ..")?;
    let guard = Guard::new(by, ops | OP_GUARD, members, kind)?;
    DB.lock().guards.insert(key, guard);
    Ok(())
}

/// Installs or replaces the guard at `path` and persists it.
pub fn set_guard(
    path: &str,
    by: u64,
    ops: u32,
    members: Vec<u64>,
    kind: RuleKind,
) -> Result<(), &'static str> {
    set_guard_unchecked(path, by, ops, members, kind)?;
    persist()
}

pub fn clear_guard(path: &str) -> Result<(), &'static str> {
    let key = normalize(path).ok_or("ark: bad path")?;
    if DB.lock().guards.remove(&key).is_none() {
        return Err("ark: no guard at that path");
    }
    persist()
}

/// Nearest guard at or above `path`: (guard path, rendered description).
pub fn nearest_guard(path: &str) -> Option<String> {
    ensure_loaded();
    let key = normalize(path)?;
    let db = DB.lock();
    let mut probe = key.as_str();
    loop {
        if db.guards.contains_key(probe) {
            return Some(String::from(probe));
        }
        if probe == "/" {
            return None;
        }
        probe = match probe.rfind('/') {
            Some(0) => "/",
            Some(i) => &probe[..i],
            None => return None,
        };
    }
}

/// Checks a file operation against the nearest guard. Returns the guard's
/// path on denial so the caller can explain it.
pub fn check(path: &str, op: u32, approvals: &[u64]) -> Result<(), String> {
    if is_private_path(path) {
        return Err(String::from("/system/ark"));
    }
    ensure_loaded();
    let Some(key) = normalize(path) else {
        return Err(String::from(path));
    };
    let db = DB.lock();
    if db.guards.is_empty() {
        return Ok(());
    }
    let mut probe = key.as_str();
    loop {
        if let Some(guard) = db.guards.get(probe) {
            return if guard.permits(op, approvals) {
                Ok(())
            } else {
                Err(String::from(probe))
            };
        }
        if probe == "/" {
            return Ok(());
        }
        probe = match probe.rfind('/') {
            Some(0) => "/",
            Some(i) => &probe[..i],
            None => return Ok(()),
        };
    }
}

/// Whether `approvals` satisfies the GUARD operation of the exact guard at `path`.
pub fn may_change_guard(path: &str, approvals: &[u64]) -> Option<bool> {
    ensure_loaded();
    let key = normalize(path)?;
    let db = DB.lock();
    db.guards.get(&key).map(|g| g.permits(OP_GUARD, approvals))
}

pub fn describe_guards() -> String {
    ensure_loaded();
    let db = DB.lock();
    let entries: Vec<(String, u64, u32, RuleKind, Vec<u64>)> = db
        .guards
        .iter()
        .map(|(p, g)| (p.clone(), g.by, g.ops, g.kind, g.members.clone()))
        .collect();
    drop(db);
    let mut out = String::new();
    for (path, by, ops, kind, members) in entries {
        let _ = write!(out, "{}\tops=", path);
        let mut first = true;
        for (bit, name) in OP_NAMES.iter().enumerate() {
            if ops & (1 << bit) != 0 {
                let _ = write!(out, "{}{}", if first { "" } else { "," }, name);
                first = false;
            }
        }
        let _ = write!(out, "\trule={}\tmembers=", kind_text(kind));
        for (i, m) in members.iter().enumerate() {
            let name = name_of(*m).unwrap_or_else(|| format!("{:#x}", m));
            let _ = write!(out, "{}{}", if i == 0 { "" } else { "," }, name);
        }
        let _ = writeln!(
            out,
            "\tby={}",
            name_of(by).unwrap_or_else(|| format!("{:#x}", by))
        );
    }
    out
}

pub fn parse_ops(text: &str) -> Option<u32> {
    let mut ops = 0;
    for word in text.split(',').filter(|w| !w.is_empty()) {
        if word == "all" {
            ops |= OP_READ | OP_WRITE | OP_CREATE | OP_DELETE;
            continue;
        }
        let bit = OP_NAMES.iter().position(|n| *n == word)?;
        ops |= 1 << bit;
    }
    (ops != 0).then_some(ops)
}

pub fn parse_rule(text: &str) -> Option<RuleKind> {
    match text {
        "any" | "sole" => Some(RuleKind::Any),
        "all" => Some(RuleKind::All),
        _ => text
            .parse::<u8>()
            .ok()
            .filter(|k| *k > 0)
            .map(RuleKind::Threshold),
    }
}
