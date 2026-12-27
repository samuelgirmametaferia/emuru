//! Agents: programs that act for somebody, inside limits that somebody wrote.
//!
//! An agent is a principal (`KIND_AGENT`) created by a sponsor from a grant
//! text. Nothing is implied: a file, a program, a network peer or a robot
//! topic the text does not name is refused, and what the sponsor could not do
//! itself is refused as well (guards see `[agent, sponsor]`, never the
//! sponsor's elevated form). Grants live in memory only, so an agent does not
//! outlive a reboot unless somebody starts it again.
//!
//! The checks sit where authority is *acquired* (open, spawn, connect, map),
//! not where it is used, so ordinary processes pay one null-pointer test and
//! an agent's data path pays nothing extra. The exception is deliberate:
//! every command to an actuator is checked, in `topic.rs`.
//!
//! Grant text, one grant per line (or `;`-separated):
//!
//! ```text
//! files PATH read,write,create,delete
//! run /system/bin/NAME
//! connect 10.0.2.2:8080
//! listen 7700
//! subscribe /arm/*
//! publish /arm/cmd min=-1.5,-0.6 max=1.5,1.2 rate=0.8 hz=100 lease=200 mode=clamp|refuse|shadow
//! budget cpu=5000 memory=64 spawns=8 write=1048576
//! expires 600
//! ```
//!
//! An agent that needs more may *ask*: it names one grant and says why, and
//! its sponsor answers. Allowing adds exactly the line the sponsor was shown.
//!
//! Numbers on `publish` are decimal and are held as signed millionths: the
//! kernel compares integers, so there is no NaN to slip through a limit.

use crate::ark::identity::{self as id, KIND_AGENT};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;
use core::sync::atomic::{AtomicPtr, AtomicU32, AtomicU64, Ordering};

pub const MAX_AXES: usize = 8;
const MAX_AGENTS: usize = 256;
/// No limit written: the widest range the fixed-point command can express.
pub const UNLIMITED: i64 = i64::MAX;

pub const ACTIVE: u32 = 0;
pub const EXHAUSTED: u32 = 1;
pub const REVOKED: u32 = 2;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Mode {
    /// Bring the command inside the envelope and deliver it.
    Clamp,
    /// Deliver only commands that are already inside.
    Refuse,
    /// Never reach the actuator: commands go to `<topic>.shadow`.
    Shadow,
}

/// What a holder may ask of an actuator. Millionths of a unit.
#[derive(Clone, Copy, Debug)]
pub struct Envelope {
    pub min: [i64; MAX_AXES],
    pub max: [i64; MAX_AXES],
    /// Largest change per second.
    pub rate: [i64; MAX_AXES],
    pub min_interval_us: u64,
    pub lease_us: u64,
}

impl Envelope {
    pub const OPEN: Self = Self {
        min: [-UNLIMITED; MAX_AXES],
        max: [UNLIMITED; MAX_AXES],
        rate: [UNLIMITED; MAX_AXES],
        min_interval_us: 0,
        lease_us: 0,
    };

    /// The tighter of two envelopes, axis by axis. Authority only narrows.
    pub fn intersect(&self, other: &Self) -> Self {
        let mut out = *self;
        for axis in 0..MAX_AXES {
            out.min[axis] = self.min[axis].max(other.min[axis]);
            out.max[axis] = self.max[axis].min(other.max[axis]);
            out.rate[axis] = self.rate[axis].min(other.rate[axis]);
        }
        out.min_interval_us = self.min_interval_us.max(other.min_interval_us);
        out.lease_us = match (self.lease_us, other.lease_us) {
            (0, lease) | (lease, 0) => lease,
            (a, b) => a.min(b),
        };
        out
    }
}

pub struct TopicGrant {
    pub pattern: String,
    pub publish: bool,
    pub mode: Mode,
    pub envelope: Envelope,
}

struct FileGrant {
    path: String,
    ops: u32,
    /// How often this line has said yes, so a sponsor can see what is used.
    used: AtomicU64,
}

/// What a grant text names. Never changed once published: more authority is
/// another `Grants` in front, so checks take no lock.
#[derive(Default)]
struct Grants {
    files: Vec<FileGrant>,
    programs: Vec<(String, AtomicU64)>,
    connect: Vec<([u8; 4], u16)>,
    listen: Vec<u16>,
    topics: Vec<TopicGrant>,
    older: Option<&'static Grants>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Answer {
    Waiting,
    Allowed,
    Refused,
}

