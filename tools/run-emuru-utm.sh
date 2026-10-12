#!/usr/bin/env bash
set -euo pipefail

readonly VM_NAME="Emuru GPU"
readonly UTM_APP="/Applications/UTM.app"
readonly UTMCTL="${UTM_APP}/Contents/MacOS/utmctl"
readonly PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
readonly VM_BUNDLE="${HOME}/Library/Containers/com.utmapp.UTM/Data/Documents/${VM_NAME}.utm"
readonly VM_DATA="${VM_BUNDLE}/Data"
readonly SERIAL_LOG="${PROJECT_ROOT}/build/emuru-utm-serial.log"
readonly SCREENSHOT="${PROJECT_ROOT}/build/emuru-utm-screen.png"
readonly SERIAL_PORT="${EMURU_UTM_SERIAL_PORT:-4444}"
readonly TIMEOUT_SECONDS="${EMURU_GPU_TIMEOUT:-90}"

if [ ! -x "${UTMCTL}" ]; then
    echo "Error: UTM is not installed in /Applications."
    echo "Install it with: brew install --cask utm"
    exit 1
fi
if ! codesign --verify --deep --strict "${UTM_APP}" >/dev/null 2>&1; then
    echo "Error: UTM.app is present but its code signature is invalid or incomplete."
    echo "Reinstall UTM from the official release, then rerun: ./x.sh run -utm"
    exit 1
fi
if [ ! -f "${PROJECT_ROOT}/build/emuru.iso" ] || [ ! -f "${PROJECT_ROOT}/build/emuru-system.img" ]; then
    echo "Error: Emuru boot media is missing. Run ./x.sh build first."
    exit 1
fi

stop_vm() {
    if "${UTMCTL}" status "${VM_NAME}" 2>/dev/null | grep -qv stopped; then
        "${UTMCTL}" stop "${VM_NAME}" --kill >/dev/null 2>&1 || true
        sleep 2
    fi
}

launch_utm() {
    # Launch the bundle directly; this avoids stale LaunchServices name
    # resolution while retaining UTM's normal application lifecycle.
    "${UTM_APP}/Contents/MacOS/UTM" >/tmp/emuru-utm-app.log 2>&1 &
    sleep 2
}

clear_stale_serial_listener() {
    local listener_pid
    local listener_command
    listener_pid="$(lsof -nP -tiTCP:"${SERIAL_PORT}" -sTCP:LISTEN 2>/dev/null | head -1 || true)"
    if [ -z "${listener_pid}" ]; then
        return
    fi
    if ! [[ "${listener_pid}" =~ ^[0-9]+$ ]]; then
        echo "Error: invalid process on Emuru serial port ${SERIAL_PORT}." >&2
        exit 1
    fi
    listener_command="$(ps -p "${listener_pid}" -o command= 2>/dev/null || true)"
    case "${listener_command}" in
        *QEMULauncher*|*qemu-system*)
            kill "${listener_pid}"
            sleep 1
            ;;
        *)
            echo "Error: port ${SERIAL_PORT} is owned by an unrelated process: ${listener_command}" >&2
            exit 1
            ;;
    esac
}

capture_screen() {
    local destination="$1"
    local utm_capture="${VM_BUNDLE}/screenshot.png"
    local vm_status
    vm_status="$("${UTMCTL}" status "${VM_NAME}" 2>/dev/null || true)"
    if [ "${vm_status}" = "started" ]; then
        "${UTMCTL}" suspend "${VM_NAME}" >/dev/null
        sleep 1
        vm_status="paused"
    fi
    if [ "${vm_status}" = "paused" ]; then
        # Suspending asks UTM to refresh screenshot.png. Resume immediately
        # after copying it: the validation runner doubles as the interactive
        # launcher, so a successful run must leave the VM usable.
        if [ -s "${utm_capture}" ]; then
            cp "${utm_capture}" "${destination}"
            echo "Screenshot -> ${destination}"
        else
            echo "Warning: UTM did not produce a display screenshot." >&2
        fi
        "${UTMCTL}" start "${VM_NAME}" >/dev/null
        return
    else
        echo "Warning: VM stopped before a fresh display screenshot could be captured." >&2
    fi
    if [ -s "${utm_capture}" ]; then
        cp "${utm_capture}" "${destination}"
        echo "Screenshot -> ${destination}"
    else
        echo "Warning: UTM did not produce a display screenshot." >&2
    fi
}

stop_vm
clear_stale_serial_listener
launch_utm
osascript "${PROJECT_ROOT}/tools/create-emuru-utm.applescript" \
    "${PROJECT_ROOT}/build/emuru.iso" \
    "${PROJECT_ROOT}/build/emuru-system.img" >/dev/null
osascript -e 'tell application "UTM" to quit'
sleep 2

# UTM imports fixed disks but treats a removable CD as external media. Keep a
# private copy in the generated bundle so every build boots the exact ISO that
# was just produced.
mkdir -p "${VM_DATA}"
cp "${PROJECT_ROOT}/build/emuru.iso" "${VM_DATA}/emuru.iso"
if /usr/libexec/PlistBuddy -c 'Print :Drive:0:ImageName' "${VM_BUNDLE}/config.plist" >/dev/null 2>&1; then
    /usr/libexec/PlistBuddy -c 'Set :Drive:0:ImageName emuru.iso' "${VM_BUNDLE}/config.plist"
