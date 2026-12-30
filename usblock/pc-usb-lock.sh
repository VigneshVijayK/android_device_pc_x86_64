#!/system/bin/sh
# USB protection while the screen is locked (Settings > Security, persist.sys.pc.usb_lock.enabled, off by default).
# pc-usb-lock.rc runs it:
#   lock    while the screen is locked: USB devices plugged in now are not authorized (the kernel enumerates them but
#           binds no driver), except the ones needed to unlock: HID boot keyboards and mice, Bluetooth adapters (for a
#           Bluetooth keyboard) and hubs (a keyboard behind a new hub). Devices on the PC's internal ports
#           (connect_type hardwired in ACPI: the built-in camera, fingerprint reader, Bluetooth) keep working. Runs
#           until pc-usb-lock.rc stops it.
#   unlock  the screen was unlocked or the protection turned off: every root hub gets its earlier policy back and the
#           devices plugged in while locked are authorized, so they start working.
# Devices that were already there when the screen locked are never touched.
# The kernel's switches: authorized_default on each root hub (0 none, 1 all, 2 internal ports only) and authorized on
# each device (Documentation/usb/authorization.rst). The configuration descriptors of a device that is not authorized
# are still read at enumeration, so its interfaces can be checked before it is let in.
STATE=/dev/pc-usb-lock
DEVICES=/sys/bus/usb/devices
# authorized_default: only devices on internal ports.
INTERNAL_ONLY=2
POLL_SECONDS=1

log() { echo "pc-usb-lock: $*" > /dev/kmsg; }

# Every root hub (usbN) gets "internal ports only", its earlier value kept once in $STATE. Called on each poll: a
# controller that appears while locked (a dock's) is guarded too.
guard_root_hubs() {
    for hub in "$DEVICES"/usb*; do
        [ -f "$hub/authorized_default" ] || continue
        name=${hub##*/}
        [ -f "$STATE/$name" ] && continue
        cat "$hub/authorized_default" > "$STATE/$name"
        echo "$INTERNAL_ONLY" > "$hub/authorized_default"
    done
}

# True when the device's descriptors have an interface needed to unlock: HID boot keyboard (3/1/1) or mouse (3/1/2),
# or a Bluetooth adapter (224/1/1). Each descriptor starts with its length and type; an interface descriptor (type 4)
# has the class, subclass and protocol at bytes 5, 6 and 7.
has_unlock_interface() {
    od -An -v -tu1 "$1/descriptors" 2>/dev/null | awk '
        { for (f = 1; f <= NF; f++) b[n++] = $f }
        END {
            i = 0
            while (i + 1 < n) {
                len = b[i]; type = b[i + 1]
                if (len < 2) break
                if (type == 4 && len >= 9 && i + 7 < n) {
                    c = b[i + 5]; s = b[i + 6]; p = b[i + 7]
                    if (c == 3 && s == 1 && (p == 1 || p == 2)) exit 0
                    if (c == 224 && s == 1 && p == 1) exit 0
                }
                i += len
            }
            exit 1
        }'
}

is_hub() { [ "$(cat "$1/bDeviceClass" 2>/dev/null)" = "09" ]; }

is_allowed_while_locked() { is_hub "$1" || has_unlock_interface "$1"; }

lock() {
    mkdir -p "$STATE"
    log "screen locked: new USB devices wait for the unlock"
    checked=" "
    while :; do
        guard_root_hubs
        for dev in "$DEVICES"/*; do
            name=${dev##*/}
            # Interfaces (1-2:1.0) have an authorized file too; only devices are checked.
            case "$name" in *:*|usb*) continue ;; esac
            [ "$(cat "$dev/authorized" 2>/dev/null)" = "0" ] || continue
            # A device is looked at once per plug (its devnum changes when it is plugged in again).
            key="$name@$(cat "$dev/devnum" 2>/dev/null)"
            case "$checked" in *" $key "*) continue ;; esac
            checked="$checked$key "
            is_allowed_while_locked "$dev" || { log "kept off until unlock: $name $(cat "$dev/idVendor" "$dev/idProduct" 2>/dev/null | tr '\n' ' ')"; continue; }
            echo 1 > "$dev/authorized" && log "allowed while locked (keyboard, mouse, Bluetooth or hub): $name"
        done
        sleep "$POLL_SECONDS"
    done
}

unlock() {
    # Nothing was locked (the protection is off, or this is the first unlock after it was turned off).
    [ -d "$STATE" ] || return 0
    for saved in "$STATE"/usb*; do
        [ -f "$saved" ] || continue
        hub="$DEVICES/${saved##*/}"
        [ -f "$hub/authorized_default" ] && cat "$saved" > "$hub/authorized_default"
    done
    for dev in "$DEVICES"/*; do
        name=${dev##*/}
        case "$name" in *:*|usb*) continue ;; esac
        [ "$(cat "$dev/authorized" 2>/dev/null)" = "0" ] || continue
        echo 1 > "$dev/authorized" && log "unlocked: $name authorized"
    done
    rm -rf "$STATE"
    log "screen unlocked: USB devices work again"
}

case "$1" in
    lock) lock ;;
    unlock) unlock ;;
    *) echo "usage: pc-usb-lock.sh lock|unlock" >&2; exit 2 ;;
esac
