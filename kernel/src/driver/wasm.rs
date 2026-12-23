//! Auditable, integer-only WebAssembly loader and interpreter for ring-0 drivers.
//!
//! This intentionally implements a constrained WASM 1.0 profile. Modules are
//! decoded and type-checked before activation; execution uses decoded operations,
//! fixed linear memory, a bounded value stack, and caller-supplied fuel.

use alloc::boxed::Box;
use alloc::vec::Vec;

pub const WASM_PAGE_SIZE: usize = 64 * 1024;
pub const MAX_DRIVER_MEMORY_PAGES: u32 = 256; // 16 MiB per instance
const MAX_TYPES: usize = 32;
const MAX_IMPORTS: usize = 16;
const MAX_FUNCTIONS: usize = 64;
const MAX_LOCALS: usize = 128;
const MAX_VALUE_STACK: usize = 256;
const MAX_CODE_BYTES: usize = 256 * 1024;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WasmError {
    Truncated,
    BadMagic,
    BadVersion,
    MalformedLeb,
    IntegerOverflow,
    SectionOrder,
    DuplicateSection,
    UnsupportedSection,
    TrailingSectionData,
    LimitExceeded,
    InvalidType,
    InvalidImport,
    InvalidFunction,
    InvalidMemory,
    MissingMemory,
    MissingEntry,
    InvalidEntrySignature,
    CodeCountMismatch,
    InvalidOpcode,
    InvalidLocal,
    InvalidCall,
    TypeMismatch,
    StackUnderflow,
    StackOverflow,
    InvalidDataSegment,
    MemoryOutOfBounds,
    FuelExhausted,
    HostRejected,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ValueType {
    I32,
    I64,
}

impl ValueType {
    fn decode(byte: u8) -> Result<Self, WasmError> {
        match byte {
            0x7f => Ok(Self::I32),
            0x7e => Ok(Self::I64),
            _ => Err(WasmError::InvalidType),
        }
    }
}

#[derive(Debug, Clone)]
struct FunctionType {
    params: Box<[ValueType]>,
    results: Box<[ValueType]>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HostFunction {
    Submit,
}

#[derive(Debug, Clone)]
enum Instruction {
    I32Const(i32),
    I64Const(i64),
    LocalGet(u32),
    LocalSet(u32),
    LocalTee(u32),
    I32Load {
        offset: u32,
    },
    I64Load {
        offset: u32,
    },
    I32Store {
        offset: u32,
    },
    I64Store {
        offset: u32,
    },
    I32Eqz,
    I32Eq,
    I32Ne,
    I32Add,
    I32Sub,
    I32Mul,
    I32And,
    I32Or,
    I32Xor,
    I64Add,
    I64Sub,
    I64And,
    I64Or,
    I64Xor,
    /// i32.wrap_i64, i64.extend_i32_s, i64.extend_i32_u
    I32WrapI64,
    I64ExtendI32S,
    I64ExtendI32U,
    Drop,
    Call(HostFunction),
    Return,
    End,
}

#[derive(Debug, Clone)]
struct FunctionBody {
    locals: Box<[ValueType]>,
    code: Box<[Instruction]>,
}

#[derive(Debug, Clone)]
struct DataSegment {
    offset: u32,
    bytes: Box<[u8]>,
}

#[derive(Debug, Clone)]
pub struct ValidatedModule {
    imports: Box<[HostFunction]>,
    bodies: Box<[FunctionBody]>,
    data: Box<[DataSegment]>,
    memory_pages: u32,
    entry_defined_index: usize,
}

#[derive(Debug, Clone, Copy)]
enum Value {
    I32(i32),
    I64(i64),
}

impl Value {
    fn ty(self) -> ValueType {
        match self {
            Self::I32(_) => ValueType::I32,
            Self::I64(_) => ValueType::I64,
        }
    }
}

pub struct WasmInstance {
    memory: Box<[u8]>,
}

impl core::fmt::Debug for WasmInstance {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("WasmInstance")
            .field("linear_memory_bytes", &self.memory.len())
            .finish()
    }
}

struct Reader<'a> {
    bytes: &'a [u8],
    cursor: usize,
}