else
    /usr/libexec/PlistBuddy -c 'Add :Drive:0:ImageName string emuru.iso' "${VM_BUNDLE}/config.plist"
fi
/usr/libexec/PlistBuddy -c 'Set :QEMU:DebugLog true' "${VM_BUNDLE}/config.plist"
# Emuru currently consumes the legacy i8042/IRQ1 keyboard stream. UTM defaults
# this off for newly generated QEMU machines, leaving a rendered shell that can
# never receive a key. Keep it explicit until a virtio-input driver lands.
/usr/libexec/PlistBuddy -c 'Set :QEMU:PS2Controller true' "${VM_BUNDLE}/config.plist"
SYSTEM_IMAGE_NAME="$(/usr/libexec/PlistBuddy -c 'Print :Drive:1:ImageName' "${VM_BUNDLE}/config.plist")"
if [ ! -s "${VM_DATA}/${SYSTEM_IMAGE_NAME}" ] || [ "${EMURU_RESET_DISK:-0}" = "1" ]; then
    qemu-img convert -U -f raw -O qcow2 \
        "${PROJECT_ROOT}/build/emuru-system.img" \
        "${VM_DATA}/${SYSTEM_IMAGE_NAME}"
    echo "Initialized persistent ObjectFS disk -> ${VM_DATA}/${SYSTEM_IMAGE_NAME}"
fi
/usr/libexec/PlistBuddy -c 'Set :Serial:0:Mode TcpServer' "${VM_BUNDLE}/config.plist"
if /usr/libexec/PlistBuddy -c 'Print :Serial:0:TcpPort' "${VM_BUNDLE}/config.plist" >/dev/null 2>&1; then
    /usr/libexec/PlistBuddy -c "Set :Serial:0:TcpPort ${SERIAL_PORT}" "${VM_BUNDLE}/config.plist"
else
    /usr/libexec/PlistBuddy -c "Add :Serial:0:TcpPort integer ${SERIAL_PORT}" "${VM_BUNDLE}/config.plist"
fi
if /usr/libexec/PlistBuddy -c 'Print :Serial:0:WaitForConnection' "${VM_BUNDLE}/config.plist" >/dev/null 2>&1; then
    /usr/libexec/PlistBuddy -c 'Set :Serial:0:WaitForConnection true' "${VM_BUNDLE}/config.plist"
else
    /usr/libexec/PlistBuddy -c 'Add :Serial:0:WaitForConnection bool true' "${VM_BUNDLE}/config.plist"
fi
launch_utm
sleep 2

: >"${SERIAL_LOG}"
"${UTMCTL}" start "${VM_NAME}" >/dev/null &
START_PID=$!

serial_ready=false
for _ in $(seq 1 100); do
    nc -d 127.0.0.1 "${SERIAL_PORT}" >>"${SERIAL_LOG}" 2>&1 &
    SERIAL_PID=$!
    sleep 0.1
    if kill -0 "${SERIAL_PID}" 2>/dev/null; then
        serial_ready=true
        break
    fi
    wait "${SERIAL_PID}" 2>/dev/null || true
done
wait "${START_PID}" 2>/dev/null || true

elapsed=0

result="TIMEOUT"
while [ "${elapsed}" -lt "${TIMEOUT_SECONDS}" ]; do
    if grep -q 'EMURU PANIC' "${SERIAL_LOG}"; then
        result="PANIC"
        break
    fi
    if grep -q 'EMURU: TESTS_PASSED' "${SERIAL_LOG}"; then
        result="PASS"
        # Give the ring-3 shell enough time to submit its first complete frame.
        capture_delay="${EMURU_GPU_CAPTURE_DELAY:-8}"
        sleep "${capture_delay}"
        elapsed=$((elapsed + capture_delay))
        break
    fi
    if [ "$("${UTMCTL}" status "${VM_NAME}" 2>/dev/null || true)" = "stopped" ]; then
        result="STOPPED"
        break
    fi
    sleep 1
    elapsed=$((elapsed + 1))
done

capture_screen "${SCREENSHOT}"
if [ "${result}" != "PASS" ]; then
    stop_vm
fi
if [ "${serial_ready}" = true ]; then
    kill "${SERIAL_PID}" 2>/dev/null || true
    wait "${SERIAL_PID}" 2>/dev/null || true
fi

cat "${SERIAL_LOG}"
echo
echo "=== Emuru UTM GPU Run ==="
echo "RESULT: ${result} (${elapsed}s, limit ${TIMEOUT_SECONDS}s)"
echo "Serial log -> ${SERIAL_LOG}"
if [ -f "${SCREENSHOT}" ]; then
    echo "Final screen -> ${SCREENSHOT}"
fi

if [ "${result}" = "PANIC" ] || [ "${result}" = "STOPPED" ] || [ "${result}" = "TIMEOUT" ]; then
    exit 1
fi
