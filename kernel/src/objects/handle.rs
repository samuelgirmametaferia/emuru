// src/objects/handle.rs

use core::fmt;
use core::marker::PhantomData;

// ============================================================================
// Constants & Bitmasks
// ============================================================================

const INDEX_MASK: u64 = 0xFF_FFFF;
const TYPE_ID_MASK: u64 = 0xFFFF;
const GENERATION_MASK: u64 = 0xFF_FFFF;

const INDEX_SHIFT: u64 = 0;
const TYPE_ID_SHIFT: u64 = 24;
const GENERATION_SHIFT: u64 = 40;

/// The raw 64-bit integer underlying all object handles.
pub type HandleValue = u64;

// ============================================================================
// Raw Untyped Handle
// ============================================================================

/// A raw, untyped Emuru object handle.
///
/// Bit Layout:
/// [ 63..40: Generation (24 bits) | 39..24: Type ID (16 bits) | 23..0: Arena Index (24 bits) ]
#[derive(Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
#[repr(transparent)]
pub struct EmuruHandle {
    raw: HandleValue,
}

impl EmuruHandle {
    /// A globally invalid handle used for null-checks or uninitialized states.
    pub const INVALID: Self = Self { raw: u64::MAX };

    /// Creates a new EmuruHandle by packing the raw components.
    #[inline(always)]
    pub const fn new(index: u32, type_id: u16, generation: u32) -> Self {
        let raw = ((generation as u64 & GENERATION_MASK) << GENERATION_SHIFT)
            | ((type_id as u64 & TYPE_ID_MASK) << TYPE_ID_SHIFT)
            | ((index as u64 & INDEX_MASK) << INDEX_SHIFT);
        Self { raw }
    }

    /// Reconstructs a handle directly from a 64-bit integer.
    #[inline(always)]
    pub const fn from_raw(raw: HandleValue) -> Self {
        Self { raw }
    }

    /// Extracts the arena index (bits 0..23).
    #[inline(always)]
    pub const fn index(self) -> u32 {
        ((self.raw >> INDEX_SHIFT) & INDEX_MASK) as u32
    }

    /// Extracts the object type ID (bits 24..39).
    #[inline(always)]
    pub const fn type_id(self) -> u16 {
        ((self.raw >> TYPE_ID_SHIFT) & TYPE_ID_MASK) as u16
    }

    /// Extracts the generation tag (bits 40..63).
    #[inline(always)]
    pub const fn generation(self) -> u32 {
        ((self.raw >> GENERATION_SHIFT) & GENERATION_MASK) as u32
    }

    /// Returns the raw 64-bit integer representation of the handle.
    #[inline(always)]
    pub const fn as_u64(self) -> u64 {
        self.raw
    }

    /// Checks if this handle represents a valid (non-invalid) configuration.
    #[inline(always)]
    pub const fn is_valid(self) -> bool {
        self.raw != Self::INVALID.raw
    }
}

impl fmt::Debug for EmuruHandle {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if !self.is_valid() {
            write!(f, "EmuruHandle(INVALID)")
        } else {
            write!(
                f,
                "EmuruHandle(Idx: {}, Type: 0x{:04X}, Gen: {})",
                self.index(),
                self.type_id(),
                self.generation()
            )
        }
    }
}

// ============================================================================
// Compile-Time Typed Handle
// ============================================================================

/// A zero-cost, compile-time enforced wrapper for `EmuruHandle`.
///
/// `PhantomData<T>` binds the handle to a specific object type `T` at compile time,
/// ensuring you cannot accidentally pass a Memory object handle to a Task API.
#[derive(PartialEq, Eq, Hash, PartialOrd, Ord)]
#[repr(transparent)]
pub struct TypedHandle<T> {
    raw: EmuruHandle,
    _marker: PhantomData<T>,
}

impl<T> TypedHandle<T> {
    pub const INVALID: Self = Self {
        raw: EmuruHandle::INVALID,
        _marker: PhantomData,
    };

    /// Packs a new strictly-typed handle.
    #[inline(always)]
    pub const fn new(index: u32, type_id: u16, generation: u32) -> Self {
        Self {
            raw: EmuruHandle::new(index, type_id, generation),
            _marker: PhantomData,
        }
    }

    /// Upgrades a raw `EmuruHandle` into a `TypedHandle<T>`.
    /// Note: The caller must ensure the raw handle actually represents type `T`.
    #[inline(always)]
    pub const fn from_raw_handle(raw: EmuruHandle) -> Self {
        Self {
            raw,
            _marker: PhantomData,
        }
    }

    /// Reconstructs a typed handle from a raw 64-bit integer.
    #[inline(always)]
    pub const fn from_u64(raw: u64) -> Self {
        Self {
            raw: EmuruHandle::from_raw(raw),
            _marker: PhantomData,
        }
    }

    /// Strips the compile-time type safety, returning the underlying generic handle.
    #[inline(always)]
    pub const fn as_raw(self) -> EmuruHandle {
        self.raw
    }

    /// Returns the raw 64-bit integer.
    #[inline(always)]
    pub const fn as_u64(self) -> u64 {
        self.raw.as_u64()
    }

    #[inline(always)]
    pub const fn index(self) -> u32 {
        self.raw.index()
    }

    #[inline(always)]
    pub const fn type_id(self) -> u16 {
        self.raw.type_id()
    }

    #[inline(always)]
    pub const fn generation(self) -> u32 {
        self.raw.generation()
    }

    #[inline(always)]
    pub const fn is_valid(self) -> bool {
        self.raw.is_valid()
    }
}

impl<T> fmt::Debug for TypedHandle<T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if !self.is_valid() {
            write!(f, "TypedHandle<{}>::INVALID", core::any::type_name::<T>())
        } else {
            write!(
                f,
                "TypedHandle<{}>(Idx: {}, Gen: {})",
                core::any::type_name::<T>(),
                self.index(),
                self.generation()
            )
        }
    }
}

impl<T> Clone for TypedHandle<T> {
    fn clone(&self) -> Self {
        *self
    }
}

impl<T> Copy for TypedHandle<T> {}