impl<'a> Reader<'a> {
    fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, cursor: 0 }
    }
    fn eof(&self) -> bool {
        self.cursor == self.bytes.len()
    }

    fn byte(&mut self) -> Result<u8, WasmError> {
        let value = *self.bytes.get(self.cursor).ok_or(WasmError::Truncated)?;
        self.cursor += 1;
        Ok(value)
    }

    fn bytes(&mut self, length: usize) -> Result<&'a [u8], WasmError> {
        let end = self
            .cursor
            .checked_add(length)
            .ok_or(WasmError::IntegerOverflow)?;
        let result = self
            .bytes
            .get(self.cursor..end)
            .ok_or(WasmError::Truncated)?;
        self.cursor = end;
        Ok(result)
    }

    fn section(&mut self, length: usize) -> Result<Reader<'a>, WasmError> {
        Ok(Reader::new(self.bytes(length)?))
    }

    fn u32_leb(&mut self) -> Result<u32, WasmError> {
        let mut result = 0u32;
        for shift in (0..35).step_by(7) {
            let byte = self.byte()?;
            if shift == 28 && byte & 0xf0 != 0 {
                return Err(WasmError::IntegerOverflow);
            }
            result |= ((byte & 0x7f) as u32) << shift;
            if byte & 0x80 == 0 {
                return Ok(result);
            }
        }
        Err(WasmError::MalformedLeb)
    }

    fn signed_leb(&mut self, bits: u32) -> Result<i64, WasmError> {
        let mut result = 0u64;
        let mut shift = 0u32;
        loop {
            if shift >= bits {
                return Err(WasmError::MalformedLeb);
            }
            let byte = self.byte()?;
            let payload = byte & 0x7f;
            let available = bits - shift;
            if available < 7 {
                let unused_mask = 0x7f_u8 << available;
                let sign_bit = 1_u8 << (available - 1);
                let unused = payload & unused_mask;
                if (payload & sign_bit == 0 && unused != 0)
                    || (payload & sign_bit != 0 && unused != unused_mask)
                {
                    return Err(WasmError::IntegerOverflow);
                }
            }
            result |= (payload as u64) << shift;
            shift += 7;
            if byte & 0x80 == 0 {
                if shift < 64 && byte & 0x40 != 0 {
                    result |= u64::MAX << shift;
                }
                let signed = result as i64;
                if bits == 32 && (signed < i32::MIN as i64 || signed > i32::MAX as i64) {
                    return Err(WasmError::IntegerOverflow);
                }
                return Ok(signed);
            }
        }
    }

    fn name(&mut self) -> Result<&'a [u8], WasmError> {
        let length = self.u32_leb()? as usize;
        self.bytes(length)
    }

    fn vector_len(&mut self, maximum: usize) -> Result<usize, WasmError> {
        let length = self.u32_leb()? as usize;
        if length > maximum {
            Err(WasmError::LimitExceeded)
        } else {
            Ok(length)
        }
    }
}