struct Request {
    grant: String,
    reason: String,
    answer: Answer,
}

const MAX_REQUEST: usize = 240;
/// Refusals kept per agent for its sponsor to read.
const MAX_REFUSALS: usize = 8;
/// Amendments are never freed, so an agent may be given only so many.
const MAX_AMENDMENTS: u64 = 32;

pub struct Agent {
    pub id: u64,
    pub name: String,
    pub sponsor: u64,
    pub created_us: u64,
    /// 0: until revoked.
    pub expires_us: u64,
    /// Newest first.
    grants: AtomicPtr<Grants>,
    request: IrqSafeSpinlock<Option<Request>>,
    /// The latest refusals, in the words written to the audit log.
    refusals: IrqSafeSpinlock<Vec<String>>,
    amendments: AtomicU64,
    cpu_limit_us: u64,
    memory_limit: u64,
    spawn_limit: u64,
    write_limit: u64,
    state: AtomicU32,
    pub cpu_us: AtomicU64,
    /// CPU time of this agent's processes that have already exited.
    pub cpu_finished_us: AtomicU64,
    pub memory: AtomicU64,
    pub spawns: AtomicU64,
    pub written: AtomicU64,
    pub commands: AtomicU64,
    pub clamped: AtomicU64,
    pub refused: AtomicU64,
    pub denied: AtomicU64,
}

static AGENTS: IrqSafeSpinlock<Vec<&'static Agent>> = IrqSafeSpinlock::new(Vec::new());
static NEXT_SERIAL: AtomicU64 = AtomicU64::new(1);
/// Agents still running; the budget sweep costs one load when this is zero.
static LIVE: AtomicU64 = AtomicU64::new(0);

impl Agent {
    pub fn state(&self) -> u32 {
        self.state.load(Ordering::Acquire)
    }

    pub fn active(&self) -> bool {
        self.state() == ACTIVE
    }

