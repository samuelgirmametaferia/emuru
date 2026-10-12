//! Fail-closed filesystem encryption boundary.
//!
//! Emuru does not embed an improvised cipher. A production, constant-time AEAD
//! provider (for example an audited XChaCha20-Poly1305 implementation or a
//! hardware-backed provider) is registered through this narrow ABI. Keys never
//! enter filesystem metadata and authentication is mandatory.

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CryptoError {
    KeyUnavailable,
    AuthenticationFailed,
    ProviderFailure,
    InvalidBuffer,
}

#[derive(Clone, Copy)]
pub struct CryptoProvider {
    pub context: *mut (),
    pub seal: unsafe fn(
        *mut (),
        &[u8; 24],
        &[u8; 32],
        &[u8],
        &mut [u8],
        &mut [u8; 16],
    ) -> Result<(), CryptoError>,
    pub open: unsafe fn(
        *mut (),
        &[u8; 24],
        &[u8; 32],
        &[u8],
        &[u8; 16],
        &mut [u8],
    ) -> Result<(), CryptoError>,
}

unsafe impl Send for CryptoProvider {}
unsafe impl Sync for CryptoProvider {}

#[derive(Clone, Copy)]
pub enum VolumeCrypto {
    Disabled,
    Locked,
    Unlocked(CryptoProvider),
}

impl VolumeCrypto {
    pub const fn is_encrypted(self) -> bool {
        !matches!(self, Self::Disabled)
    }
    pub const fn is_unlocked(self) -> bool {
        matches!(self, Self::Disabled | Self::Unlocked(_))
    }

    pub fn seal_block(
        self,
        volume_uuid: &[u8; 16],
        physical_block: u64,
        transaction: u64,
        plaintext: &[u8],
        ciphertext: &mut [u8],
    ) -> Result<[u8; 16], CryptoError> {
        if plaintext.len() != ciphertext.len() {
            return Err(CryptoError::InvalidBuffer);
        }
        match self {
            Self::Disabled => {
                ciphertext.copy_from_slice(plaintext);
                Ok([0; 16])
            }
            Self::Locked => Err(CryptoError::KeyUnavailable),
            Self::Unlocked(provider) => {
                let (nonce, associated_data) = context(volume_uuid, physical_block, transaction);
                let mut tag = [0u8; 16];
                unsafe {
                    (provider.seal)(
                        provider.context,
                        &nonce,
                        &associated_data,
                        plaintext,
                        ciphertext,
                        &mut tag,
                    )?;
                }
                Ok(tag)
            }
        }
    }

    pub fn open_block(
        self,
        volume_uuid: &[u8; 16],
        physical_block: u64,
        transaction: u64,
        ciphertext: &[u8],
        tag: &[u8; 16],
        plaintext: &mut [u8],
    ) -> Result<(), CryptoError> {
        if ciphertext.len() != plaintext.len() {
            return Err(CryptoError::InvalidBuffer);
        }
        match self {
            Self::Disabled => {
                plaintext.copy_from_slice(ciphertext);
                Ok(())
            }
            Self::Locked => Err(CryptoError::KeyUnavailable),
            Self::Unlocked(provider) => {
                let (nonce, associated_data) = context(volume_uuid, physical_block, transaction);
                unsafe {
                    (provider.open)(
                        provider.context,
                        &nonce,
                        &associated_data,
                        ciphertext,
                        tag,
                        plaintext,
                    )
                }
            }
        }
    }
}

fn context(uuid: &[u8; 16], physical_block: u64, transaction: u64) -> ([u8; 24], [u8; 32]) {
    let mut nonce = [0u8; 24];
    nonce[0..8].copy_from_slice(&uuid[0..8]);
    nonce[8..16].copy_from_slice(&transaction.to_le_bytes());
    nonce[16..24].copy_from_slice(&physical_block.to_le_bytes());

    let mut associated_data = [0u8; 32];
    associated_data[0..16].copy_from_slice(uuid);
    associated_data[16..24].copy_from_slice(&physical_block.to_le_bytes());
    associated_data[24..32].copy_from_slice(&transaction.to_le_bytes());
    (nonce, associated_data)
}
