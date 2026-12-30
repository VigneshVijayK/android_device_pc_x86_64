#!/bin/bash
# Runs inside the Fedora build container (build_fwupd.sh): fwupd at /src and fwupd-efi at /efi-src (both read-only),
# this folder at /firmware, downloads kept in /cache. Writes what runs on the device to /out/vendor (the paths it
# takes under /vendor) and the build logs to /out/logs (<tree>/out/pc-fwupd.tmp/logs on the host when it fails).
set -Eeuo pipefail
# No step may end the build without saying which one: the failed command and its line go to stderr.
trap 'rc=$?; echo "build_in_container.sh: line $LINENO failed (exit $rc): $BASH_COMMAND" >&2' ERR
NDK_VERSION=r27d
NDK=/opt/android/android-ndk-$NDK_VERSION
# The SDK's command line tools fwupd's CI uses (contrib/ci/android.py); sdkmanager fetches aidl with build-tools.
# The host tools are what fwupd's own Android CI installs (contrib/ci/dependencies.xml, only-if android): a cross
# build runs glib-compile-resources and friends from the build machine, so glib2-devel is needed beside the target glib.
# sdkmanager looks for java with which(1), which the Fedora image does not have: the which package is installed below.
CMDLINE_TOOLS=commandlinetools-linux-11076708_latest.zip
BUILD_TOOLS=35.0.0
CACHE=/cache
SDK=$CACHE/sdk
PREFIX=/vendor
OUT=/out
LOGS=$OUT/logs

mkdir -p "$LOGS"
dnf -y -q install git meson ninja-build gcc python3 python3-jinja2 python3-pefile unzip curl file binutils \
	which diffutils gzip xz tar findutils hwdata \
	glib2-devel gettext gnutls-utils pkgconf-pkg-config java-21-openjdk-headless gnu-efi-devel >/dev/null

# A download kept in the cache: fetched once, reused by the next builds.
fetch() {
	local url=$1 name=$2
	[[ -s $CACHE/$name ]] && return 0
	curl -fsSL -o "$CACHE/$name.part" "$url"
	mv "$CACHE/$name.part" "$CACHE/$name"
}

install_ndk() {
	fetch "https://dl.google.com/android/repository/android-ndk-$NDK_VERSION-linux.zip" "android-ndk-$NDK_VERSION-linux.zip"
	mkdir -p /opt/android
	unzip -q "$CACHE/android-ndk-$NDK_VERSION-linux.zip" -d /opt/android
}

# fwupd's meson runs the SDK's aidl to make the binder stubs (src/meson.build, find_program('aidl')).
install_aidl() {
	[[ -x $SDK/build-tools/$BUILD_TOOLS/aidl ]] && return 0
	fetch "https://dl.google.com/android/repository/$CMDLINE_TOOLS" "$CMDLINE_TOOLS"
	rm -rf /opt/cmdline-tools
	unzip -q "$CACHE/$CMDLINE_TOOLS" -d /opt
	mkdir -p "$SDK"
	# The licenses are accepted from yes(1) through a process substitution: in a pipe, yes dies of SIGPIPE when
	# sdkmanager is done and pipefail would fail the step.
	run_logged sdkmanager.log /opt/cmdline-tools/bin/sdkmanager --sdk_root="$SDK" "build-tools;$BUILD_TOOLS" < <(yes)
	[[ -x $SDK/build-tools/$BUILD_TOOLS/aidl ]] || { echo "build_fwupd: no aidl in $SDK/build-tools/$BUILD_TOOLS" >&2; return 1; }
}

# fwupd has Rust parts (rust/, generated parsers): rustup with the Android target, kept in the cache.
install_rust() {
	export RUSTUP_HOME=$CACHE/rustup CARGO_HOME=$CACHE/cargo
	[[ -x $CARGO_HOME/bin/rustup ]] ||
		curl -fsSL https://sh.rustup.rs | sh -s -- -y -q --profile minimal --no-modify-path
	"$CARGO_HOME/bin/rustup" target add x86_64-linux-android >"$LOGS/rustup.log" 2>&1
	export PATH=$CARGO_HOME/bin:$PATH
}

# A failed step shows the end of its log.
run_logged() {
	local log=$1
	shift
	"$@" >"$LOGS/$log" 2>&1 || { tail -80 "$LOGS/$log" >&2; echo "build_fwupd: $1 failed, log: $LOGS/$log" >&2; return 1; }
}

