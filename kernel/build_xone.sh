#!/bin/bash
# Build xone, the driver of the Xbox Wireless Adapters for Windows (USB 045e:02e6 and 045e:02fe, and the built-in
# 045e:02f9 and 045e:091e) and of the Xbox One and Series controllers paired with them, against the PC kernel and install
# it with the in-tree modules (#704).
#   device/pc/pc_x86_64/kernel/build_xone.sh   (run from the top of the Lineage tree, after build_kernel.sh built the
#                                              kernel: it needs $KERNEL_OUT's .config and Module.symvers)
# The driver is dlundqvist/xone (GPL-2.0, Daniel Lundqvist, Gabriel Aguiar, Tomasz Pakula and contributors), the maintained
# fork of medusalix/xone (Severin von Wnuck-Lipinski), cloned from our fork mateusseiboth/xone at the commit pinned below
# (branch lineage-pc); changes of ours go in that fork, with credit to upstream. It builds unchanged against 7.2 (upstream
# builds it against 6.12, 7.3 and 7.5).
# Only the dongle side is built (XONE_WIRED=0): controllers on a cable stay with the built-in xpad, as before. The modules
# go to extra/: xone_gip (the GIP bus), xone_dongle and the GIP device drivers (gamepad, headset, chatpad, guitars,
# drums), which ueventd loads from their USB and "gip:" aliases. mt76x2u no longer claims the adapters
# (kernel/patches/0122). The adapter asks for xone_dongle_<product id>.bin, Microsoft's firmware, which is not ours to
# ship: rootdir/pc-xone-firmware.sh takes it from Windows Update on the PC the adapter is plugged into.
# Output: $KERNEL_OUT/modules-install/lib/modules/<release>/extra/xone_*.ko, signed like the other modules.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SRC=${KERNEL_SRC:-$TOP/kernel/pc}
OUT=${KERNEL_OUT:-$TOP/out/kernel-pc}
CLANG=${KERNEL_CLANG:-$TOP/prebuilts/clang/host/linux-x86/clang-r596125/bin}
JOBS=${KERNEL_JOBS:-$(nproc)}
URL=${XONE_URL:-https://github.com/mateusseiboth/xone.git}
# lineage-pc of 2026-12-29: dlundqvist's master 071ad3e (merge of PR 303) without its GitHub workflows.
COMMIT=9c745dee0ff535539fe2f31c0c6f49e65656e136
# As in build_kernel.sh: an unset LOCALVERSION makes the release end in "-dirty".
export LOCALVERSION=
WORK=$OUT/xone
INSTALL=${XONE_INSTALL_ROOT:-$OUT/modules-install}
MAKE=(make -C "$SRC" O="$OUT" LLVM=1 PATH="$CLANG:$PATH")

fail() { echo "build_xone: $*" >&2; exit 1; }

fetchSource() {
    mkdir -p "$WORK"
    [[ -d $WORK/git ]] || git clone -q --no-checkout "$URL" "$WORK/git"
    git -C "$WORK/git" cat-file -e "$COMMIT^{commit}" 2>/dev/null || git -C "$WORK/git" fetch -q origin
    git -C "$WORK/git" cat-file -e "$COMMIT^{commit}" 2>/dev/null || fail "$COMMIT is not in $URL"
}

# The sources at the pinned commit. MODULE_VERSION is "#VERSION#" upstream (its install.sh fills it in): it becomes the
# commit, so modinfo tells which xone a build carries.
extractSource() {
    rm -rf "$WORK/src"
    mkdir -p "$WORK/src"
    git -C "$WORK/git" archive "$COMMIT" | tar x -C "$WORK/src"
    find "$WORK/src" -name '*.c' -exec sed -i "s/#VERSION#/lineage-pc-${COMMIT:0:12}/" {} +
}

[[ -f $OUT/Module.symvers ]] || fail "no kernel build in $OUT: run build_kernel.sh first"
fetchSource
extractSource
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$WORK/src" XONE_WIRED=0 -j"$JOBS" modules
# modules_install strips and signs (CONFIG_MODULE_SIG_ALL) and runs depmod: the USB and gip: aliases join modules.alias.
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$WORK/src" XONE_WIRED=0 INSTALL_MOD_PATH="$INSTALL" INSTALL_MOD_STRIP=1 \
    INSTALL_MOD_DIR=extra modules_install >/dev/null
RELEASE=$("${MAKE[@]}" -s kernelrelease)
[[ -f $INSTALL/lib/modules/$RELEASE/extra/xone_dongle.ko ]] || fail "xone_dongle.ko was not installed"
echo "xone: $INSTALL/lib/modules/$RELEASE/extra/xone_*.ko"