    fn grants(&self) -> impl Iterator<Item = &'static Grants> {
        // Published grants are leaked, so the reference outlives any reader.
        let newest = unsafe { self.grants.load(Ordering::Acquire).as_ref() };
        core::iter::successors(newest, |grants| grants.older)
    }

    /// Puts one grant, and the agent's reason for wanting it, to the sponsor.
    pub fn ask(&self, grant: &str, reason: &str) -> Result<(), &'static str> {
        let grant = grant.trim();
        if grant.is_empty() || grant.len() > MAX_REQUEST || reason.len() > MAX_REQUEST {
            return Err("agent: ask for one grant, and give a short reason");
        }
        // One printable line, so what the sponsor reads is all there is.
        if !grant
            .bytes()
            .chain(reason.bytes())
            .all(|b| (b' '..=b'~').contains(&b))
            || grant.contains([';', '#'])
        {
            return Err("agent: a request is one line of plain text");
        }
        parse_amendment(grant)?;
        let mut request = self.request.lock();
        if request
            .as_ref()
            .is_some_and(|r| r.answer == Answer::Waiting)
        {
            return Err("agent: a request is already waiting for an answer");
        }
        *request = Some(Request {
            grant: String::from(grant),
            reason: String::from(reason),
            answer: Answer::Waiting,
        });
        Ok(())
    }

    pub fn answer_text(&self) -> &'static str {
        match self.request.lock().as_ref().map(|r| r.answer) {
            None => "none",
            Some(Answer::Waiting) => "waiting",
            Some(Answer::Allowed) => "allowed",
            Some(Answer::Refused) => "refused",
        }
    }

    /// The sponsor's answer. `grant` must be the line that was shown, so an
    /// agent cannot swap the request while a person is reading it.
    pub fn answer(&self, grant: &str, allow: bool) -> Result<(), &'static str> {
        let mut request = self.request.lock();
        let Some(pending) = request
            .as_mut()
            .filter(|r| r.answer == Answer::Waiting && r.grant == grant)
        else {
            return Err("agent: that request is no longer waiting");
        };
        if allow {
            if !self.active() {
                return Err("agent: already ended");
            }
            if self.amendments.fetch_add(1, Ordering::AcqRel) >= MAX_AMENDMENTS {
                return Err("agent: too many additions; start it again with a wider grant");
            }
            let mut added = parse_amendment(&pending.grant)?;
            // The request lock serialises writers; readers see old or new.
            added.older = unsafe { self.grants.load(Ordering::Acquire).as_ref() };
            self.grants
                .store(Box::into_raw(Box::new(added)), Ordering::Release);
        }
        pending.answer = if allow {
            Answer::Allowed
        } else {
            Answer::Refused
        };
        Ok(())
    }

    fn deny(&self, what: &str) {
        self.denied.fetch_add(1, Ordering::Relaxed);
        {
            let mut kept = self.refusals.lock();
            if kept.len() == MAX_REFUSALS {
                kept.remove(0);
            }
            kept.push(String::from(what));
        }
        id::audit(self.id, crate::process::current_pid(), false, what);
    }

    /// File operations `ops` on `path`, against the grant text alone. Guards
    /// are checked separately, as the agent and its unelevated sponsor.
    pub fn permits_path(&self, path: &str, ops: u32) -> bool {
        if !self.active() {
            return false;
        }
        let Some(key) = id::normalize(path) else {
            // Not a canonical path ("..", "//"). Refused, and on the record:
            // this is what probing for a way around a grant looks like.
            self.deny(&format!("file {} {}", ops_text(ops), path));
            return false;
        };
        let grant = self.grants().flat_map(|g| &g.files).find(|g| {
            ops & !g.ops == 0
                && (key == g.path
                    || g.path == "/"
                    || key
                        .strip_prefix(g.path.as_str())
                        .is_some_and(|rest| rest.starts_with('/')))
        });
        let allowed = grant.is_some();
        if let Some(grant) = grant {
            grant.used.fetch_add(1, Ordering::Relaxed);
        } else {
            self.deny(&format!("file {} {}", ops_text(ops), path));
        }
        allowed
    }

    pub fn charge_write(&self, bytes: u64) -> bool {
        let total = self.written.fetch_add(bytes, Ordering::AcqRel) + bytes;
        if total > self.write_limit {
            self.written.fetch_sub(bytes, Ordering::AcqRel);
            self.deny("budget: file writes");
            return false;
        }
        true
    }

    pub fn permits_program(&self, path: &str) -> bool {
        let grant = self
            .active()
            .then(|| self.grants().flat_map(|g| &g.programs).find(|p| p.0 == path))
            .flatten();
        let Some(grant) = grant else {
            self.deny(&format!("run {}", path));
            return false;
        };
        grant.1.fetch_add(1, Ordering::Relaxed);
        if self.spawns.fetch_add(1, Ordering::AcqRel) >= self.spawn_limit {
            self.deny("budget: spawns");
            return false;
        }
        true
    }

    pub fn permits_connect(&self, address: [u8; 4], port: u16) -> bool {
        let ok = self.active()
            && self
                .grants()
                .flat_map(|g| &g.connect)
                .any(|(a, p)| *a == address && *p == port);
        if !ok {
            let [a, b, c, d] = address;
            self.deny(&format!("connect {}.{}.{}.{}:{}", a, b, c, d, port));
        }
        ok
    }

    pub fn permits_listen(&self, port: u16) -> bool {
        let ok = self.active() && self.grants().any(|g| g.listen.contains(&port));
        if !ok {
            self.deny(&format!("listen {}", port));
        }
        ok
    }

    pub fn charge_memory(&self, bytes: u64) -> bool {
        let total = self.memory.fetch_add(bytes, Ordering::AcqRel) + bytes;
        if total > self.memory_limit {
            self.memory.fetch_sub(bytes, Ordering::AcqRel);
            self.deny("budget: memory");
            return false;
        }
        true
    }

    pub fn release_memory(&self, bytes: u64) {
        let _ = self
            .memory
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |used| {
                Some(used.saturating_sub(bytes))
            });
    }

    /// The grant that lets this agent open `topic` in the given direction.
    pub fn topic_grant(&'static self, topic: &str, publish: bool) -> Option<&'static TopicGrant> {
        let found = self
            .active()
            .then(|| {
                self.grants()
                    .flat_map(|g| &g.topics)
                    .find(|g| (g.publish || !publish) && matches(&g.pattern, topic))
            })
            .flatten();
        if found.is_none() {
            self.deny(&format!(
                "{} {}",
                if publish { "publish" } else { "subscribe" },
                topic
            ));
        }
        found
    }
}

