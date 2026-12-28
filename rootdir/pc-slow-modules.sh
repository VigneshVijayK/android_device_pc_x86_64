#!/system/bin/sh
# Drivers that take seconds to probe, loaded here (init.pc.rc, post-fs, in the background) and not by
# ueventd (kernel/modules.blocklist). ueventd loads one module at a time and makes no device node
# meanwhile: HP's WMI driver took 2 s on an HP Pavilion x360, apexd gave up waiting for the dm-verity
# devices of its APEXes, the network one stayed out and init rebooted (reboot,netbpfload-missing), boot
# after boot (#80). Loaded by its own process, it holds nobody up.
# Also a second try, after the coldboot, for the modules that match this PC by its DMI strings (below).

modules=/vendor/lib/modules

# hp-wmi: HP's event and BIOS WMI interfaces (its MODULE_ALIAS lines).
for guid in 95F24279-4D7B-4334-9387-ACCDC67EF61C 5FB7F034-2C63-45E9-BE91-3D44E2C707E4; do
    ls -d /sys/bus/wmi/devices/$guid* >/dev/null 2>&1 || continue
    /system/bin/modprobe -d $modules hp_wmi
    break
done

# Modules that match this PC by its DMI strings (their MODULE_DEVICE_TABLE(dmi)) and probe from their module_init, which
# cannot wait for a missing part (-EPROBE_DEFER) and fails the load instead. ueventd loads them in the coldboot, at the
# same time as the drivers of the parts they use, and one that comes too early is gone for the whole boot: on the Xiaomi
# Mi Pad 2, x86-android-tablets asks for the LPSS PWM before pwm-lpss-platform has bound it ("x86_android_tablets: probe
# deferral not supported", ueventd: "Failed to insmod ... No such device"), and the BQ27520 fuel gauge it makes never
# comes: no battery level (#579). By now the coldboot has loaded every device's driver, so the PC's DMI alias goes to
# modprobe again, as ueventd had it, blocklist included: each module still decides by its own table, and the ones already
# loaded only answer that they are.
dmi=$(cat /sys/class/dmi/id/modalias 2>/dev/null)
[ -n "$dmi" ] && /system/bin/modprobe -b -q -d $modules "$dmi"