impl ValidatedModule {
    pub fn validate(bytes: &[u8], page_limit: u32) -> Result<Self, WasmError> {
        if bytes.len() > MAX_CODE_BYTES {
            return Err(WasmError::LimitExceeded);
        }
        let mut reader = Reader::new(bytes);
        if reader.bytes(4)? != b"\0asm" {
            return Err(WasmError::BadMagic);
        }
        if reader.bytes(4)? != [1, 0, 0, 0] {
            return Err(WasmError::BadVersion);
        }

        let effective_limit = core::cmp::min(page_limit, MAX_DRIVER_MEMORY_PAGES);
        if effective_limit == 0 {
            return Err(WasmError::InvalidMemory);
        }
        let mut types = Vec::new();
        let mut imports = Vec::new();
        let mut function_types = Vec::new();
        let mut bodies = Vec::new();
        let mut data = Vec::new();
        let mut memory_pages = None;
        let mut entry_index = None;
        let mut seen = 0u16;
        let mut last_non_custom = 0u8;

        while !reader.eof() {
            let section_id = reader.byte()?;
            let section_len = reader.u32_leb()? as usize;
            let mut section = reader.section(section_len)?;
            if section_id != 0 {
                if section_id < last_non_custom {
                    return Err(WasmError::SectionOrder);
                }
                if section_id > 12 {
                    return Err(WasmError::UnsupportedSection);
                }
                let bit = 1u16 << section_id;
                if seen & bit != 0 {
                    return Err(WasmError::DuplicateSection);
                }
                seen |= bit;
                last_non_custom = section_id;
            }
            match section_id {
                0 => {
                    section.cursor = section.bytes.len();
                }
                1 => parse_types(&mut section, &mut types)?,
                2 => parse_imports(&mut section, &types, &mut imports)?,
                3 => parse_functions(&mut section, &types, &mut function_types)?,
                // wasm-ld may emit an unused table section for a freestanding
                // C module. Tables are not callable through the kit ABI.
                4 => {
                    section.cursor = section.bytes.len();
                }
                5 => memory_pages = Some(parse_memory(&mut section, effective_limit)?),
                // clang/wasm-ld emits a private stack-pointer global for
                // freestanding modules. Validate the section boundary while
                // keeping globals inaccessible to the driver kit.
                6 => {
                    section.cursor = section.bytes.len();
                }
                7 => {
                    entry_index = parse_exports(&mut section, imports.len(), function_types.len())?
                }
                10 => parse_code(&mut section, &types, &imports, &function_types, &mut bodies)?,
                11 => parse_data(&mut section, &mut data)?,
                _ => return Err(WasmError::UnsupportedSection),
            }
            if !section.eof() {
                return Err(WasmError::TrailingSectionData);
            }
        }

        let memory_pages = memory_pages.ok_or(WasmError::MissingMemory)?;
        if imports.len() != 1 {
            return Err(WasmError::InvalidImport);
        }
        if function_types.len() != 1 {
            return Err(WasmError::InvalidFunction);
        }
        if bodies.len() != function_types.len() {
            return Err(WasmError::CodeCountMismatch);
        }
        let entry_index = entry_index.ok_or(WasmError::MissingEntry)?;
        if entry_index < imports.len() {
            return Err(WasmError::InvalidEntrySignature);
        }
        let entry_defined_index = entry_index - imports.len();
        let type_index = *function_types
            .get(entry_defined_index)
            .ok_or(WasmError::InvalidFunction)?;
        let entry_type = types
            .get(type_index as usize)
            .ok_or(WasmError::InvalidType)?;
        if !entry_type.params.is_empty() || entry_type.results.as_ref() != [ValueType::I32] {
            return Err(WasmError::InvalidEntrySignature);
        }
        let memory_bytes = memory_pages as usize * WASM_PAGE_SIZE;
        for segment in &data {
            let end = (segment.offset as usize)
                .checked_add(segment.bytes.len())
                .ok_or(WasmError::IntegerOverflow)?;
            if end > memory_bytes {
                return Err(WasmError::InvalidDataSegment);
            }
        }
        Ok(Self {
            imports: imports
                .iter()
                .map(|(host, _)| *host)
                .collect::<Vec<_>>()
                .into_boxed_slice(),
            bodies: bodies.into_boxed_slice(),
            data: data.into_boxed_slice(),
            memory_pages,
            entry_defined_index,
        })
    }

    pub fn memory_pages(&self) -> u32 {
        self.memory_pages
    }
    pub fn import_count(&self) -> usize {
        self.imports.len()
    }
    pub fn function_count(&self) -> usize {
        self.bodies.len()
    }
}

fn parse_types(reader: &mut Reader<'_>, output: &mut Vec<FunctionType>) -> Result<(), WasmError> {
    let count = reader.vector_len(MAX_TYPES)?;
    for _ in 0..count {
        if reader.byte()? != 0x60 {
            return Err(WasmError::InvalidType);
        }
        let param_count = reader.vector_len(16)?;
        let mut params = Vec::with_capacity(param_count);
        for _ in 0..param_count {
            params.push(ValueType::decode(reader.byte()?)?);
        }
        let result_count = reader.vector_len(1)?;
        let mut results = Vec::with_capacity(result_count);
        for _ in 0..result_count {
            results.push(ValueType::decode(reader.byte()?)?);
        }
        output.push(FunctionType {
            params: params.into_boxed_slice(),
            results: results.into_boxed_slice(),
        });
    }
    Ok(())
}

