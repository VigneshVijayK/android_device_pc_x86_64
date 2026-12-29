// Which USB host controllers may wake the PC (#696). Only keyboards, the power button and the lid wake
// it: pc-wakeup.sh turns wakeup off on every other USB device, and the kernel leaves it off on mice and
// most devices anyway. The kernel still arms every USB host controller and its root hubs, and a port event
// on an armed controller aborts the sleep, whatever the device behind the port may do: hcd-pci.c's
// suspend_common returns -EBUSY when a root hub asked to resume. A USB mouse whose port changed as the bus
// suspended kept a Dell Latitude E6430 from ever sleeping (xhci_hcd 0000:00:14.0 "failed to suspend:
// error -16" on every try), so its fan never stopped. A controller is armed only while a device behind
// it may wake the PC: a USB keyboard plugged in arms it again.
#pragma once

namespace pc::power {

// Arms each USB host controller and its root hubs when a device behind it may wake the PC, and disarms
// the others. Runs again whenever devices change and when the screen turns off.
void updateUsbWakeup();

}  // namespace pc::power
