use crate::driver::wasm::{ValidatedModule, WasmError, WasmInstance};
use crate::objects::{CapabilitySpace, EmuruObject, PrincipalId};
use alloc::sync::Arc;

pub const TYPE_ID_DRIVER: u16 = 0x0503;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DriverState {
    Loaded,
    Running,
    Ready,
    Trapped(WasmError),
    Stopped,
}

pub struct DriverObject {
    pub id: u64,
    pub principal: PrincipalId,
    pub capabilities: Arc<CapabilitySpace<'static>>,
    pub module: Arc<ValidatedModule>,
    pub instance: Option<WasmInstance>,
    pub state: DriverState,
    active: bool,
}

unsafe impl Send for DriverObject {}
unsafe impl Sync for DriverObject {}

impl core::fmt::Debug for DriverObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("DriverObject")
            .field("id", &self.id)
            .field("principal", &self.principal)
            .field("capability_capacity", &self.capabilities.capacity())
            .field("module_memory_pages", &self.module.memory_pages())
            .field("state", &self.state)
            .finish()
    }
}

impl DriverObject {
    pub fn new(
        id: u64,
        principal: PrincipalId,
        capability_capacity: u32,
        wasm: &[u8],
        memory_page_limit: u32,
    ) -> Result<Self, WasmError> {
        let module = Arc::new(ValidatedModule::validate(wasm, memory_page_limit)?);
        let instance = WasmInstance::instantiate(&module)?;
        let capabilities = Arc::new(
            CapabilitySpace::new(capability_capacity).map_err(|_| WasmError::LimitExceeded)?,
        );
        Ok(Self {
            id,
            principal,
            capabilities,
            module,
            instance: Some(instance),
            state: DriverState::Loaded,
            active: true,
        })
    }
}

impl EmuruObject for DriverObject {
    const TYPE_ID: u16 = TYPE_ID_DRIVER;

    fn destroy(&mut self) {
        self.active = false;
        self.state = DriverState::Stopped;
        if let Some(instance) = self.instance.as_mut() {
            instance.memory_mut().fill(0);
        }
    }
}