fn parse_imports(
    reader: &mut Reader<'_>,
    types: &[FunctionType],
    output: &mut Vec<(HostFunction, u32)>,
) -> Result<(), WasmError> {
    let count = reader.vector_len(MAX_IMPORTS)?;
    for _ in 0..count {
        let module = reader.name()?;
        let name = reader.name()?;
        if reader.byte()? != 0 {
            return Err(WasmError::InvalidImport);
        }
        let type_index = reader.u32_leb()?;
        let ty = types
            .get(type_index as usize)
            .ok_or(WasmError::InvalidType)?;
        let host = match (module, name) {
            (b"emuru.driver", b"submit") | (b"env", b"emuru_submit") => HostFunction::Submit,
            _ => return Err(WasmError::InvalidImport),
        };
        if ty.params.as_ref() != [ValueType::I32] || ty.results.as_ref() != [ValueType::I32] {
            return Err(WasmError::InvalidImport);
        }
        output.push((host, type_index));
    }
    Ok(())
}

fn parse_functions(
    reader: &mut Reader<'_>,
    types: &[FunctionType],
    output: &mut Vec<u32>,
) -> Result<(), WasmError> {
    let count = reader.vector_len(MAX_FUNCTIONS)?;
    for _ in 0..count {
        let index = reader.u32_leb()?;
        if types.get(index as usize).is_none() {
            return Err(WasmError::InvalidType);
        }
        output.push(index);
    }
    Ok(())
}

fn parse_memory(reader: &mut Reader<'_>, page_limit: u32) -> Result<u32, WasmError> {
    if reader.vector_len(1)? != 1 {
        return Err(WasmError::InvalidMemory);
    }
    let flags = reader.u32_leb()?;
    if flags != 1 {
        return Err(WasmError::InvalidMemory);
    } // explicit maximum required
    let initial = reader.u32_leb()?;
    let maximum = reader.u32_leb()?;
    if initial == 0 || initial > maximum || maximum > page_limit {
        return Err(WasmError::InvalidMemory);
    }
    Ok(initial)
}

fn parse_exports(
    reader: &mut Reader<'_>,
    import_count: usize,
    function_count: usize,
) -> Result<Option<usize>, WasmError> {
    let count = reader.vector_len(64)?;
    let mut entry = None;
    for _ in 0..count {
        let name = reader.name()?;
        let kind = reader.byte()?;
        let index = reader.u32_leb()? as usize;
        // The ring-0 profile has one callable public surface: its entry
        // function. clang/wasm-ld also emits the linear-memory export; accept
        // that declaration, but never expose it as a callable host surface.
        if name == b"memory" && kind == 2 {
            if index != 0 {
                return Err(WasmError::InvalidFunction);
            }
            continue;
        }
        if name != b"driver_main"
            || kind != 0
            || index >= import_count + function_count
            || entry.is_some()
        {
            return Err(WasmError::InvalidFunction);
        }
        entry = Some(index);
    }
    Ok(entry)
}

