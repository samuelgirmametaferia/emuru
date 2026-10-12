//! Typed metadata for Emuru display targets.

use crate::objects::EmuruObject;

pub const TYPE_ID_DISPLAY: u16 = 0x0700;

/// Kernel-owned description of a scan-out target.  User processes only see a
/// capability naming this object; framebuffer memory is never mapped into
/// their address spaces.
#[derive(Debug, Clone, Copy)]
pub struct DisplayObject {
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pixel_format: u32,
    active: bool,
}

impl DisplayObject {
    pub const fn new(width: u32, height: u32, stride: u32, pixel_format: u32) -> Self {
        Self {
            width,
            height,
            stride,
            pixel_format,
            active: true,
        }
    }

    pub const fn is_active(&self) -> bool {
        self.active
    }
}

impl EmuruObject for DisplayObject {
    const TYPE_ID: u16 = TYPE_ID_DISPLAY;

    fn destroy(&mut self) {
        self.active = false;
    }
}
