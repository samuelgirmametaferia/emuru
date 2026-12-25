# What is not done yet

Nothing on this page exists unless it says so.

## Authority

See the end of [ark.md](ark.md).

## Kernel and drivers

- **Drivers that can crash.** The kernel runs sandboxed WebAssembly drivers (`kernel/src/driver/`), but only a GPU probe and the clock use it. NVMe, virtio and Ethernet are compiled in, so a bug there takes the machine down. The aim is to load them from `/system/drivers/`, and to stop and reload one that faults while everything else keeps running.
- **Services out of the kernel.** System readouts and the boot splash still live in ring 0.
- **Hardware.** USB input, a display path for real graphics cards, power-off through ACPI, and IOMMU support for Intel VT-d and AMD-Vi.

## Programs

- A raw terminal mode, so full-screen programs work in the shell, and a separate stderr.
- Enough of ISO C and POSIX to build Lua, SQLite and zlib unmodified.
- Linux programs, by translating their system calls to Emuru's objects. It would be optional: nothing native would depend on it, and a Linux uid 0 would get no extra authority.

## SIS: one binary for every processor

SIS is how Emuru stays processor-agnostic. Programs, drivers and desktops
ship as **SIS modules**. At install or load time Emuru verifies each module
and compiles it, ahead of time, to the machine's native code, then caches
the result. Nothing above the per-architecture HAL contains x86 or ARM
instructions.

### Decision: SIS v0 is WebAssembly with 64-bit memory, plus Emuru imports

| Option | For | Against | Verdict |
|---|---|---|---|
| A new bytecode | total control | needs our own compiler front end for C, Rust and Zig; years of work | no |
| LLVM IR | rich | unstable between LLVM versions, not designed for safe verification | no |
| **WebAssembly core + memory64** | stable binary format; type-checkable in one linear pass; clang, Rust and Zig already emit it; the kernel already verifies a profile of it (`driver/wasm.rs`) | no SIMD or threads in the MVP, so those come as proposals or Emuru extensions | **yes** |

Verified on the build host (clang 23):
- `clang --target=wasm64-unknown-unknown` compiles Emuru's own C (`user/bin/cu_regex.c`) unchanged.
- `wasm-ld` links a freestanding module; a 64-bit Fibonacci exports as a 421-byte module.

So every Emuru program written in C, Rust or Zig can become SIS with an existing compiler, while Emuru keeps full control of what runs.

### What a SIS module is

A valid WebAssembly binary (version 1) that:
1. Uses **memory64** for its single linear memory, so pointers are 64-bit, as on the native ABI.
2. Imports only from the `emuru` module. Each import is one capability-checked kernel operation (for example `emuru.window_present`, `emuru.ark_call`, `emuru.rl_submit`). There is no ambient access: an import a module was not granted at spawn traps when it is linked.
3. Carries a custom section `sis.manifest` with:
   - its kind (app, tool, driver or rice);
   - the device class for drivers;
   - the grants it declares (the same vocabulary as `/system/apps/*.app`);
   - the minimum SIS version.
4. Exports `_start` (programs) or a class entry table (drivers).

### Verification (before any compilation)

The full validator generalises `driver/wasm.rs` from its integer-only driver profile to the whole core:
- i32, i64, f32 and f64;
- tables and `call_indirect`, with a signature check;
- bulk memory;
- memory64 bounds;
- multi-value returns.

Rejected outright:
- imports outside `emuru`;
- more than one memory;
- start functions that run before capabilities exist;
- modules above their declared size limits.

Validation is a single linear pass, O(code size), with bounded stack depth. A module that verifies cannot reach memory outside its own linear memory, cannot call outside its imports, and cannot forge a capability.

### Compilation (load time, ahead of time)

1. **Decode** to a compact op stream, reusing the verifier's decoding.
2. **Lower** each function to a simple SSA-like form, convert the operand stack to virtual registers, and fold constants and address calculations.
3. **Allocate registers** with linear scan, which compiles fast and produces good enough code at load time.
4. **Emit native code** for x86-64 in v0, then AArch64:
   - **Memory bounds:** with 64-bit pointers and guard pages, untrusted modules get one compare-and-branch per access. Trusted native apps may rely on page tables alone.
   - **Calls through tables:** checked against the table and the expected signature.
   - **Fuel** (drivers only): a counter decremented on loop back-edges.
5. **Cache** the result as `/system/cache/sis/<module-hash>-<cpu>-<compiler>.bin` and map it executable, never writable (W^X). A cache hit costs one hash.

**Target:** hot loops (memcpy, sha256, the Rayleigh command encoder) within **1.25×** of the same C compiled natively by clang `-O2`.

### Where it lives

The compiler is a `no_std` Rust crate (`sis/`) with host-side tests: it compiles a module and runs the result inside a normal process on the build machine. It can therefore be developed and benchmarked without booting Emuru, and the kernel links the same crate.

### Milestones

| | Deliverable | Proof |
|---|---|---|
| S0 | `sis/` crate: full validator, x86-64 code generation for integer code, host test runner | `fib`, `sha256` and `cu_regex` match native results; benchmarks recorded |
| S1 | floating point, tables, bulk memory; the `emuru.*` import ABI | a SIS build of `grep` runs on Emuru and passes `selftest`'s grep checks |
| S2 | the kernel loads SIS programs (the spawn allowlist accepts `.sis`); native cache | `sh` and all tools as SIS; `selftest` 57/57 |
| S3 | drivers as SIS with fuel (replaces the interpreter on hot paths) | the virtio-input class driver, generated and conformance-tested |
| S4 | AArch64 back end and HAL | the same SIS binaries run on AArch64 QEMU |