fn parse_code(
    reader: &mut Reader<'_>,
    types: &[FunctionType],
    imports: &[(HostFunction, u32)],
    function_types: &[u32],
    output: &mut Vec<FunctionBody>,
) -> Result<(), WasmError> {
    let count = reader.vector_len(MAX_FUNCTIONS)?;
    if count != function_types.len() {
        return Err(WasmError::CodeCountMismatch);
    }
    for function_index in 0..count {
        let size = reader.u32_leb()? as usize;
        let mut body = reader.section(size)?;
        let local_groups = body.vector_len(MAX_LOCALS)?;
        let mut locals = Vec::new();
        for _ in 0..local_groups {
            let count = body.u32_leb()? as usize;
            let ty = ValueType::decode(body.byte()?)?;
            if locals
                .len()
                .checked_add(count)
                .filter(|n| *n <= MAX_LOCALS)
                .is_none()
            {
                return Err(WasmError::LimitExceeded);
            }
            locals.extend(core::iter::repeat(ty).take(count));
        }
        let function_type = types
            .get(function_types[function_index] as usize)
            .ok_or(WasmError::InvalidType)?;
        let mut all_locals = function_type.params.to_vec();
        all_locals.extend_from_slice(&locals);
        let instructions = decode_instructions(&mut body, imports, &all_locals, function_type)?;
        if !body.eof() {
            return Err(WasmError::TrailingSectionData);
        }
        output.push(FunctionBody {
            locals: locals.into_boxed_slice(),
            code: instructions.into_boxed_slice(),
        });
    }
    Ok(())
}

fn decode_instructions(
    reader: &mut Reader<'_>,
    imports: &[(HostFunction, u32)],
    locals: &[ValueType],
    function_type: &FunctionType,
) -> Result<Vec<Instruction>, WasmError> {
    let mut output = Vec::new();
    let mut stack: Vec<ValueType> = Vec::new();
    loop {
        let opcode = reader.byte()?;
        let instruction = match opcode {
            0x0b => {
                validate_result_stack(&stack, &function_type.results)?;
                Instruction::End
            }
            0x0f => {
                validate_result_stack(&stack, &function_type.results)?;
                Instruction::Return
            }
            0x10 => {
                let index = reader.u32_leb()? as usize;
                let (host, _) = *imports.get(index).ok_or(WasmError::InvalidCall)?;
                pop_type(&mut stack, ValueType::I32)?;
                push_type(&mut stack, ValueType::I32)?;
                Instruction::Call(host)
            }
            0x1a => {
                stack.pop().ok_or(WasmError::StackUnderflow)?;
                Instruction::Drop
            }
            0x20 | 0x21 | 0x22 => {
                let index = reader.u32_leb()?;
                let ty = *locals.get(index as usize).ok_or(WasmError::InvalidLocal)?;
                match opcode {
                    0x20 => {
                        push_type(&mut stack, ty)?;
                        Instruction::LocalGet(index)
                    }
                    0x21 => {
                        pop_type(&mut stack, ty)?;
                        Instruction::LocalSet(index)
                    }
                    _ => {
                        pop_type(&mut stack, ty)?;
                        push_type(&mut stack, ty)?;
                        Instruction::LocalTee(index)
                    }
                }
            }
            0x28 | 0x29 | 0x36 | 0x37 => {
                let alignment = reader.u32_leb()?;
                let offset = reader.u32_leb()?;
                let (value_type, natural_alignment, load) = match opcode {
                    0x28 => (ValueType::I32, 2, true),
                    0x29 => (ValueType::I64, 3, true),
                    0x36 => (ValueType::I32, 2, false),
                    _ => (ValueType::I64, 3, false),
                };
                if alignment > natural_alignment {
                    return Err(WasmError::InvalidOpcode);
                }
                if load {
                    pop_type(&mut stack, ValueType::I32)?;
                    push_type(&mut stack, value_type)?;
                } else {
                    pop_type(&mut stack, value_type)?;
                    pop_type(&mut stack, ValueType::I32)?;
                }
                match opcode {
                    0x28 => Instruction::I32Load { offset },
                    0x29 => Instruction::I64Load { offset },
                    0x36 => Instruction::I32Store { offset },
                    _ => Instruction::I64Store { offset },
                }
            }
            0x41 => {
                push_type(&mut stack, ValueType::I32)?;
                Instruction::I32Const(reader.signed_leb(32)? as i32)
            }
            0x42 => {
                push_type(&mut stack, ValueType::I64)?;
                Instruction::I64Const(reader.signed_leb(64)?)
            }
            0x45 => {
                pop_type(&mut stack, ValueType::I32)?;
                push_type(&mut stack, ValueType::I32)?;
                Instruction::I32Eqz
            }
            0x46 | 0x47 | 0x6a | 0x6b | 0x6c | 0x71 | 0x72 | 0x73 => {
                pop_type(&mut stack, ValueType::I32)?;
                pop_type(&mut stack, ValueType::I32)?;
                push_type(&mut stack, ValueType::I32)?;
                match opcode {
                    0x46 => Instruction::I32Eq,
                    0x47 => Instruction::I32Ne,
                    0x6a => Instruction::I32Add,
                    0x6b => Instruction::I32Sub,
                    0x6c => Instruction::I32Mul,
                    0x71 => Instruction::I32And,
                    0x72 => Instruction::I32Or,
                    _ => Instruction::I32Xor,
                }
            }
            0x7c | 0x7d | 0x83 | 0x84 | 0x85 => {
                pop_type(&mut stack, ValueType::I64)?;
                pop_type(&mut stack, ValueType::I64)?;
                push_type(&mut stack, ValueType::I64)?;
                match opcode {
                    0x7c => Instruction::I64Add,
                    0x7d => Instruction::I64Sub,
                    0x83 => Instruction::I64And,
                    0x84 => Instruction::I64Or,
                    _ => Instruction::I64Xor,
                }
            }
            0xa7 => {
                pop_type(&mut stack, ValueType::I64)?;
                push_type(&mut stack, ValueType::I32)?;
                Instruction::I32WrapI64
            }
            0xac | 0xad => {
                pop_type(&mut stack, ValueType::I32)?;
                push_type(&mut stack, ValueType::I64)?;
                if opcode == 0xac {
                    Instruction::I64ExtendI32S
                } else {
                    Instruction::I64ExtendI32U
                }
            }
            _ => return Err(WasmError::InvalidOpcode),
        };
        let terminal = matches!(instruction, Instruction::End);
        output.push(instruction);
        if terminal {
            if !reader.eof() {
                return Err(WasmError::TrailingSectionData);
            }
            return Ok(output);
        }
    }
}

