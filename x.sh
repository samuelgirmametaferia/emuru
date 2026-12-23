#!/usr/bin/env bash
set -e

# Environment paths setup
if command -v brew >/dev/null 2>&1; then
    LLVM_PREFIX="$(brew --prefix llvm)"
    export LDFLAGS="-L${LLVM_PREFIX}/lib"
    export CPPFLAGS="-I${LLVM_PREFIX}/include"
    CLANG_BIN="${LLVM_PREFIX}/bin/clang"
    LLVM_AR="${LLVM_PREFIX}/bin/llvm-ar"
    LLD_LINK="$(brew --prefix lld)/bin/lld-link"
    LD_LLD="$(brew --prefix lld)/bin/ld.lld"
else
    # Linux hosts: the distribution LLVM toolchain provides every tool.
    CLANG_BIN="$(command -v clang)"
    LLVM_AR="$(command -v llvm-ar)"
    LLD_LINK="$(command -v lld-link)"
    LD_LLD="$(command -v ld.lld)"
fi
WASM_LD="$(command -v wasm-ld)"
# The kernel needs build-std, which requires a nightly toolchain.
if command -v rustup >/dev/null 2>&1 || [ -x "$HOME/.cargo/bin/rustup" ]; then
    export PATH="$HOME/.cargo/bin:$PATH"
    CARGO="cargo +${EMURU_RUST_TOOLCHAIN:-nightly}"
    RUSTUP="rustup"
else
    CARGO="cargo"
    RUSTUP="true"