fn matches(pattern: &str, name: &str) -> bool {
    match pattern.strip_suffix('*') {
        Some(prefix) => name.starts_with(prefix),
        None => pattern == name,
    }
}

fn ops_text(ops: u32) -> String {
    let mut out = String::new();
    for (bit, name) in [
        (id::OP_READ, "read"),
        (id::OP_WRITE, "write"),
        (id::OP_CREATE, "create"),
        (id::OP_DELETE, "delete"),
    ] {
        if ops & bit != 0 {
            if !out.is_empty() {
                out.push(',');
            }
            out.push_str(name);
        }
    }
    out
}

/// "-1.57" to -1_570_000. Integers only; more than six decimals is an error
/// rather than a silent rounding of somebody's safety limit.
pub fn parse_micro(text: &str) -> Option<i64> {
    let (negative, digits) = match text.strip_prefix('-') {
        Some(rest) => (true, rest),
        None => (false, text),
    };
    let (whole, fraction) = digits.split_once('.').unwrap_or((digits, ""));
    if whole.is_empty()
        || fraction.len() > 6
        || !digits.bytes().all(|b| b.is_ascii_digit() || b == b'.')
    {
        return None;
    }
    let mut value = whole.parse::<i64>().ok()?.checked_mul(1_000_000)?;
    let mut scale = 100_000;
    for digit in fraction.bytes() {
        if digit == b'.' {
            return None;
        }
        value = value.checked_add((digit - b'0') as i64 * scale)?;
        scale /= 10;
    }
    Some(if negative { -value } else { value })
}

pub fn write_micro(out: &mut String, value: i64) {
    let size = value.unsigned_abs();
    if value < 0 {
        out.push('-');
    }
    let _ = write!(out, "{}", size / 1_000_000);
    let (mut rest, mut width) = (size % 1_000_000, 6);
    if rest != 0 {
        while rest % 10 == 0 {
            rest /= 10;
            width -= 1;
        }
        let _ = write!(out, ".{:0width$}", rest);
    }
}

/// One value for every axis, or a comma-separated value per axis.
fn parse_axes(text: &str, out: &mut [i64; MAX_AXES]) -> Result<(), &'static str> {
    let mut count = 0;
    let mut last = 0;
    for part in text.split(',') {
        if count == MAX_AXES {
            return Err("agent: at most 8 axes");
        }
        last =
            parse_micro(part).ok_or("agent: limits are decimal numbers with at most 6 decimals")?;
        out[count] = last;
        count += 1;
    }
    if count == 1 {
        out.fill(last);
    }
    Ok(())
}

fn parse_host(text: &str) -> Option<([u8; 4], u16)> {
    let (host, port) = text.split_once(':')?;
    let mut address = [0u8; 4];
    let mut parts = host.split('.');
    for byte in address.iter_mut() {
        *byte = parts.next()?.parse().ok()?;
    }
    if parts.next().is_some() {
        return None;
    }
    Some((address, port.parse().ok().filter(|p| *p != 0)?))
}

/// A request may name what may be used, never how much or for how long.
fn parse_amendment(line: &str) -> Result<Grants, &'static str> {
    let verb = line.split_ascii_whitespace().next().unwrap_or("");
    if !matches!(
        verb,
        "files" | "run" | "connect" | "listen" | "subscribe" | "publish"
    ) {
        return Err("agent: ask for files, run, connect, listen, subscribe or publish");
    }
    parse("request", 0, line).map(|(_, grants)| grants)
}