fn pop_type(stack: &mut Vec<ValueType>, expected: ValueType) -> Result<(), WasmError> {
    match stack.pop() {
        Some(actual) if actual == expected => Ok(()),
        Some(_) => Err(WasmError::TypeMismatch),
        None => Err(WasmError::StackUnderflow),
    }
}

fn push_type(stack: &mut Vec<ValueType>, ty: ValueType) -> Result<(), WasmError> {
    if stack.len() == MAX_VALUE_STACK {
        return Err(WasmError::StackOverflow);
    }
    stack.push(ty);
    Ok(())
}

fn validate_result_stack(stack: &[ValueType], results: &[ValueType]) -> Result<(), WasmError> {
    if stack == results {
        Ok(())
    } else {
        Err(WasmError::TypeMismatch)
    }
}

fn parse_data(reader: &mut Reader<'_>, output: &mut Vec<DataSegment>) -> Result<(), WasmError> {
    let count = reader.vector_len(64)?;
    for _ in 0..count {
        if reader.u32_leb()? != 0 {
            return Err(WasmError::InvalidDataSegment);
        }
        if reader.byte()? != 0x41 {
            return Err(WasmError::InvalidDataSegment);
        }
        let offset = reader.signed_leb(32)?;
        if offset < 0 || reader.byte()? != 0x0b {
            return Err(WasmError::InvalidDataSegment);
        }
        let length = reader.u32_leb()? as usize;
        let bytes = reader.bytes(length)?.to_vec().into_boxed_slice();
        output.push(DataSegment {
            offset: offset as u32,
            bytes,
        });
    }
    Ok(())
}

impl WasmInstance {
    pub fn instantiate(module: &ValidatedModule) -> Result<Self, WasmError> {
        let length = (module.memory_pages as usize)
            .checked_mul(WASM_PAGE_SIZE)
            .ok_or(WasmError::IntegerOverflow)?;
        let mut memory = alloc::vec![0u8; length].into_boxed_slice();
        for segment in module.data.iter() {
            let start = segment.offset as usize;
            let end = start + segment.bytes.len();
            memory[start..end].copy_from_slice(&segment.bytes);
        }
        Ok(Self { memory })
    }

