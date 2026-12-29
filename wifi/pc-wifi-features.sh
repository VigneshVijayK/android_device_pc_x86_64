#!/system/bin/sh
# The Wi-Fi features this PC's adapter can do, decided before the framework reads the feature list (pc-drivers.sh,
# post-fs). The image ships android.hardware.wifi.direct and android.hardware.wifi.passpoint for every PC; a feature
# no adapter here supports, or one that is not turned on, gets pc-no-wifi-<feature>.xml (unavailable-feature) laid
# over its file, as pc-drivers.sh does for Vulkan. iw lists what each radio (phy) offers:
#   Wi-Fi Direct  a P2P device among the interface modes. Android runs P2P on the supplicant's p2p-dev-wlan0
#                 (wifi.direct.interface), which only a driver with a P2P device can create: iwlwifi, ath9k/10k/11k/12k,
#                 mt76 (MT7921/MT7922/MT7925), brcmfmac. rtw88/rtw89, mwifiex and most USB dongles have none.
#                 Opt-in: /metadata/pc-wifi-direct or pc.wifi=direct on the kernel command line.
#   Passpoint     the "frame" command (action frames for GAS/ANQP). Only a vendor Wi-Fi HAL reports Passpoint to the
#                 framework, so the file is there only on images built with PC_WIFI_HAL=true (device.mk).
# The results go to vendor.pc.wifi.p2p and vendor.pc.wifi.passpoint. A USB adapter plugged in after boot counts from
# the next boot.
#   pc-wifi-features.sh [SYSFS] [PERMISSIONS]   (defaults /sys and /vendor/etc/permissions)

sysfs=${1:-/sys}
permissions=${2:-/vendor/etc/permissions}
log() { echo "pc-wifi-features: $*" > /dev/kmsg; }

# A PCI network controller (class 0x0280) gets up to 5 s for its driver to load its firmware and register the radio.
has_pci_wifi() {
    for class in "$sysfs"/bus/pci/devices/*/class; do
        case "$(cat "$class" 2>/dev/null)" in 0x0280*) return 0 ;; esac
    done
    return 1
}
has_phy() {
    for phy in "$sysfs"/class/ieee80211/*; do
        [ -e "$phy" ] && return 0
    done
    return 1
}
if has_pci_wifi; then
    tries=0
    while ! has_phy && [ $tries -lt 50 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
fi

# Lines "mode:<interface mode>" and "cmd:<command>" for one radio, from the "Supported interface modes" and
# "Supported commands" lists of iw (other lists, such as the frame types, name the same modes).
phy_caps() {
    /vendor/bin/iw_vendor phy "$1" info 2>/dev/null | awk '
        /^\tSupported interface modes:/ { m = 1; c = 0; next }
        /^\tSupported commands:/ { c = 1; m = 0; next }
        /^\t[^\t]/ { m = 0; c = 0 }
        /^\t\t \* / { sub(/^\t\t \* /, ""); if (m) print "mode:" $0; if (c) print "cmd:" $0 }'
}

p2p=false
passpoint=false
for phy in "$sysfs"/class/ieee80211/*; do
    [ -e "$phy" ] || continue
    caps=$(phy_caps "${phy##*/}")
    case "$caps" in *"mode:P2P-device"*) p2p=true ;; esac
    case "$caps" in *"cmd:frame"*) passpoint=true ;; esac
done

cmdline=" $(cat /proc/cmdline 2>/dev/null) "
direct_on=false
case "$cmdline" in *" pc.wifi=direct "*) direct_on=true ;; esac
[ -e /metadata/pc-wifi-direct ] && direct_on=true

# Lays pc-no-wifi-<name>.xml over the feature's file, unless the feature stays.
keep_or_hide() {
    file=$permissions/android.hardware.wifi.$1.xml
    [ -e "$file" ] || return 0
    [ "$2" = true ] && return 0
    mount -o bind,ro "/vendor/etc/pc-no-wifi-$1.xml" "$file"
}
keep_or_hide direct "$([ "$p2p" = true ] && [ "$direct_on" = true ] && echo true)"
keep_or_hide passpoint "$passpoint"

setprop vendor.pc.wifi.p2p "$p2p"
setprop vendor.pc.wifi.passpoint "$passpoint"
log "P2P device $p2p (turned on: $direct_on), action frames $passpoint"
