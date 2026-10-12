#!/usr/bin/env bash
set -e

# Environment paths setup
LLVM_PREFIX="$(brew --prefix llvm)"
export LDFLAGS="-L${LLVM_PREFIX}/lib"
export CPPFLAGS="-I${LLVM_PREFIX}/include"
CLANG_BIN="${LLVM_PREFIX}/bin/clang"
LLVM_AR="${LLVM_PREFIX}/bin/llvm-ar"
LLD_LINK="$(brew --prefix lld)/bin/lld-link"
LD_LLD="$(brew --prefix lld)/bin/ld.lld"
WASM_LD="$(command -v wasm-ld)"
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
          -net none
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
          -net none \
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
          -net none \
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
          -net none
          -serial stdio
        )
        qemu-system-x86_64 "${QEMU_ARGS[@]}"
    fi
}
# Core build logic
build_project() {
    # Check if the SECOND script argument is "-c"
    if [ "$2" = "-c" ] && [ -d "build" ]; then
        rm -rf build
        echo "Removed build folder"
    fi

    # Create build directory if missing
    if [ ! -d "build" ]; then 
        echo "Creating build folder"
        mkdir build
    fi

    echo "--- 0. Building Ring-3 System Shell ---"
    mkdir -p kernel/user-bin
    echo "--- 0.1 Building libemuru and libc demo ---"
    for source in libc/src/crt0.c libc/src/syscall.c libc/src/string.c libc/src/stdlib.c libc/src/unistd.c libc/src/stdio.c; do
      object="build/$(basename "${source%.c}").o"
      $CLANG_BIN -target x86_64-unknown-none-elf -std=c11 -O2 \
        -ffreestanding -fno-builtin -fno-stack-protector -fno-pic \
        -mcmodel=large -mno-red-zone -Wall -Wextra -I libc/include \
        -c "$source" -o "$object"
    done
    $LLVM_AR rcs build/libemuru.a build/crt0.o build/syscall.o build/string.o \
      build/stdlib.o build/unistd.o build/stdio.o
    $CLANG_BIN -target x86_64-unknown-none-elf -std=c11 -O2 \
      -ffreestanding -fno-builtin -fno-stack-protector -fno-pic \
      -mcmodel=large -mno-red-zone -Wall -Wextra -I libc/include \
      -c user/libc_demo.c -o build/libc_demo.o
    $LD_LLD -nostdlib -static --build-id=none -T user/system_shell.ld \
      -o kernel/user-bin/libc-demo.elf build/libc_demo.o build/libemuru.a
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 \
      -O2 \
      -ffreestanding \
      -fno-builtin \
      -fno-stack-protector \
      -fno-pic \
      -mcmodel=large \
      -mno-red-zone \
      -Wall -Wextra \
      -c user/system_shell.c \
      -o build/system_shell.o
    $LD_LLD \
      -nostdlib \
      -static \
      --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/system_shell.elf \
      build/system_shell.o
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 \
      -O2 \
      -ffreestanding \
      -fno-builtin \
      -fno-stack-protector \
      -fno-pic \
      -mcmodel=large \
      -mno-red-zone \
      -Wall -Wextra \
      -c user/hello.c \
      -o build/hello.o
    $LD_LLD \
      -nostdlib \
      -static \
      --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/hello.elf \
      build/hello.o
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 \
      -O2 \
      -ffreestanding \
      -fno-builtin \
      -fno-stack-protector \
      -fno-pic \
      -mcmodel=large \
      -mno-red-zone \
      -Wall -Wextra \
      -c user/upper.c \
      -o build/upper.o
    $LD_LLD \
      -nostdlib \
      -static \
      --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/upper.elf \
      build/upper.o
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 \
      -O2 \
      -ffreestanding \
      -fno-builtin \
      -fno-stack-protector \
      -fno-pic \
      -mcmodel=large \
      -mno-red-zone \
      -Wall -Wextra \
      -c user/crash.c \
      -o build/crash.o
    $LD_LLD \
      -nostdlib \
      -static \
      --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/crash.elf \
      build/crash.o
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 \
      -O2 \
      -ffreestanding \
      -fno-builtin \
      -fno-stack-protector \
      -fno-pic \
      -mcmodel=large \
      -mno-red-zone \
      -Wall -Wextra \
      -c user/fps.c \
      -o build/fps.o
    $LD_LLD \
      -nostdlib \
      -static \
      --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/fps.elf \
      build/fps.o
    $CLANG_BIN \
      -target x86_64-unknown-none-elf \
      -std=c11 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
      -fno-pic -mcmodel=large -mno-red-zone -Wall -Wextra \
      -c user/media.c -o build/media.o
    $LD_LLD \
      -nostdlib -static --build-id=none \
      -T user/system_shell.ld \
      -o kernel/user-bin/media.elf \
      build/media.o

    echo "--- 0.4 Compiling Filesystem WASM Drivers ---"
    mkdir -p build/drivers
    $CLANG_BIN \
      --target=wasm32-unknown-unknown -O2 -ffreestanding -fno-builtin \
      -fno-stack-protector -c drivers/rayleigh_probe.c -o build/drivers/rayleigh-probe.o
    $WASM_LD \
      --no-entry --export=driver_main --import-undefined \
      --initial-memory=65536 --max-memory=65536 \
      build/drivers/rayleigh-probe.o -o build/drivers/rayleigh-probe.wasm
    printf '%s\n' '/system/drivers/rayleigh-probe.wasm' > build/drivers/index
    echo "  -> compiled build/drivers/rayleigh-probe.wasm"

    echo "--- 0.5 Building System Package ---"
    python3 tools/emuru_image.py package \
      --manifest system/manifest.json \
      --output build/system.pkg \
      --root . \
      --data-dir data \
      --transcode-media

    echo "--- 1. Building Rust Kernel ---"
    # Navigate to the rust crate, add target, and compile staticlib
    cd kernel
    rustup target add x86_64-pc-windows-gnu
    KERNEL_FEATURES=""
    if [ "${EMURU_BOOT_TESTS:-0}" = "1" ]; then
      KERNEL_FEATURES="boot-tests,boot-verbose"
    fi
    if [ "${EMURU_LONG_TRACE:-0}" = "1" ]; then
      KERNEL_FEATURES="${KERNEL_FEATURES:+${KERNEL_FEATURES},}trace-long"
    fi
    if [ -n "$KERNEL_FEATURES" ]; then
      cargo build --target x86_64-pc-windows-gnu --release --features "$KERNEL_FEATURES"
    else
      cargo build --target x86_64-pc-windows-gnu --release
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
elif [ "$1" = "boot-bench" ]; then
    python3 tools/emuru_boot_bench.py "${@:2}"
elif [ "$1" = "trace-build" ]; then
    EMURU_LONG_TRACE=1 build_project "$@"
else
    echo "Usage: $0 build [-c] | trace-build | run [-headless|-g|-o|-utm] | test | perf | boot-bench [options]"
    exit 1
fi