    pub fn memory(&self) -> &[u8] {
        &self.memory
    }
    pub fn memory_mut(&mut self) -> &mut [u8] {
        &mut self.memory
    }

    pub fn invoke(
        &mut self,
        module: &ValidatedModule,
        fuel: u64,
        mut submit: impl FnMut(&mut [u8], u32) -> i32,
    ) -> Result<i32, WasmError> {
        let body = module
            .bodies
            .get(module.entry_defined_index)
            .ok_or(WasmError::InvalidFunction)?;
        let mut locals = Vec::with_capacity(body.locals.len());
        for ty in body.locals.iter() {
            locals.push(match ty {
                ValueType::I32 => Value::I32(0),
                ValueType::I64 => Value::I64(0),
            });
        }
        let mut stack: Vec<Value> = Vec::new();
        let mut remaining = fuel;
        for instruction in body.code.iter() {
            if remaining == 0 {
                return Err(WasmError::FuelExhausted);
            }
            remaining -= 1;
            match *instruction {
                Instruction::I32Const(value) => push_value(&mut stack, Value::I32(value))?,
                Instruction::I64Const(value) => push_value(&mut stack, Value::I64(value))?,
                Instruction::LocalGet(index) => {
                    let value = *locals.get(index as usize).ok_or(WasmError::InvalidLocal)?;
                    push_value(&mut stack, value)?;
                }
                Instruction::LocalSet(index) => {
                    let value = pop_value(&mut stack)?;
                    let local = locals
                        .get_mut(index as usize)
                        .ok_or(WasmError::InvalidLocal)?;
                    if local.ty() != value.ty() {
                        return Err(WasmError::TypeMismatch);
                    }
                    *local = value;
                }
                Instruction::LocalTee(index) => {
                    let value = *stack.last().ok_or(WasmError::StackUnderflow)?;
                    let local = locals
                        .get_mut(index as usize)
                        .ok_or(WasmError::InvalidLocal)?;
                    if local.ty() != value.ty() {
                        return Err(WasmError::TypeMismatch);
                    }
                    *local = value;
                }
                Instruction::I32Load { offset } => {
                    let address =
                        effective_address(pop_i32(&mut stack)?, offset, 4, self.memory.len())?;
                    push_value(
                        &mut stack,
                        Value::I32(i32::from_le_bytes(
                            self.memory[address..address + 4].try_into().unwrap(),
                        )),
                    )?;
                }
                Instruction::I64Load { offset } => {
                    let address =
                        effective_address(pop_i32(&mut stack)?, offset, 8, self.memory.len())?;
                    push_value(
                        &mut stack,
                        Value::I64(i64::from_le_bytes(
                            self.memory[address..address + 8].try_into().unwrap(),
                        )),
                    )?;
                }
                Instruction::I32Store { offset } => {
                    let value = pop_i32(&mut stack)?;
                    let address =
                        effective_address(pop_i32(&mut stack)?, offset, 4, self.memory.len())?;
                    self.memory[address..address + 4].copy_from_slice(&value.to_le_bytes());
                }
                Instruction::I64Store { offset } => {
                    let value = pop_i64(&mut stack)?;
                    let address =
                        effective_address(pop_i32(&mut stack)?, offset, 8, self.memory.len())?;
                    self.memory[address..address + 8].copy_from_slice(&value.to_le_bytes());
                }
                Instruction::I32Eqz => unary_i32(&mut stack, |a| (a == 0) as i32)?,
                Instruction::I32Eq => binary_i32(&mut stack, |a, b| (a == b) as i32)?,
                Instruction::I32Ne => binary_i32(&mut stack, |a, b| (a != b) as i32)?,
                Instruction::I32Add => binary_i32(&mut stack, i32::wrapping_add)?,
                Instruction::I32Sub => binary_i32(&mut stack, i32::wrapping_sub)?,
                Instruction::I32Mul => binary_i32(&mut stack, i32::wrapping_mul)?,
                Instruction::I32And => binary_i32(&mut stack, |a, b| a & b)?,
                Instruction::I32Or => binary_i32(&mut stack, |a, b| a | b)?,
                Instruction::I32Xor => binary_i32(&mut stack, |a, b| a ^ b)?,
                Instruction::I64Add => binary_i64(&mut stack, i64::wrapping_add)?,
                Instruction::I64Sub => binary_i64(&mut stack, i64::wrapping_sub)?,
                Instruction::I64And => binary_i64(&mut stack, |a, b| a & b)?,
                Instruction::I64Or => binary_i64(&mut stack, |a, b| a | b)?,
                Instruction::I64Xor => binary_i64(&mut stack, |a, b| a ^ b)?,
                Instruction::I32WrapI64 => {
                    let value = pop_i64(&mut stack)?;
                    push_value(&mut stack, Value::I32(value as i32))?;
                }
                Instruction::I64ExtendI32S => {
                    let value = pop_i32(&mut stack)?;
                    push_value(&mut stack, Value::I64(value as i64))?;
                }
                Instruction::I64ExtendI32U => {
                    let value = pop_i32(&mut stack)?;
                    push_value(&mut stack, Value::I64(value as u32 as i64))?;
                }
                Instruction::Drop => {
                    pop_value(&mut stack)?;
                }
                Instruction::Call(HostFunction::Submit) => {
                    let pointer = pop_i32(&mut stack)? as u32;
                    let result = submit(&mut self.memory, pointer);
                    push_value(&mut stack, Value::I32(result))?;
                }
                Instruction::Return | Instruction::End => {
                    if stack.len() != 1 {
                        return Err(WasmError::TypeMismatch);
                    }
                    return pop_i32(&mut stack);
                }
            }
        }
        Err(WasmError::InvalidFunction)
    }
}