fi
run_project() {
    if [ ! -f "build/emuru-system.img" ]; then
        echo "Error: build/emuru-system.img not found. Please build the project first."
        exit 1
    fi
    if [ "$2" = "-utm" ]; then
        exec tools/run-emuru-utm.sh
    fi

    # Check for -img mode
    USE_IMG=false
    if [ "$2" = "-img" ] || [ "$3" = "-img" ]; then
        USE_IMG=true
        if [ ! -f "build/emuru.img" ]; then
            echo "Error: build/emuru.img not found. Please build the project first."
            exit 1
        fi
    else
        if [ ! -f "build/emuru.iso" ]; then
            echo "Error: build/emuru.iso not found. Please build the project first."
            exit 1
        fi
    fi

    if [ "$2" = "-headless" ]; then
        TIMEOUT="${EMURU_TIMEOUT:-30}"
        SMP_CPUS="${EMURU_CPUS:-2}"
        VM_MEMORY="${EMURU_MEMORY:-1G}"
        VM_CPU="${EMURU_CPU:-qemu64,+apic}"
        LOG_FILE="/tmp/emuru_headless.log"
        echo "=== Emuru automated run (${SMP_CPUS} CPUs, ${VM_MEMORY} RAM, timeout ${TIMEOUT}s) ==="
        echo "Serial log → $LOG_FILE"
        echo ""

        QEMU_ARGS=(
          -machine q35
          -vga none
          -accel tcg
          -drive if=pflash,format=raw,readonly=on,file=edk2-code.fd
          -drive if=pflash,format=raw,file=edk2-vars.fd
          $([ "$USE_IMG" = true ] && echo "-drive format=raw,file=build/emuru.img" || echo "-cdrom build/emuru.iso")
          -drive if=none,format=raw,id=emuru-nvme,file=build/emuru-system.img
          -device virtio-iommu-pci,boot-bypass=on,granule=4k
          -device nvme,drive=emuru-nvme,serial=EMURU0001
          -device virtio-gpu-pci,edid=on,xres=1920,yres=1080,iommu_platform=on
          -m "$VM_MEMORY"
          -smp "$SMP_CPUS"
          -cpu "$VM_CPU"
          -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on
          -nographic
          -serial mon:stdio
          -no-reboot
        )
        if [ "${EMURU_QEMU_SNAPSHOT:-0}" = "1" ]; then
            QEMU_ARGS+=( -snapshot )
        fi

        # Run QEMU in the background and continuously watch the serial log. It
        # stops as soon as the run has passed, panicked or timed out.
        set +e
        qemu-system-x86_64 "${QEMU_ARGS[@]}" >"$LOG_FILE" 2>&1 &
        QEMU_PID=$!
        ELAPSED=0
        while kill -0 "$QEMU_PID" 2>/dev/null && [ "$ELAPSED" -lt "$TIMEOUT" ]; do
            if grep -q "EMURU: TESTS_PASSED\|EMURU: system shell scheduled\|EMURU PANIC" "$LOG_FILE"; then
                break
            fi
            sleep 1
            ELAPSED=$((ELAPSED + 1))
        done
        if kill -0 "$QEMU_PID" 2>/dev/null; then
            kill "$QEMU_PID" 2>/dev/null
        fi
        wait "$QEMU_PID"
        EXIT_CODE=$?
        set -e
        cat "$LOG_FILE"

        echo ""
        echo "=== Summary ==="

        if grep -q "EMURU: TESTS_PASSED" "$LOG_FILE"; then
            echo "RESULT: PASS"
            grep "EMURU:" "$LOG_FILE" | tail -20
            exit 0
        fi

        if grep -q "EMURU: system shell scheduled" "$LOG_FILE"; then
            echo "RESULT: PASS (production shell scheduled)"
            grep "EMURU:" "$LOG_FILE" | tail -20
            exit 0
        fi

        if grep -q "EMURU PANIC" "$LOG_FILE"; then
            echo "RESULT: PANIC"
            grep -A2 "EMURU PANIC\|EMURU:.*FAIL\|Error:" "$LOG_FILE" | head -30
            exit 1
        fi

        if [ "$ELAPSED" -ge "$TIMEOUT" ]; then
            echo "RESULT: TIMEOUT (${TIMEOUT}s)"
        else
            echo "RESULT: HANG/INCOMPLETE (exit $EXIT_CODE)"
        fi

        echo ""
        echo "=== Last 30 serial lines ==="
        grep "EMURU:" "$LOG_FILE" | tail -30

        if [ -z "$(grep 'EMURU:' "$LOG_FILE")" ]; then
            echo "(no EMURU serial output — kernel may not have reached test harness)"
            tail -20 "$LOG_FILE"
        fi

        echo ""
        echo "Full log: $LOG_FILE"
        exit 1

    elif [ "$2" = "-g" ] || [ "$3" = "-g" ]; then
        echo "Starting QEMU with GDB server on tcp:1234."

        qemu-system-x86_64 \
          -machine q35 \
          -vga none \
          -drive if=pflash,format=raw,readonly=on,file=edk2-code.fd \
          -drive if=pflash,format=raw,file=edk2-vars.fd \
          $([ "$USE_IMG" = true ] && echo "-drive format=raw,file=build/emuru.img" || echo "-cdrom build/emuru.iso") \
          -drive if=none,format=raw,id=emuru-nvme,file=build/emuru-system.img \
          -device virtio-iommu-pci,boot-bypass=on,granule=4k \
          -device nvme,drive=emuru-nvme,serial=EMURU0001 \
          -device virtio-gpu-pci,edid=on,xres=1920,yres=1080,iommu_platform=on \
          -m 512M \
          -cpu max \
          -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on \
          -serial stdio \
          -gdb tcp::1234 &

        QEMU_PID=$!
        sleep 0.5
        sleep 0.5

        if command -v gdb >/dev/null 2>&1; then
            GDB_BIN=gdb
        elif command -v rust-gdb >/dev/null 2>&1; then
            GDB_BIN=rust-gdb
        else
            echo "Error: neither gdb nor rust-gdb is installed." >&2
            exit 1
        fi

        SYMBOL_FILE="$(pwd)/build/BOOTX64.EFI"
        if [ -n "$3" ] && [ -f "$3" ]; then
            SYMBOL_FILE="$3"
        fi

        if [ "$(uname)" = "Darwin" ]; then
            GDB_CMD="cd '$(pwd)'; $GDB_BIN -ex 'file $SYMBOL_FILE' -ex 'target remote localhost:1234' -ex 'set pagination off' -ex 'continue'"
            osascript -e "tell application \"Terminal\" to do script \"$GDB_CMD\""
        else
            echo "Opening local gdb ($GDB_BIN) to target remote localhost:1234 and loading symbols from $SYMBOL_FILE"
            $GDB_BIN -ex "file $SYMBOL_FILE" -ex "target remote localhost:1234" -ex "set pagination off" -ex "continue" &
        fi

        wait $QEMU_PID

    elif [ "$2" = "-o" ]; then
        LOG_FILE="/tmp/qemu_ap.log"
        echo "Starting QEMU with interrupt logging → $LOG_FILE"

        qemu-system-x86_64 \
          -machine q35 \
          -vga none \
          -accel tcg \
          -drive if=pflash,format=raw,readonly=on,file=edk2-code.fd \
          -drive if=pflash,format=raw,file=edk2-vars.fd \
          $([ "$USE_IMG" = true ] && echo "-drive format=raw,file=build/emuru.img" || echo "-cdrom build/emuru.iso") \
          -drive if=none,format=raw,id=emuru-nvme,file=build/emuru-system.img \
          -device virtio-iommu-pci,boot-bypass=on,granule=4k \
          -device nvme,drive=emuru-nvme,serial=EMURU0001 \
          -device virtio-gpu-pci,edid=on,xres=1920,yres=1080,iommu_platform=on \
          -m 512M \
          -smp 4,sockets=1,cores=4,threads=1 \
          -cpu qemu64,+apic \
          -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on \
          -serial stdio \
          -d int,cpu_reset \
          -D "$LOG_FILE" \
          -no-reboot

        echo ""
        echo "=== Triple Faults / CPU Resets ==="
        grep -A 20 "check_exception\|cpu_reset\|Triple fault" "$LOG_FILE" | head -100

        echo ""
        echo "=== Last 50 log lines ==="
        tail -50 "$LOG_FILE"

        echo ""
        echo "Full log at: $LOG_FILE"

    else
        echo "Starting Emuru interactive display; the terminal remains attached until QEMU exits (Ctrl-C stops it)."
        QEMU_ARGS=(
          -machine q35
          -vga none
          -drive if=pflash,format=raw,readonly=on,file=edk2-code.fd
          -drive if=pflash,format=raw,file=edk2-vars.fd
          $([ "$USE_IMG" = true ] && echo "-drive format=raw,file=build/emuru.img" || echo "-cdrom build/emuru.iso")
          -drive if=none,format=raw,id=emuru-nvme,file=build/emuru-system.img
          -device virtio-iommu-pci,boot-bypass=on,granule=4k
          -device nvme,drive=emuru-nvme,serial=EMURU0001
          -device virtio-gpu-pci,edid=on,xres=1920,yres=1080,iommu_platform=on
          -m 4G
          -smp 12
          -cpu max
          -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on
          -serial stdio
        )
        qemu-system-x86_64 "${QEMU_ARGS[@]}"
    fi
}
# Core build logic
build_project() {
    # Flags after the command: -c cleans the build folder first; -t builds the
    # test configuration (in-kernel boot tests, the shell self-test script,
    # kernel debug info). Without -t the image is the production build: no
    # tests, NDEBUG, one codegen unit, no debug info, stripped binaries.
    local clean=0 tests="${EMURU_BOOT_TESTS:-0}"
    for arg in "${@:2}"; do
        case "$arg" in
            -c) clean=1 ;;
            -t) tests=1 ;;
        esac
    done
    EMURU_BOOT_TESTS="$tests"
    export EMURU_SELFTEST="$tests"
    if [ "$clean" = "1" ] && [ -d "build" ]; then
        rm -rf build
        echo "Removed build folder"
    fi
    if [ "$tests" = "1" ]; then echo "--- configuration: tests (-t) ---"; else echo "--- configuration: production ---"; fi

    # Create build directory if missing
    if [ ! -d "build" ]; then 
        echo "Creating build folder"
        mkdir build
    fi

    echo "--- 0. Building Ring-3 userspace (libemuru, tools, apps, rices) ---"
    echo "--- 0.1 Building libemuru (ISO C library + Emuru object API) ---"
    USER_CFLAGS=(-target x86_64-unknown-none-elf -std=c11 -O2 -ffreestanding -fno-builtin
      -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone -msse2 -Wall -Wextra -Wshadow
      -I libc/include)
    if [ "$tests" != "1" ]; then USER_CFLAGS+=(-DNDEBUG); fi
    mkdir -p build/libc build/ui build/apps
    LIBC_OBJECTS=()
    for source in libc/src/*.c; do
      object="build/libc/$(basename "${source%.c}").o"
      $CLANG_BIN "${USER_CFLAGS[@]}" -c "$source" -o "$object"
      LIBC_OBJECTS+=("$object")
    done
    rm -f build/libemuru.a
    $LLVM_AR rcs build/libemuru.a "${LIBC_OBJECTS[@]}"
    UI_OBJECTS=()
    for source in user/ui/*.c; do
      object="build/ui/$(basename "${source%.c}").o"
      $CLANG_BIN "${USER_CFLAGS[@]}" -c "$source" -o "$object"
      UI_OBJECTS+=("$object")
    done
    rm -f build/libui.a
    $LLVM_AR rcs build/libui.a "${UI_OBJECTS[@]}"
    echo "--- 0.15 Building command-line tools and first-process programs ---"
    mkdir -p build/cu build/bin
    CU_OBJECTS=()
    for source in user/bin/cu.c user/bin/cu_regex.c; do
      object="build/cu/$(basename "${source%.c}").o"
      $CLANG_BIN "${USER_CFLAGS[@]}" -I user/bin -c "$source" -o "$object"
      CU_OBJECTS+=("$object")
    done
    rm -f build/libcu.a build/bin/*.elf
    $LLVM_AR rcs build/libcu.a "${CU_OBJECTS[@]}"
    for source in user/bin/*.c; do
      name="$(basename "${source%.c}")"
      case "$name" in cu|cu_regex) continue ;; esac
      $CLANG_BIN "${USER_CFLAGS[@]}" -I user/bin -c "$source" -o "build/cu/$name.o"
      $LD_LLD -nostdlib -static --build-id=none -T user/user.ld \
        -o "build/bin/$name.elf" "build/cu/$name.o" build/libcu.a build/libui.a build/libemuru.a
    done
    echo "  -> $(ls build/bin/*.elf | wc -l) programs in build/bin"
    echo "--- 0.16 Building TinyCC (on-device C compiler) and its toolchain ---"
    $CLANG_BIN "${USER_CFLAGS[@]}" -std=gnu11 -w -I ports/tinycc -c ports/tinycc/tcc.c -o build/cu/tcc.o
    $LD_LLD -nostdlib -static --build-id=none -T user/user.ld \
      -o build/bin/tcc.elf build/cu/tcc.o build/libemuru.a
    rm -rf build/toolchain && mkdir -p build/toolchain/lib/tcc build/toolchain/obj
    for source in libtcc1.c va_list.c builtin.c stdatomic.c; do
      $CLANG_BIN "${USER_CFLAGS[@]}" -std=gnu11 -w -I ports/tinycc -I ports/tinycc/include \
        -c "ports/tinycc/lib/$source" -o "build/toolchain/obj/${source%.c}.o"
    done
    $LLVM_AR rcs build/toolchain/lib/tcc/libtcc1.a build/toolchain/obj/*.o
    cp build/libc/crt0.o build/toolchain/lib/crt0.o
    cp build/libemuru.a build/toolchain/lib/libc.a
    echo "--- 0.2 Building desktop applications ---"
    rm -f build/apps/*.o build/apps/*.elf
    for source in user/apps/*.c; do
      name="$(basename "${source%.c}")"
      $CLANG_BIN "${USER_CFLAGS[@]}" -c "$source" -o "build/apps/$name.o"
      $LD_LLD -nostdlib -static --build-id=none -T user/user.ld \
        -o "build/apps/$name.elf" "build/apps/$name.o" build/libui.a build/libemuru.a
    done
    echo "--- 0.25 Building rices ---"
    RICE_DIRS=()
    for dir in rices/*/ ${EMURU_RICE_PATH:+$EMURU_RICE_PATH/}; do
      [ -f "${dir}rice.ini" ] && RICE_DIRS+=("${dir%/}")
    done
    rm -rf build/rices
    for dir in "${RICE_DIRS[@]}"; do
      rice_name="$(sed -n 's/^name=//p' "$dir/rice.ini" | head -1)"
      echo "  rice: $rice_name ($dir)"
      mkdir -p "build/rices/$rice_name/assets" "build/rices/$rice_name/obj"
      RICE_OBJECTS=()
      for source in "$dir"/*.c; do
        object="build/rices/$rice_name/obj/$(basename "${source%.c}").o"
        $CLANG_BIN "${USER_CFLAGS[@]}" -I user/ui -c "$source" -o "$object"
        RICE_OBJECTS+=("$object")
      done
      $LD_LLD -nostdlib -static --build-id=none -T user/user.ld \
        -o "build/rices/$rice_name/desktop.elf" "${RICE_OBJECTS[@]}" build/libui.a build/libemuru.a
      cp "$dir/theme.ini" "$dir/rice.ini" "build/rices/$rice_name/"
      if [ -f "$dir/bake.py" ]; then
        python3 "$dir/bake.py" "build/rices/$rice_name/assets"
      fi
      if [ -d "$dir/assets" ]; then cp -r "$dir"/assets/. "build/rices/$rice_name/assets/"; fi
    done
    echo "--- 0.3 Baking SDF fonts, desktop assets and models ---"
    if [ ! -f build/sdf/.stamp ] || [ tools/bake_sdf.py -nt build/sdf/.stamp ]; then
      python3 tools/bake_sdf.py build/sdf && touch build/sdf/.stamp
    fi
    if [ ! -f build/assets/.stamp ] || [ tools/bake_assets.py -nt build/assets/.stamp ] || [ tools/bake_wallpapers.py -nt build/assets/.stamp ]; then
      python3 tools/bake_assets.py build/assets && python3 tools/bake_wallpapers.py build/assets && touch build/assets/.stamp
    fi
    if [ -f tools/bake_models.py ] && { [ ! -f build/models/.stamp ] || [ tools/bake_models.py -nt build/models/.stamp ]; }; then
      python3 tools/bake_models.py build/models && touch build/models/.stamp
    fi
    if [ -f tools/bake_video.py ] && [ ! -f build/media/.stamp ]; then
      python3 tools/bake_video.py build/media && touch build/media/.stamp
    fi
    if [ "$tests" != "1" ]; then
      # Production: drop symbols from every program the image carries.
      LLVM_STRIP="$(dirname "$LLVM_AR")/llvm-strip"
      if [ -x "$LLVM_STRIP" ]; then
        "$LLVM_STRIP" --strip-all build/bin/*.elf build/apps/*.elf build/rices/*/desktop.elf
      fi
    fi
    python3 tools/gen_manifest.py . build/manifest.json "${EMURU_RICE:-ledger}"

    echo "--- 0.4 Compiling Filesystem WASM Drivers ---"
    mkdir -p build/drivers
    $CLANG_BIN \
      --target=wasm32-unknown-unknown -O2 -ffreestanding -fno-builtin \
      -fno-stack-protector -c drivers/rayleigh_probe.c -o build/drivers/rayleigh-probe.o
    $WASM_LD \
      --no-entry --export=driver_main --import-undefined \
      --initial-memory=65536 --max-memory=65536 \
      build/drivers/rayleigh-probe.o -o build/drivers/rayleigh-probe.wasm
    $CLANG_BIN \
      --target=wasm32-unknown-unknown -O2 -ffreestanding -fno-builtin \
      -fno-stack-protector -c drivers/rtc.c -o build/drivers/rtc.o
    $WASM_LD \
      --no-entry --export=driver_main --import-undefined \
      --initial-memory=65536 --max-memory=65536 -z stack-size=8192 \
      build/drivers/rtc.o -o build/drivers/rtc.wasm
    # Each line: a driver and exactly the capabilities it is granted.
    printf '%s\n' '/system/drivers/rayleigh-probe.wasm' '/system/drivers/rtc.wasm ports=0x70:2 clock' > build/drivers/index
    echo "  -> compiled build/drivers/rayleigh-probe.wasm build/drivers/rtc.wasm"

    echo "--- 0.5 Building System Package ---"
    python3 tools/emuru_image.py package \
      --manifest build/manifest.json \
      --output build/system.pkg \
      --root . \
      --data-dir data \
      --transcode-media

    echo "--- 1. Building Rust Kernel ---"
    # Navigate to the rust crate, add target, and compile staticlib
    cd kernel
    # build-std compiles core/alloc for the target; no prebuilt target std needed.
    KERNEL_FEATURES=""
    if [ "${EMURU_BOOT_TESTS:-0}" = "1" ]; then
      KERNEL_FEATURES="boot-tests,boot-verbose"
    fi
    if [ "${EMURU_LONG_TRACE:-0}" = "1" ]; then
      KERNEL_FEATURES="${KERNEL_FEATURES:+${KERNEL_FEATURES},}trace-long"
    fi
    if [ "$tests" != "1" ]; then
      export CARGO_PROFILE_RELEASE_DEBUG=0 CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1
    else
      unset CARGO_PROFILE_RELEASE_DEBUG CARGO_PROFILE_RELEASE_CODEGEN_UNITS
    fi
    if [ -n "$KERNEL_FEATURES" ]; then
      $CARGO build --target x86_64-pc-windows-gnu --release --features "$KERNEL_FEATURES"
    else
      $CARGO build --target x86_64-pc-windows-gnu --release
    fi
    cd ..

    echo "--- 2. Compiling C Bootloader ---"
    $CLANG_BIN \
      -target x86_64-unknown-windows \
      -ffreestanding \
      -fshort-wchar \
      -mno-red-zone \
      -g \
      -Iinclude \
      -Iinclude/X64 \
      -c boot.c -o build/boot.o

    echo "--- 3. Linking EFI Executable with Rust Library ---"
    KERNEL_LIB="kernel/target/x86_64-pc-windows-gnu/release/libkernel.a"
    if [ ! -f "$KERNEL_LIB" ]; then
        KERNEL_LIB="$(ls -t kernel/target/x86_64-pc-windows-gnu/release/deps/libkernel-*.a 2>/dev/null | head -1)"
    fi
    if [ -z "$KERNEL_LIB" ] || [ ! -f "$KERNEL_LIB" ]; then
        echo "Error: libkernel.a not found after cargo build"
        exit 1
    fi
    echo "Using kernel library: $KERNEL_LIB"
    # Statically link boot.o and the libkernel.a output from Cargo together
    $LLD_LINK \
      -subsystem:efi_application \
      -nodefaultlib \
      -debug \
      -dll \
      -entry:efi_main \
      -out:build/BOOTX64.EFI \
      build/boot.o \
      "$KERNEL_LIB"

    echo "--- 4. Creating UEFI Bootable Disk Images ---"
    PACKAGE_BYTES=$(wc -c < build/system.pkg | tr -d ' ')
    BOOT_BYTES=$(wc -c < build/BOOTX64.EFI | tr -d ' ')
    MEDIA_MIB=$(( (PACKAGE_BYTES + BOOT_BYTES + 4 * 1024 * 1024 + 1024 * 1024 - 1) / (1024 * 1024) ))
    if [ "$MEDIA_MIB" -lt 64 ]; then MEDIA_MIB=64; fi
    dd if=/dev/zero of=build/emuru.img bs=1M count="$MEDIA_MIB" status=none

    # Format the disk image as FAT32 using mtools
    mformat -F -i build/emuru.img ::

    # Create directory structure and copy EFI files
    mkdir -p esp/EFI/BOOT esp/EFI/EMURU
    cp build/BOOTX64.EFI esp/EFI/BOOT/BOOTX64.EFI
    cp build/system.pkg esp/EFI/EMURU/SYSTEM.PKG

    # Inject files into the disk image
    mcopy -i build/emuru.img -s esp/* ::/

    # Clean up temporary directory
    rm -rf esp

    python3 tools/emuru_image.py disk \
      --output build/emuru-system.img \
      --size-mib "${EMURU_SYSTEM_DISK_MIB:-256}"

    if ! command -v xorriso >/dev/null 2>&1; then
        echo "xorriso not installed: skipping ISO (use 'run -img')."
        echo "Successfully generated boot media, system.pkg, and the GPT NVMe system disk."
        return 0
    fi
    echo "--- 5. Creating UEFI Bootable ISO ---"
    # Keep enough headroom for release builds with debug information and the
    # checked driver runtime. A fixed 2.88 MiB floppy image no longer fits the
    # EFI executable, so use a no-emulation 16 MiB FAT image.
    EFI_BOOT_MIB=$(( (PACKAGE_BYTES + BOOT_BYTES + 4 * 1024 * 1024 + 1024 * 1024 - 1) / (1024 * 1024) ))
    if [ "$EFI_BOOT_MIB" -lt 16 ]; then EFI_BOOT_MIB=16; fi
    if [ "$EFI_BOOT_MIB" -gt 31 ]; then
        echo "Error: boot package plus /data exceeds the 31 MiB El Torito EFI limit." >&2
        echo "Use shorter media, or keep large originals on a separate data disk." >&2
        exit 1
    fi
    EFI_BOOT_KIB=$((EFI_BOOT_MIB * 1024))
    dd if=/dev/zero of=build/efiboot.img bs=1024 count=$EFI_BOOT_KIB status=none

    mformat -i build/efiboot.img ::

    # Create EFI directory structure in the boot image
    mmd -i build/efiboot.img ::/EFI
    mmd -i build/efiboot.img ::/EFI/BOOT
    mmd -i build/efiboot.img ::/EFI/EMURU

    # Copy EFI executable to standard path
    mcopy -i build/efiboot.img build/BOOTX64.EFI ::/EFI/BOOT/bootx64.efi
    mcopy -i build/efiboot.img build/system.pkg ::/EFI/EMURU/SYSTEM.PKG

    # Create ISO staging directory
    mkdir -p build/iso_root
    cp build/efiboot.img build/iso_root/

    BOOT_LOAD_SIZE=$((EFI_BOOT_KIB * 1024 / 512))

    # Compile El Torito UEFI Hybrid ISO with embedded FAT boot image
    xorriso -as mkisofs \
      -R -J \
      -V "EMURU" \
      -no-emul-boot \
      -boot-load-size "$BOOT_LOAD_SIZE" \
      -eltorito-boot efiboot.img \
      -eltorito-platform efi \
      -o build/emuru.iso \
      build/iso_root

    # Clean up temporary files
    rm -rf build/iso_root build/efiboot.img

    echo "Successfully generated boot media, system.pkg, and the GPT NVMe system disk."

}

# --- Script Entry Point ---

if [ "$1" = "build" ]; then
    build_project "$@"
elif [ "$1" = "run" ]; then
    run_project "$@"
elif [ "$1" = "test" ]; then
    EMURU_BOOT_TESTS=1 build_project "$@"
    run_project run -headless -img
elif [ "$1" = "perf" ]; then
    # Deterministic build -> SMP feature suite -> in-OS PERF_REPORT loop.
    # UTM/VirGL uses the same image through `./x.sh run -utm`.
    EMURU_BOOT_TESTS=1 build_project "$@"
    EMURU_TIMEOUT="${EMURU_TIMEOUT:-90}" EMURU_CPUS="${EMURU_CPUS:-6}" \
        run_project run -headless
elif [ "$1" = "desktop" ]; then
    # Linux: boots the desktop in a window with KVM and VirGL host-GPU
    # acceleration (use `desktop -sw` for a CPU-only virtio-gpu).
    if [ "$2" = "-sw" ]; then
        exec python3 tools/emuru_vm.py --cpus "${EMURU_CPUS:-4}" --keep
    fi
    # QEMU's GTK window cannot hold a GL context under Wayland (black screen,
    # "eglMakeCurrent failed"); SDL can. EMURU_DISPLAY=gtk|sdl overrides.
    display="${EMURU_DISPLAY:-$([ -n "$WAYLAND_DISPLAY" ] && echo sdl || echo gtk)}"
    exec python3 tools/emuru_vm.py --gl --display "$display" --cpus "${EMURU_CPUS:-4}" --keep
elif [ "$1" = "boot-bench" ]; then
    python3 tools/emuru_boot_bench.py "${@:2}"
elif [ "$1" = "trace-build" ]; then
    EMURU_LONG_TRACE=1 build_project "$@"
else
    echo "Usage: $0 build [-c] [-t] | trace-build | desktop [-sw] | run [-headless|-g|-o|-utm] | test | perf | boot-bench [options]"
    exit 1
fi
