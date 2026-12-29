#!/bin/bash
# Builds firmware updates (fwupd) for the image: upstream fwupd's binder build (-Dbuild=binder) from external/fwupd
# (our fork of github.com/fwupd/fwupd, LGPL-2.1-or-later) with the NDK, and fwupdx64.efi (the UEFI capsule loader)
# from external/fwupd-efi (our fork of github.com/fwupd/fwupd-efi, LGPL-2.1-or-later), in a Fedora container (podman)
# as the X11 bundle is built: nothing is installed on the host. device.mk copies OUT/vendor into vendor.
#   firmware/build_fwupd.sh [OUT]      default OUT: <tree>/out/pc-fwupd
# Needs network: the NDK, the SDK's aidl, rustup and fwupd's meson wraps (glib, curl, openssl, libusb, sqlite,
# libxmlb, liblzma, frameworks/native's binder headers). Downloads are kept in PC_FWUPD_CACHE between builds.
# fwupdx64.efi is signed on the host with the builder's Secure Boot key (PC_SECUREBOOT_KEYS, the key GRUB and the kernel
# are signed with) as fwupdx64.efi.signed, which shim starts with Secure Boot on (README, "Firmware updates").
set -Eeuo pipefail
trap 'rc=$?; echo "build_fwupd.sh: line $LINENO failed (exit $rc): $BASH_COMMAND" >&2' ERR
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SRC=${PC_FWUPD_SRC:-$TOP/external/fwupd}
EFI_SRC=${PC_FWUPD_EFI_SRC:-$TOP/external/fwupd-efi}
OUT=${1:-$TOP/out/pc-fwupd}
CACHE=${PC_FWUPD_CACHE:-$TOP/out/pc-fwupd-cache}
IMAGE=registry.fedoraproject.org/fedora:43
# Pinned like the X11 bundle's image: the buildkit's pins/pins.toml [fwupd] digest; with no pin the moving tag above
# is used. PC_FWUPD_IMAGE overrides both.
PINS=${PC_PINS:-$HOME/android/buildkit/pins/pins.toml}
PINNED=$(sed -n '/^\[fwupd\]/,/^\[/s/^digest *= *"\(sha256:[0-9a-f]\{64\}\)".*/\1/p' "$PINS" 2>/dev/null | head -1)
RUN_IMAGE=${PC_FWUPD_IMAGE:-${PINNED:+${IMAGE%:*}@$PINNED}}
RUN_IMAGE=${RUN_IMAGE:-$IMAGE}
KEYS=${PC_SECUREBOOT_KEYS:-$(dirname "$TOP")/keys}

# Without the key or sbsign the UEFI capsule updates still work with Secure Boot off.
sign_efi() {
	local efi=$OUT.tmp/vendor/libexec/fwupd/efi/fwupdx64.efi
	[[ -f $efi ]] || return 0
	if [[ ! -f $KEYS/pc-secureboot.key ]] || ! command -v sbsign >/dev/null; then
		echo "build_fwupd: fwupdx64.efi left unsigned (no $KEYS/pc-secureboot.key or no sbsign)" >&2
		return 0
	fi
	sbsign --key "$KEYS/pc-secureboot.key" --cert "$KEYS/pc-secureboot.crt" --output "$efi.signed" "$efi"
}

for dir in "$SRC" "$EFI_SRC"; do
	[[ -f $dir/meson.build ]] || { echo "build_fwupd: no source at $dir (local_manifest.xml)" >&2; exit 1; }
done
rm -rf "$OUT.tmp"
mkdir -p "$OUT.tmp" "$CACHE"
podman run --rm --network=host -v "$SRC:/src:ro,Z" -v "$EFI_SRC:/efi-src:ro,Z" -v "$HERE:/firmware:ro,Z" \
	-v "$CACHE:/cache:Z" -v "$OUT.tmp:/out:Z" "$RUN_IMAGE" bash /firmware/build_in_container.sh
[[ -x $OUT.tmp/vendor/bin/fwupd-binder ]] || { echo "build_fwupd: no daemon in $OUT.tmp" >&2; exit 1; }
sign_efi
(cd "$OUT.tmp/vendor" && find . -type f -printf '%P\n' | sort) >"$OUT.tmp/FILES"
rm -rf "$OUT"
mv "$OUT.tmp" "$OUT"
echo "fwupd: $OUT ($(du -sh "$OUT" | cut -f1))"