# /src is read-only and meson writes the wraps' sources into subprojects/: built from a copy. The wraps' tarballs
# are kept in the cache.
build_fwupd() {
	cp -a /src /build-src
	mkdir -p "$CACHE/packagecache"
	rm -rf /build-src/subprojects/packagecache
	ln -s "$CACHE/packagecache" /build-src/subprojects/packagecache
	run_logged fwupd-setup.log meson setup /build /build-src --cross-file /firmware/android_x86_64-pc.ini \
		--prefix="$PREFIX" --buildtype=release -Dman=false -Dbash_completion=false -Dfish_completion=false \
		-Dfirmware-packager=false -Dmetainfo=false -Dplugin_uefi_capsule_splash=false -Defi_os_dir=LineageOS \
		-Dvendor_ids_dir="$PREFIX/etc/hwdata" -Defi_app_location="$PREFIX/etc/fwupd/efi" -Dtests=false -Ddocs=disabled -Dintrospection=disabled
	run_logged fwupd-build.log ninja -C /build
	DESTDIR=/stage meson install -C /build --no-rebuild >"$LOGS/fwupd-install.log"
}

# fwupdx64.efi: a UEFI program, built for the PC itself with the host's compiler and gnu-efi. SBAT names this build.
build_efi() {
	local version
	version=$(sed -n "s/^ *version *: *'\([0-9.]*\)'.*/\1/p" /efi-src/meson.build | head -1)
	cp -a /efi-src /efi-build-src
	run_logged efi-setup.log meson setup /efi-build /efi-build-src --prefix="$PREFIX" --buildtype=release \
		-Defi_sbat_distro_id=lineageos-pc -Defi_sbat_distro_summary="LineageOS for PCs" \
		-Defi_sbat_distro_pkgname=fwupd-efi -Defi_sbat_distro_version="$version" \
		-Defi_sbat_distro_url=https://github.com/mateusseiboth/fwupd-efi
	run_logged efi-build.log ninja -C /efi-build
	DESTDIR=/stage meson install -C /efi-build --no-rebuild >"$LOGS/efi-install.log"
}

# Only what runs on the device. The daemon (libexec/fwupd/fwupd upstream) goes to bin/ as fwupd-binder, the name the
# Googlebook uses; fwupdtool and fwupdmgr stay for diagnostics over adb.
copy_tree() {
	local from=$1 to=$2
	[[ -e $from ]] || return 0
	mkdir -p "$(dirname "$to")"
	cp -a "$from" "$to"
}

install_tree() {
	local s=/stage$PREFIX v=$OUT/vendor
	install -D -m 755 "$s/libexec/fwupd/fwupd" "$v/bin/fwupd-binder"
	install -D -m 755 "$s/bin/fwupdtool" "$v/bin/fwupdtool"
	[[ -f $s/bin/fwupdmgr ]] && install -D -m 755 "$s/bin/fwupdmgr" "$v/bin/fwupdmgr"
	copy_tree "$s/etc/fwupd" "$v/etc/fwupd"
	copy_tree "$s/etc/pki" "$v/etc/pki"
	copy_tree "$s/usr/share/fwupd" "$v/usr/share/fwupd"
	# Soong's filesystem creator only places PRODUCT_COPY_FILES in the partition's known dirs, and libexec is not one, so
	# the EFI program goes to etc/fwupd/efi, where -Defi_app_location points the daemon.
	copy_tree "$s/libexec/fwupd/efi" "$v/etc/fwupd/efi"
	install -D -m 644 /firmware/fwupd.conf "$v/etc/fwupd/fwupd.conf"
	# The USB and PCI vendor names fwupd shows (-Dvendor_ids_dir), from the build image's hwdata.
	install -D -m 644 /usr/share/hwdata/usb.ids "$v/etc/hwdata/usb.ids"
	install -D -m 644 /usr/share/hwdata/pci.ids "$v/etc/hwdata/pci.ids"
	"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$v"/bin/*
	(cd "$v" && find . -type f -printf '%P\n' | sort) >"$OUT/FILES"
}

install_ndk
install_aidl
install_rust
export PATH="$SDK/build-tools/$BUILD_TOOLS:$PATH"
build_fwupd
build_efi
install_tree