fn effective_address(
    base: i32,
    offset: u32,
    width: usize,
    length: usize,
) -> Result<usize, WasmError> {
    let address = (base as u32 as u64)
        .checked_add(offset as u64)
        .ok_or(WasmError::IntegerOverflow)?;
    let end = address
        .checked_add(width as u64)
        .ok_or(WasmError::IntegerOverflow)?;
    if end > length as u64 {
        Err(WasmError::MemoryOutOfBounds)
    } else {
        Ok(address as usize)
    }
}

fn push_value(stack: &mut Vec<Value>, value: Value) -> Result<(), WasmError> {
    if stack.len() == MAX_VALUE_STACK {
        return Err(WasmError::StackOverflow);
    }
    stack.push(value);
    Ok(())
}
fn pop_value(stack: &mut Vec<Value>) -> Result<Value, WasmError> {
    stack.pop().ok_or(WasmError::StackUnderflow)
}
fn pop_i32(stack: &mut Vec<Value>) -> Result<i32, WasmError> {
    match pop_value(stack)? {
        Value::I32(value) => Ok(value),
        _ => Err(WasmError::TypeMismatch),
    }
}
fn pop_i64(stack: &mut Vec<Value>) -> Result<i64, WasmError> {
    match pop_value(stack)? {
        Value::I64(value) => Ok(value),
        _ => Err(WasmError::TypeMismatch),
    }
}
fn unary_i32(stack: &mut Vec<Value>, operation: impl FnOnce(i32) -> i32) -> Result<(), WasmError> {
    let value = pop_i32(stack)?;
    push_value(stack, Value::I32(operation(value)))
}
fn binary_i32(
    stack: &mut Vec<Value>,
    operation: impl FnOnce(i32, i32) -> i32,
) -> Result<(), WasmError> {
    let right = pop_i32(stack)?;
    let left = pop_i32(stack)?;
    push_value(stack, Value::I32(operation(left, right)))
}
fn binary_i64(
    stack: &mut Vec<Value>,
    operation: impl FnOnce(i64, i64) -> i64,
) -> Result<(), WasmError> {
    let right = pop_i64(stack)?;
    let left = pop_i64(stack)?;
    push_value(stack, Value::I64(operation(left, right)))
}