fn parse(name: &str, sponsor: u64, text: &str) -> Result<(Agent, Grants), &'static str> {
    let mut grants = Grants::default();
    let now = crate::sleep::now_us();
    let mut agent = Agent {
        id: KIND_AGENT << 56 | NEXT_SERIAL.fetch_add(1, Ordering::Relaxed),
        name: String::from(name),
        sponsor,
        created_us: now,
        expires_us: 0,
        grants: AtomicPtr::new(core::ptr::null_mut()),
        request: IrqSafeSpinlock::new(None),
        refusals: IrqSafeSpinlock::new(Vec::new()),
        amendments: AtomicU64::new(0),
        cpu_limit_us: 60_000_000,
        memory_limit: 64 << 20,
        spawn_limit: 0,
        write_limit: 16 << 20,
        state: AtomicU32::new(ACTIVE),
        cpu_us: AtomicU64::new(0),
        cpu_finished_us: AtomicU64::new(0),
        memory: AtomicU64::new(0),
        spawns: AtomicU64::new(0),
        written: AtomicU64::new(0),
        commands: AtomicU64::new(0),
        clamped: AtomicU64::new(0),
        refused: AtomicU64::new(0),
        denied: AtomicU64::new(0),
    };
    for line in text.split(['\n', ';']) {
        let line = line.split('#').next().unwrap_or("").trim();
        let mut words = line.split_ascii_whitespace();
        let Some(verb) = words.next() else { continue };
        // `name`, `program` and `args` belong to the tool that reads the file.
        if matches!(verb, "name" | "program" | "args" | "about") {
            continue;
        }
        let subject = words.next().ok_or("agent: a grant names what it grants")?;
        match verb {
            "files" => grants.files.push(FileGrant {
                path: id::normalize(subject).ok_or("agent: file grants are absolute paths")?,
                ops: id::parse_ops(words.next().unwrap_or("read")).ok_or("agent: file operations are read,write,create,delete")?,
                used: AtomicU64::new(0),
            }),
            "run" => grants.programs.push((String::from(subject), AtomicU64::new(0))),
            "connect" => grants.connect.push(parse_host(subject).ok_or("agent: connect takes ADDRESS:PORT")?),
            "listen" => grants.listen.push(subject.parse().map_err(|_| "agent: listen takes a port")?),
            "expires" => {
                let seconds: u64 = subject.parse().map_err(|_| "agent: expires takes seconds")?;
                agent.expires_us = now.saturating_add(seconds.saturating_mul(1_000_000));
            }
            "budget" => {
                for field in core::iter::once(subject).chain(words.by_ref()) {
                    let (key, value) = field.split_once('=').ok_or("agent: budgets are written key=number")?;
                    let value: u64 = value.parse().map_err(|_| "agent: budgets are whole numbers")?;
                    match key {
                        "cpu" => agent.cpu_limit_us = value.saturating_mul(1000),
                        "memory" => agent.memory_limit = value.saturating_mul(1 << 20),
                        "spawns" => agent.spawn_limit = value,
                        "write" => agent.write_limit = value,
                        _ => return Err("agent: budgets are cpu, memory, spawns and write"),
                    }
                }
            }
            "subscribe" | "publish" => {
                let mut grant = TopicGrant {
                    pattern: String::from(subject),
                    publish: verb == "publish",
                    mode: Mode::Clamp,
                    envelope: Envelope::OPEN,
                };
                for field in words.by_ref() {
                    let (key, value) = field.split_once('=').ok_or("agent: topic limits are written key=value")?;
                    let number = || value.parse::<u64>().ok().filter(|v| *v != 0).ok_or("agent: hz and lease are positive whole numbers");
                    match key {
                        "min" => parse_axes(value, &mut grant.envelope.min)?,
                        "max" => parse_axes(value, &mut grant.envelope.max)?,
                        "rate" => parse_axes(value, &mut grant.envelope.rate)?,
                        "hz" => grant.envelope.min_interval_us = 1_000_000 / number()?,
                        "lease" => grant.envelope.lease_us = number()?.saturating_mul(1000),
                        "mode" => {
                            grant.mode = match value {
                                "clamp" => Mode::Clamp,
                                "refuse" => Mode::Refuse,
                                "shadow" => Mode::Shadow,
                                _ => return Err("agent: mode is clamp, refuse or shadow"),
                            }
                        }
                        _ => return Err("agent: topic limits are min, max, rate, hz, lease and mode"),
                    }
                }
                if (0..MAX_AXES).any(|a| grant.envelope.min[a] > grant.envelope.max[a] || grant.envelope.rate[a] < 0) {
                    return Err("agent: an envelope's min is above its max");
                }
                grants.topics.push(grant);
            }
            _ => return Err("agent: grants are files, run, connect, listen, subscribe, publish, budget and expires"),
        }
        if words.next().is_some() {
            return Err("agent: unexpected text after a grant");
        }
    }
    Ok((agent, grants))
}

