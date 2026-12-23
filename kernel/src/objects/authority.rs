//! Deterministic capability authority core.
//!
//! Policy evaluation is deliberately kept off the operation fast path. The
//! control plane evaluates an explicit ownership rule and installs a capability;
//! use of that capability is a direct slot lookup plus fixed atomic checks.

use crate::objects::EmuruHandle;
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::vec::Vec;
use core::marker::PhantomData;
use core::ptr;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};

const RETIRED_BIT: u64 = 1 << 63;
const EPOCH_MASK: u64 = !RETIRED_BIT;
const OPERATION_COUNT: usize = 256;
const CAP_INDEX_MASK: u64 = 0x00ff_ffff;
const CAP_GENERATION_MASK: u64 = 0xffff_ffffff;

/// Stable identity of a user, kernel domain, service, application, driver, or group.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)]
#[repr(transparent)]
pub struct PrincipalId(u64);

impl PrincipalId {
    pub const fn new(raw: u64) -> Option<Self> {
        if raw == 0 {
            None
        } else {
            Some(Self(raw))
        }
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

/// Stable identifier of a compiled policy. Zero is reserved as invalid.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct PolicyId(u64);

impl PolicyId {
    pub const fn new(raw: u64) -> Option<Self> {
        if raw == 0 {
            None
        } else {
            Some(Self(raw))
        }
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

/// The exact operation whose ownership rule is being evaluated.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct OperationId(u8);

impl OperationId {
    pub const fn new(raw: u8) -> Self {
        Self(raw)
    }
    pub const fn index(self) -> usize {
        self.0 as usize
    }
}

/// Rights are opaque to the authority core. Callers must specify the exact bits
/// required for every operation; the kernel never infers them from object type.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct Rights(u64);

impl Rights {
    pub const NONE: Self = Self(0);
    pub const fn from_bits(bits: u64) -> Self {
        Self(bits)
    }
    pub const fn bits(self) -> u64 {
        self.0
    }
    pub const fn contains(self, required: Self) -> bool {
        (self.0 & required.0) == required.0
    }
}

impl core::ops::BitOr for Rights {
    type Output = Self;
    fn bitor(self, rhs: Self) -> Self::Output {
        Self(self.0 | rhs.0)
    }
}

/// Bitset of members in one immutable ownership set. Large organizations should
/// be represented by a group principal rather than expanding the hot policy rule.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(transparent)]
pub struct OwnerMask(u64);

impl OwnerMask {
    pub const NONE: Self = Self(0);
    pub const fn bits(self) -> u64 {
        self.0
    }
}

impl core::ops::BitOr for OwnerMask {
    type Output = Self;
    fn bitor(self, rhs: Self) -> Self::Output {
        Self(self.0 | rhs.0)
    }
}

/// Immutable, explicitly ordered set of at most 64 co-owners.
pub struct OwnershipSet {
    owners: Box<[PrincipalId]>,
    full_mask: OwnerMask,
}

impl OwnershipSet {
    pub fn new(owners: &[PrincipalId]) -> Result<Self, AuthorityError> {
        if owners.is_empty() || owners.len() > 64 {
            return Err(AuthorityError::InvalidOwnershipSet);
        }
        for (index, owner) in owners.iter().enumerate() {
            if owners[..index].contains(owner) {
                return Err(AuthorityError::DuplicateOwner);
            }
        }
        let full_mask = if owners.len() == 64 {
            u64::MAX
        } else {
            (1u64 << owners.len()) - 1
        };
        Ok(Self {
            owners: owners.into(),
            full_mask: OwnerMask(full_mask),
        })
    }

    pub fn owner_mask(&self, owner: PrincipalId) -> Result<OwnerMask, AuthorityError> {
        self.owners
            .iter()
            .position(|candidate| *candidate == owner)
            .map(|index| OwnerMask(1u64 << index))
            .ok_or(AuthorityError::NotAnOwner)
    }

    /// Resolves authenticated approvals on the control path. Duplicate approvals
    /// collapse to one bit and can never satisfy a threshold twice.
    pub fn approval_mask(&self, approvals: &[PrincipalId]) -> Result<OwnerMask, AuthorityError> {
        let mut mask = 0u64;
        for approval in approvals {
            mask |= self.owner_mask(*approval)?.bits();
        }
        Ok(OwnerMask(mask))
    }

    pub const fn all_owners(&self) -> OwnerMask {
        self.full_mask
    }
    pub fn len(&self) -> usize {
        self.owners.len()
    }
    pub fn owner_at(&self, index: usize) -> Option<PrincipalId> {
        self.owners.get(index).copied()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ApprovalRule {
    Sole(OwnerMask),
    AnyOf(OwnerMask),
    AllOf(OwnerMask),
    Threshold { eligible: OwnerMask, required: u8 },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CompiledRule {
    Unspecified,
    Sole(u64),
    AnyOf(u64),
    AllOf(u64),
    Threshold { eligible: u64, required: u8 },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PolicyDenial {
    RuleUnspecified,
    InsufficientApprovals,
}

/// Unforgeable control-path proof that a specific immutable policy approved an
/// operation. Fields are private so ordinary kernel code cannot synthesize it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PolicyPermit {
    policy: PolicyId,
    operation: OperationId,
}

impl PolicyPermit {
    pub const fn policy(self) -> PolicyId {
        self.policy
    }
    pub const fn operation(self) -> OperationId {
        self.operation
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RuleDescription {
    Unspecified,
    Sole { owner: OwnerMask },
    AnyOf { eligible: OwnerMask },
    AllOf { required: OwnerMask },
    Threshold { eligible: OwnerMask, required: u8 },
}

/// Dense, immutable-at-use policy. Operation lookup and evaluation are O(1).
/// Construction is intentionally heavier and validates every installed rule.
pub struct CompiledPolicy {
    id: PolicyId,
    owner_mask: u64,
    rules: Box<[CompiledRule]>,
}

impl CompiledPolicy {
    pub fn new(id: PolicyId, owners: &OwnershipSet) -> Self {
        let rules = alloc::vec![CompiledRule::Unspecified; OPERATION_COUNT].into_boxed_slice();
        Self {
            id,
            owner_mask: owners.all_owners().bits(),
            rules,
        }
    }

    pub fn set_rule(
        &mut self,
        operation: OperationId,
        rule: ApprovalRule,
    ) -> Result<(), AuthorityError> {
        let compiled = match rule {
            ApprovalRule::Sole(mask) => {
                self.validate_mask(mask, true)?;
                CompiledRule::Sole(mask.bits())
            }
            ApprovalRule::AnyOf(mask) => {
                self.validate_mask(mask, false)?;
                CompiledRule::AnyOf(mask.bits())
            }
            ApprovalRule::AllOf(mask) => {
                self.validate_mask(mask, false)?;
                CompiledRule::AllOf(mask.bits())
            }
            ApprovalRule::Threshold { eligible, required } => {
                self.validate_mask(eligible, false)?;
                let available = eligible.bits().count_ones() as u8;
                if required == 0 || required > available {
                    return Err(AuthorityError::InvalidThreshold);
                }
                CompiledRule::Threshold {
                    eligible: eligible.bits(),
                    required,
                }
            }
        };
        self.rules[operation.index()] = compiled;
        Ok(())
    }

    #[inline]
    pub fn evaluate(
        &self,
        operation: OperationId,
        authenticated_approvals: OwnerMask,
    ) -> Result<(), PolicyDenial> {
        let approvals = authenticated_approvals.bits() & self.owner_mask;
        let allowed = match self.rules[operation.index()] {
            CompiledRule::Unspecified => return Err(PolicyDenial::RuleUnspecified),
            CompiledRule::Sole(owner) => approvals & owner == owner,
            CompiledRule::AnyOf(eligible) => approvals & eligible != 0,
            CompiledRule::AllOf(required) => approvals & required == required,
            CompiledRule::Threshold { eligible, required } => {
                (approvals & eligible).count_ones() >= required as u32
            }
        };
        if allowed {
            Ok(())
        } else {
            Err(PolicyDenial::InsufficientApprovals)
        }
    }

    /// Evaluates ownership once and emits the proof required by capability
    /// issuance. The operation fast path never evaluates this policy again.
    pub fn approve(
        &self,
        operation: OperationId,
        authenticated_approvals: OwnerMask,
    ) -> Result<PolicyPermit, PolicyDenial> {
        self.evaluate(operation, authenticated_approvals)?;
        Ok(PolicyPermit {
            policy: self.id,
            operation,
        })
    }

    pub const fn id(&self) -> PolicyId {
        self.id
    }

    /// Exact control-plane description; there is no hidden fallback rule.
    pub fn describe_rule(&self, operation: OperationId) -> RuleDescription {
        match self.rules[operation.index()] {
            CompiledRule::Unspecified => RuleDescription::Unspecified,
            CompiledRule::Sole(owner) => RuleDescription::Sole {
                owner: OwnerMask(owner),
            },
            CompiledRule::AnyOf(eligible) => RuleDescription::AnyOf {
                eligible: OwnerMask(eligible),
            },
            CompiledRule::AllOf(required) => RuleDescription::AllOf {
                required: OwnerMask(required),
            },
            CompiledRule::Threshold { eligible, required } => RuleDescription::Threshold {
                eligible: OwnerMask(eligible),
                required,
            },
        }
    }

    fn validate_mask(&self, mask: OwnerMask, sole: bool) -> Result<(), AuthorityError> {
        let bits = mask.bits();
        if bits == 0 || bits & !self.owner_mask != 0 {
            return Err(AuthorityError::InvalidOwnerMask);
        }
        if sole && bits.count_ones() != 1 {
            return Err(AuthorityError::InvalidOwnerMask);
        }
        Ok(())
    }
}

/// Long-lived authority sidecar for one object. Capability slots point directly
/// to this stable record, so the caller must keep it alive until all associated
/// capability spaces are destroyed. This requirement is explicit by design.
#[repr(C, align(64))]
pub struct AuthorityRecord {
    object: EmuruHandle,
    policy_id: AtomicU64,
    state_epoch: AtomicU64,
}

unsafe impl Send for AuthorityRecord {}
unsafe impl Sync for AuthorityRecord {}

impl AuthorityRecord {
    pub fn new(
        object: EmuruHandle,
        policy: PolicyId,
        initial_epoch: u64,
    ) -> Result<Self, AuthorityError> {
        if !object.is_valid() || initial_epoch == 0 || initial_epoch > EPOCH_MASK {
            return Err(AuthorityError::InvalidAuthorityRecord);
        }
        Ok(Self {
            object,
            policy_id: AtomicU64::new(policy.get()),
            state_epoch: AtomicU64::new(initial_epoch),
        })
    }

    pub const fn object(&self) -> EmuruHandle {
        self.object
    }

    /// Returns a consistent control-plane snapshot for capability issuance.
    pub fn snapshot(&self) -> Result<AuthoritySnapshot, AuthorityError> {
        loop {
            let before = self.state_epoch.load(Ordering::Acquire);
            if before & RETIRED_BIT != 0 {
                return Err(AuthorityError::ObjectRetired);
            }
            let policy_raw = self.policy_id.load(Ordering::Acquire);
            let after = self.state_epoch.load(Ordering::Acquire);
            if before == after {
                let policy =
                    PolicyId::new(policy_raw).ok_or(AuthorityError::InvalidAuthorityRecord)?;
                return Ok(AuthoritySnapshot {
                    stamp: before,
                    policy,
                });
            }
        }
    }

    /// Invalidates every capability for this object in one atomic operation.
    pub fn revoke_all(&self) -> Result<u64, AuthorityError> {
        loop {
            let current = self.state_epoch.load(Ordering::Acquire);
            if current & RETIRED_BIT != 0 {
                return Err(AuthorityError::ObjectRetired);
            }
            let epoch = current & EPOCH_MASK;
            let next = if epoch == EPOCH_MASK { 1 } else { epoch + 1 };
            if self
                .state_epoch
                .compare_exchange(current, next, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                return Ok(next);
            }
        }
    }

    /// Installs a policy and revokes all capabilities minted under the old one.
    pub fn replace_policy(&self, policy: PolicyId) -> Result<u64, AuthorityError> {
        self.policy_id.store(policy.get(), Ordering::Release);
        self.revoke_all()
    }

    pub fn retire(&self) {
        self.state_epoch.fetch_or(RETIRED_BIT, Ordering::AcqRel);
    }

    /// Whether capabilities naming this object still work.
    pub fn is_live(&self) -> bool {
        self.stamp() & RETIRED_BIT == 0
    }

    #[inline]
    fn stamp(&self) -> u64 {
        self.state_epoch.load(Ordering::Acquire)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AuthoritySnapshot {
    stamp: u64,
    policy: PolicyId,
}

/// Process-local, unforgeable capability token: a 40-bit generation plus a
/// 24-bit table index. This gives each slot over one trillion reuse cycles
/// before an ABA collision is even theoretically possible.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct CapabilityToken(u64);

impl CapabilityToken {
    const fn new(index: u32, generation: u64) -> Self {
        Self(((generation & CAP_GENERATION_MASK) << 24) | index as u64)
    }
    pub const fn index(self) -> u32 {
        (self.0 & CAP_INDEX_MASK) as u32
    }
    pub const fn generation(self) -> u64 {
        (self.0 >> 24) & CAP_GENERATION_MASK
    }
    pub const fn raw(self) -> u64 {
        self.0
    }
    pub const fn from_raw(raw: u64) -> Option<Self> {
        let token = Self(raw);
        if token.generation() == 0 {
            None
        } else {
            Some(token)
        }
    }
}

/// Every field is mandatory. In particular, callers must name the required
/// rights, expected object type, subject, and context rather than asking the
/// authority core to discover them.
#[derive(Debug, Clone, Copy)]
pub struct AccessRequest {
    pub token: CapabilityToken,
    pub subject: PrincipalId,
    pub required_rights: Rights,
    pub expected_object_type: u16,
    pub context: u64,
}

/// Explicit capability derivation request. The authority core never chooses a
/// delegation right, recipient, context, or rights subset on the caller's behalf.
#[derive(Debug, Clone, Copy)]
pub struct DelegationRequest {
    pub parent_token: CapabilityToken,
    pub delegator: PrincipalId,
    pub delegation_right: Rights,
    pub delegated_rights: Rights,
    pub expected_object_type: u16,
    pub parent_context: u64,
    pub recipient: PrincipalId,
    pub recipient_context: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AuthorityGrant {
    pub object: EmuruHandle,
    pub granted_rights: Rights,
    pub policy: PolicyId,
    pub policy_epoch: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CapabilityStatus {
    Active,
    Revoked,
    ObjectRetired,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct CapabilityDescriptor {
    pub subject: PrincipalId,
    pub rights: Rights,
    pub context: u64,
    pub object: EmuruHandle,
    pub policy: PolicyId,
    pub policy_epoch: u64,
    pub status: CapabilityStatus,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AccessDenial {
    SlotOutOfRange,
    StaleToken,
    WrongSubject,
    EmptyRequiredRights,
    MissingRights,
    WrongObjectType,
    WrongContext,
    Revoked,
    ObjectRetired,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DelegationDenial {
    Parent(AccessDenial),
    EmptyDelegationRight,
    EmptyDelegatedRights,
    AuthorityRecordMismatch,
    AuthorityChanged,
    Target(AuthorityError),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AuthorityError {
    InvalidOwnershipSet,
    DuplicateOwner,
    NotAnOwner,
    InvalidOwnerMask,
    InvalidThreshold,
    InvalidAuthorityRecord,
    ObjectRetired,
    InvalidCapacity,
    CapabilitySpaceFull,
    EmptyRights,
    PolicyMismatch,
    SlotOutOfRange,
    StaleToken,
}

#[repr(C, align(64))]
struct CapabilitySlot {
    sequence: AtomicU64,
    generation: AtomicU64,
    subject: AtomicU64,
    rights: AtomicU64,
    context: AtomicU64,
    authority: AtomicPtr<AuthorityRecord>,
    authority_stamp: AtomicU64,
    policy_id: AtomicU64,
}

// One capability occupies exactly one cache line. An authorization touches
// this line and one cache-aligned AuthorityRecord; the layout is intentional.
const _: () = assert!(core::mem::size_of::<CapabilitySlot>() == 64);
const _: () = assert!(core::mem::align_of::<CapabilitySlot>() == 64);
const _: () = assert!(core::mem::size_of::<AuthorityRecord>() == 64);

impl CapabilitySlot {
    const fn new() -> Self {
        Self {
            sequence: AtomicU64::new(0),
            generation: AtomicU64::new(1),
            subject: AtomicU64::new(0),
            rights: AtomicU64::new(0),
            context: AtomicU64::new(0),
            authority: AtomicPtr::new(ptr::null_mut()),
            authority_stamp: AtomicU64::new(0),
            policy_id: AtomicU64::new(0),
        }
    }

    fn begin_write(&self) {
        self.sequence.fetch_add(1, Ordering::AcqRel);
    }
    fn end_write(&self) {
        self.sequence.fetch_add(1, Ordering::Release);
    }
}

struct CapabilityControl {
    free_slots: Vec<u32>,
}

/// Fixed-capacity capability table. Capacity is always supplied by the caller;
/// it never grows, guesses, reallocates, or takes a global lock on authorization.
pub struct CapabilitySpace<'records> {
    slots: Box<[CapabilitySlot]>,
    // Writers disable local interrupts. Otherwise an interrupt that authorizes
    // through this space could preempt a writer while its sequence is odd and
    // spin forever waiting for the interrupted writer to resume.
    control: IrqSafeSpinlock<CapabilityControl>,
    _records: PhantomData<&'records AuthorityRecord>,
}

unsafe impl Send for CapabilitySpace<'_> {}
unsafe impl Sync for CapabilitySpace<'_> {}

impl<'records> CapabilitySpace<'records> {
    pub fn new(capacity: u32) -> Result<Self, AuthorityError> {
        if capacity == 0 || capacity as u64 > CAP_INDEX_MASK + 1 {
            return Err(AuthorityError::InvalidCapacity);
        }
        let mut slots = Vec::with_capacity(capacity as usize);
        let mut free_slots = Vec::with_capacity(capacity as usize);
        for index in 0..capacity {
            slots.push(CapabilitySlot::new());
            free_slots.push(capacity - index - 1);
        }
        Ok(Self {
            slots: slots.into_boxed_slice(),
            control: IrqSafeSpinlock::new(CapabilityControl { free_slots }),
            _records: PhantomData,
        })
    }

    /// Control-path operation. `context` is an exact caller-defined constraint;
    /// zero has no special interpretation inside the authority core.
    pub fn issue(
        &self,
        permit: PolicyPermit,
        subject: PrincipalId,
        rights: Rights,
        context: u64,
        authority: &'records AuthorityRecord,
    ) -> Result<CapabilityToken, AuthorityError> {
        if rights == Rights::NONE {
            return Err(AuthorityError::EmptyRights);
        }
        let snapshot = authority.snapshot()?;
        if snapshot.policy != permit.policy {
            return Err(AuthorityError::PolicyMismatch);
        }
        self.install(subject, rights, context, authority, snapshot)
    }

    /// Bootstraps the first trusted authority objects before an ownership policy
    /// exists. Every ordinary issuance must use `issue` and a `PolicyPermit`.
    ///
    /// # Safety
    /// The caller becomes the root of authority for this object and must prove
    /// through boot integrity that the grant is part of the trusted base.
    pub unsafe fn issue_bootstrap(
        &self,
        subject: PrincipalId,
        rights: Rights,
        context: u64,
        authority: &'records AuthorityRecord,
    ) -> Result<CapabilityToken, AuthorityError> {
        if rights == Rights::NONE {
            return Err(AuthorityError::EmptyRights);
        }
        let snapshot = authority.snapshot()?;
        self.install(subject, rights, context, authority, snapshot)
    }

    fn install(
        &self,
        subject: PrincipalId,
        rights: Rights,
        context: u64,
        authority: &'records AuthorityRecord,
        snapshot: AuthoritySnapshot,
    ) -> Result<CapabilityToken, AuthorityError> {
        let mut control = self.control.lock();
        let index = control
            .free_slots
            .pop()
            .ok_or(AuthorityError::CapabilitySpaceFull)?;
        let slot = &self.slots[index as usize];
        slot.begin_write();
        let generation = slot.generation.load(Ordering::Relaxed);
        slot.subject.store(subject.get(), Ordering::Relaxed);
        slot.rights.store(rights.bits(), Ordering::Relaxed);
        slot.context.store(context, Ordering::Relaxed);
        slot.authority
            .store(authority as *const _ as *mut _, Ordering::Relaxed);
        slot.authority_stamp
            .store(snapshot.stamp, Ordering::Relaxed);
        slot.policy_id
            .store(snapshot.policy.get(), Ordering::Relaxed);
        slot.end_write();
        Ok(CapabilityToken::new(index, generation))
    }

    /// Lock-free operation fast path. Successful authorization linearizes at
    /// the second sequence load or the authority stamp load, whichever is later.
    #[inline]
    pub fn authorize(&self, request: AccessRequest) -> Result<AuthorityGrant, AccessDenial> {
        if request.required_rights == Rights::NONE {
            return Err(AccessDenial::EmptyRequiredRights);
        }
        let slot = self
            .slots
            .get(request.token.index() as usize)
            .ok_or(AccessDenial::SlotOutOfRange)?;

        loop {
            let before = slot.sequence.load(Ordering::Acquire);
            if before & 1 != 0 {
                core::hint::spin_loop();
                continue;
            }
            let generation = slot.generation.load(Ordering::Relaxed);
            let subject = slot.subject.load(Ordering::Relaxed);
            let granted_rights = Rights::from_bits(slot.rights.load(Ordering::Relaxed));
            let context = slot.context.load(Ordering::Relaxed);
            let authority_ptr = slot.authority.load(Ordering::Relaxed);
            let expected_stamp = slot.authority_stamp.load(Ordering::Relaxed);
            let policy_raw = slot.policy_id.load(Ordering::Relaxed);
            let after = slot.sequence.load(Ordering::Acquire);
            if before != after {
                continue;
            }

            if generation != request.token.generation() || authority_ptr.is_null() {
                return Err(AccessDenial::StaleToken);
            }
            if subject != request.subject.get() {
                return Err(AccessDenial::WrongSubject);
            }
            if !granted_rights.contains(request.required_rights) {
                return Err(AccessDenial::MissingRights);
            }
            if context != request.context {
                return Err(AccessDenial::WrongContext);
            }

            // Safety: issue() requires a stable AuthorityRecord whose lifetime
            // covers this CapabilitySpace and all concurrent authorizations.
            let authority = unsafe { &*authority_ptr };
            if authority.object().type_id() != request.expected_object_type {
                return Err(AccessDenial::WrongObjectType);
            }
            let current_stamp = authority.stamp();
            if current_stamp & RETIRED_BIT != 0 {
                return Err(AccessDenial::ObjectRetired);
            }
            if current_stamp != expected_stamp {
                return Err(AccessDenial::Revoked);
            }
            let policy = PolicyId::new(policy_raw).ok_or(AccessDenial::Revoked)?;
            return Ok(AuthorityGrant {
                object: authority.object(),
                granted_rights,
                policy,
                policy_epoch: current_stamp & EPOCH_MASK,
            });
        }
    }

    /// Control-path removal. The next use of this slot receives a new generation.
    pub fn close(&self, token: CapabilityToken) -> Result<(), AuthorityError> {
        let mut control = self.control.lock();
        let slot = self
            .slots
            .get(token.index() as usize)
            .ok_or(AuthorityError::SlotOutOfRange)?;
        if slot.generation.load(Ordering::Acquire) != token.generation()
            || slot.authority.load(Ordering::Acquire).is_null()
        {
            return Err(AuthorityError::StaleToken);
        }
        slot.begin_write();
        slot.authority.store(ptr::null_mut(), Ordering::Relaxed);
        slot.subject.store(0, Ordering::Relaxed);
        slot.rights.store(0, Ordering::Relaxed);
        slot.context.store(0, Ordering::Relaxed);
        slot.authority_stamp.store(0, Ordering::Relaxed);
        slot.policy_id.store(0, Ordering::Relaxed);
        let current = slot.generation.load(Ordering::Relaxed);
        let mut next = current.wrapping_add(1) & CAP_GENERATION_MASK;
        if next == 0 {
            next = 1;
        }
        slot.generation.store(next, Ordering::Relaxed);
        slot.end_write();
        control.free_slots.push(token.index());
        Ok(())
    }

    /// Derives a narrower or equal capability through an explicitly named
    /// delegation right. This is a control-path operation; target mutation is
    /// locked while source validation remains lock-free.
    pub fn delegate_to(
        &self,
        target: &CapabilitySpace<'records>,
        request: DelegationRequest,
        authority: &'records AuthorityRecord,
    ) -> Result<CapabilityToken, DelegationDenial> {
        if request.delegation_right == Rights::NONE {
            return Err(DelegationDenial::EmptyDelegationRight);
        }
        if request.delegated_rights == Rights::NONE {
            return Err(DelegationDenial::EmptyDelegatedRights);
        }
        let grant = self
            .authorize(AccessRequest {
                token: request.parent_token,
                subject: request.delegator,
                required_rights: request.delegation_right | request.delegated_rights,
                expected_object_type: request.expected_object_type,
                context: request.parent_context,
            })
            .map_err(DelegationDenial::Parent)?;
        if grant.object != authority.object() {
            return Err(DelegationDenial::AuthorityRecordMismatch);
        }
        let snapshot = authority.snapshot().map_err(DelegationDenial::Target)?;
        if snapshot.policy != grant.policy || (snapshot.stamp & EPOCH_MASK) != grant.policy_epoch {
            return Err(DelegationDenial::AuthorityChanged);
        }
        target
            .install(
                request.recipient,
                request.delegated_rights,
                request.recipient_context,
                authority,
                snapshot,
            )
            .map_err(DelegationDenial::Target)
    }

    /// Control-plane introspection used to explain authority. It performs no
    /// mutation and reports revoked capabilities rather than concealing them.
    pub fn inspect(&self, token: CapabilityToken) -> Result<CapabilityDescriptor, AuthorityError> {
        let slot = self
            .slots
            .get(token.index() as usize)
            .ok_or(AuthorityError::SlotOutOfRange)?;
        loop {
            let before = slot.sequence.load(Ordering::Acquire);
            if before & 1 != 0 {
                core::hint::spin_loop();
                continue;
            }
            let generation = slot.generation.load(Ordering::Relaxed);
            let subject_raw = slot.subject.load(Ordering::Relaxed);
            let rights = Rights::from_bits(slot.rights.load(Ordering::Relaxed));
            let context = slot.context.load(Ordering::Relaxed);
            let authority_ptr = slot.authority.load(Ordering::Relaxed);
            let minted_stamp = slot.authority_stamp.load(Ordering::Relaxed);
            let policy_raw = slot.policy_id.load(Ordering::Relaxed);
            let after = slot.sequence.load(Ordering::Acquire);
            if before != after {
                continue;
            }
            if generation != token.generation() || authority_ptr.is_null() {
                return Err(AuthorityError::StaleToken);
            }
            let subject = PrincipalId::new(subject_raw).ok_or(AuthorityError::StaleToken)?;
            let policy = PolicyId::new(policy_raw).ok_or(AuthorityError::StaleToken)?;
            let authority = unsafe { &*authority_ptr };
            let current_stamp = authority.stamp();
            let status = if current_stamp & RETIRED_BIT != 0 {
                CapabilityStatus::ObjectRetired
            } else if current_stamp != minted_stamp {
                CapabilityStatus::Revoked
            } else {
                CapabilityStatus::Active
            };
            return Ok(CapabilityDescriptor {
                subject,
                rights,
                context,
                object: authority.object(),
                policy,
                policy_epoch: minted_stamp & EPOCH_MASK,
                status,
            });
        }
    }

    /// Control-plane snapshot used during deterministic process teardown. The
    /// capability-space writer lock prevents close/reuse while descriptors are
    /// collected; ordinary authorization remains lock-free.
    pub fn active_descriptors(&self) -> Vec<CapabilityDescriptor> {
        let _control = self.control.lock();
        let mut descriptors = Vec::new();
        for (index, slot) in self.slots.iter().enumerate() {
            let generation = slot.generation.load(Ordering::Acquire);
            if !slot.authority.load(Ordering::Acquire).is_null() {
                if let Ok(descriptor) = self.inspect(CapabilityToken::new(index as u32, generation))
                {
                    descriptors.push(descriptor);
                }
            }
        }
        descriptors
    }

    /// Visits every live capability without allocating, for monitors that ask
    /// what a process can really do rather than what it was meant to do.
    pub fn for_each_active(&self, mut visit: impl FnMut(&CapabilityDescriptor)) {
        let _control = self.control.lock();
        for (index, slot) in self.slots.iter().enumerate() {
            if slot.authority.load(Ordering::Acquire).is_null() {
                continue;
            }
            let generation = slot.generation.load(Ordering::Acquire);
            if let Ok(descriptor) = self.inspect(CapabilityToken::new(index as u32, generation)) {
                if descriptor.status == CapabilityStatus::Active {
                    visit(&descriptor);
                }
            }
        }
    }

    /// Like `active_descriptors`, but keeps each slot's token so a teardown
    /// path can close specific capabilities (for example IPC endpoints at
    /// process death, so readers observe end-of-stream immediately).
    pub fn active_tokens(&self) -> Vec<(CapabilityToken, CapabilityDescriptor)> {
        let _control = self.control.lock();
        let mut tokens = Vec::new();
        for (index, slot) in self.slots.iter().enumerate() {
            let generation = slot.generation.load(Ordering::Acquire);
            if !slot.authority.load(Ordering::Acquire).is_null() {
                let token = CapabilityToken::new(index as u32, generation);
                if let Ok(descriptor) = self.inspect(token) {
                    tokens.push((token, descriptor));
                }
            }
        }
        tokens
    }

    pub fn capacity(&self) -> usize {
        self.slots.len()
    }

    /// Exact preallocated slot storage, excluding the equally sized setup-only
    /// free-index vector and allocator bookkeeping.
    pub const fn required_slot_bytes(capacity: u32) -> Option<usize> {
        if capacity == 0 || capacity as u64 > CAP_INDEX_MASK + 1 {
            None
        } else {
            Some(capacity as usize * core::mem::size_of::<CapabilitySlot>())
        }
    }

    pub const fn slot_size() -> usize {
        core::mem::size_of::<CapabilitySlot>()
    }
}
