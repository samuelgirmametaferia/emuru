use crate::objects::EmuruObject;
use crate::storage::fs::ObjectId;

pub const TYPE_ID_FILE_HANDLE: u16 = 0x0602;

#[derive(Debug)]
pub struct FileHandleObject {
    pub object: ObjectId,
    pub readable: bool,
    pub writable: bool,
    active: bool,
}

impl FileHandleObject {
    pub const fn new(object: ObjectId, readable: bool, writable: bool) -> Self {
        Self {
            object,
            readable,
            writable,
            active: true,
        }
    }

    pub const fn active(&self) -> bool {
        self.active
    }
}

impl EmuruObject for FileHandleObject {
    const TYPE_ID: u16 = TYPE_ID_FILE_HANDLE;
    fn destroy(&mut self) {
        self.active = false;
        self.readable = false;
        self.writable = false;
    }
}