pub fn create(name: &str, sponsor: u64, text: &str) -> Result<&'static Agent, &'static str> {
    if name.is_empty()
        || name.len() > 32
        || !name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
    {
        return Err("agent: names are 1-32 letters, digits, - and _");
    }
    if name == "system" || id::find(name).is_some() {
        return Err("agent: that name belongs to a person");
    }
    let (agent, grants) = parse(name, sponsor, text)?;
    let mut agents = AGENTS.lock();
    if agents.iter().any(|a| a.name == name && a.active()) {
        return Err("agent: an agent with that name is running; revoke it first");
    }
    if agents.len() >= MAX_AGENTS {
        return Err("agent: too many agents since boot");
    }
    // Records are never freed: processes and publishers keep plain pointers
    // to them, and the audit trail must be able to name an agent for as long
    // as the machine is up. MAX_AGENTS bounds the cost.
    agent
        .grants
        .store(Box::into_raw(Box::new(grants)), Ordering::Release);
    let agent: &'static Agent = Box::leak(Box::new(agent));
    agents.push(agent);
    LIVE.fetch_add(1, Ordering::AcqRel);
    Ok(agent)
}

pub fn get(principal: u64) -> Option<&'static Agent> {
    if id::kind_of(principal) != KIND_AGENT {
        return None;
    }
    AGENTS.lock().iter().copied().find(|a| a.id == principal)
}

/// The newest agent with that name (older ones are finished).
pub fn find(name: &str) -> Option<&'static Agent> {
    AGENTS.lock().iter().rev().copied().find(|a| a.name == name)
}

