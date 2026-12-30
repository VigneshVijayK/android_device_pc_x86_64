# Hyper-V's synthetic mouse (hid-hyperv, "Microsoft Vmbus HID-compliant Mouse", #594) is an
# absolute pointing device: it reports where the host's pointer is over the VM window, with mouse
# buttons but no touch events and no relative axes, so Android's InputReader dropped it. Unlike
# QEMU's tablets it cannot be a touch screen: hyperv_drm hides the host's own pointer over the VM
# window (hyperv_hide_hw_ptr) and Android draws no pointer for a touch screen, so the mouse worked
# with no pointer on the screen. touch.absoluteMouse (our frameworks/native) makes it a mouse that
# is always in range: it hovers with its buttons up, its buttons are mouse buttons (right click,
# middle click), its wheel scrolls, and Android draws the mouse pointer where the host's pointer is.
# touch.deviceType = pointer selects the touch mapper's pointer mode (mouse source), and with
# touch.absoluteMouse each axis spans the whole display, like the VM window.
touch.deviceType = pointer
touch.absoluteMouse = 1
# The coordinates are fixed to the VM's display: rotate them with the screen.
touch.orientationAware = 1
# The mouse is part of the VM, not a peripheral.
device.internal = 1