/// Ends an agent. Order matters: the state flips first, so no command is
/// accepted after this point on any CPU; then every actuator it was holding
/// is told to hold still; then its processes are ended. Returns the number of
/// actuators that were stopped.
pub fn end(agent: &'static Agent, state: u32) -> Result<usize, &'static str> {
    let started = crate::scheduler::executor::read_tsc();
    if agent
        .state
        .compare_exchange(ACTIVE, state, Ordering::AcqRel, Ordering::Acquire)
        .is_err()
    {
        return Err("agent: already ended");
    }
    LIVE.fetch_sub(1, Ordering::AcqRel);
    let stopped = crate::topic::release_agent(agent.id);
    let cycles = crate::scheduler::executor::read_tsc().wrapping_sub(started);
    crate::serial_log!(
        "agent: {} ended; {} actuator(s) told to hold within {} ns",
        agent.name,
        stopped,
        cycles * 1000 / crate::scheduler::cycles_per_us().max(1)
    );
    for process in crate::process::identities() {
        if process.session == agent.id {
            let _ = crate::process::request_termination(process.pid);
        }
    }
    Ok(stopped)
}

/// Budget and expiry enforcement, from CPU 0's timer about 20 times a second.
/// Sampling keeps the context switch free of agent bookkeeping; an agent can
/// overrun its CPU budget by at most one sample.
pub fn sweep() {
    if LIVE.load(Ordering::Acquire) == 0 {
        return;
    }
    let Some(agents) = AGENTS
        .try_lock()
        .map(|a| a.iter().copied().filter(|a| a.active()).collect::<Vec<_>>())
    else {
        return;
    };
    let now = crate::sleep::now_us();
    let processes = crate::process::identities();
    for agent in agents {
        let mut running = agent.cpu_finished_us.load(Ordering::Acquire);
        for process in processes.iter().filter(|p| p.session == agent.id) {
            running += crate::process::cpu_time_us(process.pid);
        }
        let used = agent
            .cpu_us
            .fetch_max(running, Ordering::AcqRel)
            .max(running);
        let reason = if used > agent.cpu_limit_us {
            "agent ended: cpu budget spent"
        } else if agent.expires_us != 0 && now > agent.expires_us {
            "agent ended: grant expired"
        } else {
            continue;
        };
        if end(agent, EXHAUSTED).is_ok() {
            id::audit(agent.id, 0, false, reason);
        }
    }
}

pub fn list() -> String {
    let agents: Vec<&'static Agent> = AGENTS.lock().clone();
    let mut out = String::new();
    for a in agents {
        let _ = writeln!(
            out,
            "{}\t{}\t{}\tasking={} commands={} clamped={} refused={} denied={} cpu_ms={}/{} memory_kb={}/{}",
            a.name,
            match a.state() {
                ACTIVE => "active",
                EXHAUSTED => "ended",
                _ => "revoked",
            },
            id::name_of(a.sponsor).unwrap_or_else(|| String::from("?")),
            a.request.lock().as_ref().is_some_and(|r| r.answer == Answer::Waiting) as u8,
            a.commands.load(Ordering::Relaxed),
            a.clamped.load(Ordering::Relaxed),
            a.refused.load(Ordering::Relaxed),
            a.denied.load(Ordering::Relaxed),
            a.cpu_us.load(Ordering::Relaxed) / 1000,
            a.cpu_limit_us / 1000,
            a.memory.load(Ordering::Relaxed) / 1024,
            a.memory_limit / 1024,
        );
    }
    out
}

pub fn describe(a: &Agent) -> String {
    let mut out = format!(
        "name={}\nsponsor={}\nstate={}\n",
        a.name,
        id::name_of(a.sponsor).unwrap_or_else(|| String::from("?")),
        match a.state() {
            ACTIVE => "active",
            EXHAUSTED => "ended",
            _ => "revoked",
        }
    );
    if let Some(r) = a
        .request
        .lock()
        .as_ref()
        .filter(|r| r.answer == Answer::Waiting)
    {
        let _ = write!(out, "asks={}\nreason={}\n", r.grant, r.reason);
    }
    for g in a.grants() {
        for f in &g.files {
            let _ = writeln!(out, "files {} {}", f.path, ops_text(f.ops));
        }
        for p in &g.programs {
            let _ = writeln!(out, "run {}", p.0);
        }
        for (h, p) in &g.connect {
            let _ = writeln!(out, "connect {}.{}.{}.{}:{}", h[0], h[1], h[2], h[3], p);
        }
        for p in &g.listen {
            let _ = writeln!(out, "listen {}", p);
        }
        for t in &g.topics {
            let _ = write!(
                out,
                "{} {}",
                if t.publish { "publish" } else { "subscribe" },
                t.pattern
            );
            if t.publish {
                for (key, values, open) in [
                    ("min", &t.envelope.min, -UNLIMITED),
                    ("max", &t.envelope.max, UNLIMITED),
                    ("rate", &t.envelope.rate, UNLIMITED),
                ] {
                    if values.iter().any(|v| *v != open) {
                        let _ = write!(out, " {}=", key);
                        let n = values.iter().rposition(|v| *v != open).map_or(0, |i| i + 1);
                        let n = if values[..n].iter().all(|v| *v == values[0]) {
                            1
                        } else {
                            n
                        };
                        for (i, v) in values[..n].iter().enumerate() {
                            if i > 0 {
                                out.push(',');
                            }
                            write_micro(&mut out, *v);
                        }
                    }
                }
                if t.envelope.min_interval_us != 0 {
                    let _ = write!(out, " hz={}", 1_000_000 / t.envelope.min_interval_us);
                }
                if t.envelope.lease_us != 0 {
                    let _ = write!(out, " lease={}", t.envelope.lease_us / 1000);
                }
                let _ = write!(
                    out,
                    " mode={}",
                    match t.mode {
                        Mode::Clamp => "clamp",
                        Mode::Refuse => "refuse",
                        Mode::Shadow => "shadow",
                    }
                );
            }
            out.push('\n');
        }
    }
    let _ = writeln!(
        out,
        "budget cpu={} memory={} spawns={} write={}",
        a.cpu_limit_us / 1000,
        a.memory_limit >> 20,
        a.spawn_limit,
        a.write_limit
    );
    // What the grant has been used for, and what was refused. Appended after
    // the grant itself, which readers of this text stop at.
    for g in a.grants() {
        for f in &g.files {
            let used = f.used.load(Ordering::Relaxed);
            if used != 0 {
                let _ = writeln!(out, "used {} files {} {}", used, f.path, ops_text(f.ops));
            }
        }
        for p in &g.programs {
            let used = p.1.load(Ordering::Relaxed);
            if used != 0 {
                let _ = writeln!(out, "used {} run {}", used, p.0);
            }
        }
    }
    let kept = a.refusals.lock();
    let first = a.denied.load(Ordering::Relaxed).saturating_sub(kept.len() as u64);
    for (i, what) in kept.iter().enumerate() {
        let _ = writeln!(out, "denied {} {}", first + i as u64 + 1, what);
    }
    out
}
