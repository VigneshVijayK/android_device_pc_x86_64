// pc-usb-modeswitch: takes a USB Wi-Fi dongle out of its "driver CD" mode (#418).
// These dongles first show up as a USB mass-storage disk and need one SCSI eject to turn into the Wi-Fi
// adapter. The kernel ignores the disk on purpose (drivers/usb/storage/unusual_devs.h, US_FL_IGNORE_DEVICE)
// so that the eject is sent from user space, which is what usb_modeswitch does on other systems. This is
// the same eject (usb_modeswitch's StandardEject) and nothing else.
// It also tells init when an Xbox Wireless Adapter is plugged in (#704): xone needs Microsoft's firmware for it,
// which rootdir/pc-xone-firmware.sh downloads once (init.pc.rc starts it on vendor.pc.xone.plugged=1).
//   pc-usb-modeswitch            daemon: handles the devices already plugged in, then every one plugged later
//   pc-usb-modeswitch DEVNODE    ejects one device (DEVNODE is /dev/bus/usb/BBB/DDD)

#define LOG_TAG "pc-usb-modeswitch"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/usbdevice_fs.h>
#include <log/log.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <unistd.h>

struct UsbId {
    uint16_t vendor;
    uint16_t product;
};

// The one place that says which devices are switched: vendor and product in disk mode. Add a line for
// another dongle whose usb-modeswitch-data rule is StandardEject.
static const struct UsbId kDiskModeIds[] = {
        {0x0bda, 0x1a2b},  // Realtek RTL8811CU/8821CU and others (usb-modeswitch-data: StandardEject)
        {0x0bda, 0xa192},  // Realtek RTL8852BU/CU (the kernel ignores it for the same reason)
};

// The Xbox Wireless Adapters xone drives (kernel/build_xone.sh), the ids of rootdir/pc-xone-firmware.sh's table.
static const struct UsbId kXoneIds[] = {
        {0x045e, 0x02e6},  // Xbox Wireless Adapter for Windows, first model
        {0x045e, 0x02fe},  // Xbox Wireless Adapter for Windows, second model
        {0x045e, 0x02f9},  // built-in adapter of ASUS and Lenovo PCs
        {0x045e, 0x091e},  // built-in adapter of the Surface Book 2
};

enum { kTimeoutMs = 3000, kNodeTries = 20, kDescriptorsMax = 4096 };

static int isListed(const struct UsbId* ids, size_t count, unsigned vendor, unsigned product) {
    for (size_t i = 0; i < count; i++) {
        if (ids[i].vendor == vendor && ids[i].product == product) return 1;
    }
    return 0;
}

static int isDiskMode(unsigned vendor, unsigned product) {
    return isListed(kDiskModeIds, sizeof(kDiskModeIds) / sizeof(kDiskModeIds[0]), vendor, product);
}

static int isXoneAdapter(unsigned vendor, unsigned product) {
    return isListed(kXoneIds, sizeof(kXoneIds) / sizeof(kXoneIds[0]), vendor, product);
}

// init starts pc-xone-firmware on this change; the script sets it back to 0, so the next plug starts it again.
static void announceXoneAdapter(unsigned vendor, unsigned product) {
    if (__system_property_set("vendor.pc.xone.plugged", "1") == 0) {
        ALOGI("Xbox Wireless Adapter %04x:%04x plugged in", vendor, product);
    } else {
        ALOGW("could not set vendor.pc.xone.plugged for %04x:%04x", vendor, product);
    }
}

struct Storage {
    int interface;
    int out;
    int in;
};

// Walks the descriptors usbfs returns (device, then the active configuration) for the Bulk-Only
// mass-storage interface (class 8, subclass 6, protocol 0x50) and its bulk endpoints.
static int findStorage(const uint8_t* d, size_t length, struct Storage* storage) {
    int inStorage = 0;
    storage->interface = storage->out = storage->in = -1;
    for (size_t at = 0; at + 2 <= length && d[at] >= 2 && at + d[at] <= length; at += d[at]) {
        if (d[at + 1] == 4 && d[at] >= 9) {
            inStorage = d[at + 5] == 8 && d[at + 6] == 6 && d[at + 7] == 0x50;
            if (inStorage) storage->interface = d[at + 2];
        } else if (d[at + 1] == 5 && d[at] >= 7 && inStorage && (d[at + 3] & 3) == 2) {
            if (d[at + 2] & 0x80) storage->in = d[at + 2];
            else storage->out = d[at + 2];
        }
    }
    return storage->interface >= 0 && storage->out >= 0 && storage->in >= 0;
}

static int bulk(int fd, int endpoint, void* data, unsigned length) {
    struct usbdevfs_bulktransfer transfer = {
            .ep = endpoint, .len = length, .timeout = kTimeoutMs, .data = data};
    return ioctl(fd, USBDEVFS_BULK, &transfer);
}

static int claim(int fd, unsigned interface) {
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &interface) == 0) return 0;
    if (errno != EBUSY) return -1;
    struct usbdevfs_ioctl detach = {.ifno = (int)interface, .ioctl_code = USBDEVFS_DISCONNECT};
    ioctl(fd, USBDEVFS_IOCTL, &detach);
    return ioctl(fd, USBDEVFS_CLAIMINTERFACE, &interface);
}

// START STOP UNIT with LoEj=1 (eject), wrapped in a Bulk-Only Transport command block.
static void buildEject(uint8_t cbw[31]) {
    static const uint8_t kEject[31] = {'U', 'S', 'B', 'C', 0x78, 0x56, 0x34, 0x12, 0, 0, 0, 0, 0,
                                       0,   6,   0x1b, 0,    0,    0,    2,    0};
    memcpy(cbw, kEject, sizeof(kEject));
}

static int ejectNode(const char* node) {
    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    uint8_t descriptors[kDescriptorsMax];
    ssize_t length = read(fd, descriptors, sizeof(descriptors));
    struct Storage storage;
    int result = -1;
    if (length > 0 && findStorage(descriptors, (size_t)length, &storage) &&
        claim(fd, (unsigned)storage.interface) == 0) {
        uint8_t cbw[31];
        uint8_t csw[13];
        buildEject(cbw);
        result = bulk(fd, storage.out, cbw, sizeof(cbw));
        // The status is read like usb_modeswitch does: a dongle that is already switching never answers.
        if (result >= 0) bulk(fd, storage.in, csw, sizeof(csw));
    }
    close(fd);
    return result >= 0 ? 0 : -1;
}

static void eject(const char* node) {
    // The kernel's event comes before ueventd has made the node.
    for (int i = 0; i < kNodeTries && access(node, F_OK) != 0; i++) usleep(100 * 1000);
    if (ejectNode(node) == 0) ALOGI("%s: switched out of disk mode", node);
    else ALOGW("%s: could not switch (%s)", node, strerror(errno));
}

static int readHex(const char* path, unsigned* value) {
    FILE* file = fopen(path, "re");
    if (!file) return 0;
    int ok = fscanf(file, "%x", value) == 1;
    fclose(file);
    return ok;
}

static int readDecimal(const char* path, unsigned* value) {
    FILE* file = fopen(path, "re");
    if (!file) return 0;
    int ok = fscanf(file, "%u", value) == 1;
    fclose(file);
    return ok;
}

// Devices plugged in before the daemon started (and again after missed uevents).
static void handlePlugged(void) {
    DIR* dir = opendir("/sys/bus/usb/devices");
    if (!dir) return;
    for (struct dirent* entry; (entry = readdir(dir));) {
        char path[320];
        unsigned vendor, product, bus, number;
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", entry->d_name);
        if (!readHex(path, &vendor)) continue;
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", entry->d_name);
        if (!readHex(path, &product)) continue;
        if (isXoneAdapter(vendor, product)) announceXoneAdapter(vendor, product);
        if (!isDiskMode(vendor, product)) continue;
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/busnum", entry->d_name);
        if (!readDecimal(path, &bus)) continue;
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/devnum", entry->d_name);
        if (!readDecimal(path, &number)) continue;
        snprintf(path, sizeof(path), "/dev/bus/usb/%03u/%03u", bus, number);
        eject(path);
    }
    closedir(dir);
}

// One uevent: "add@path\0KEY=value\0...". Ejects the device when it is a USB device added in disk mode, and
// tells init about an Xbox Wireless Adapter.
static void handleUevent(const char* message, size_t length) {
    int added = 0, device = 0;
    unsigned vendor = 0, product = 0, bus = 0, number = 0;
    for (size_t at = strnlen(message, length) + 1; at < length; at += strlen(message + at) + 1) {
        const char* field = message + at;
        if (strcmp(field, "ACTION=add") == 0) added = 1;
        if (strcmp(field, "DEVTYPE=usb_device") == 0) device = 1;
        sscanf(field, "PRODUCT=%x/%x/", &vendor, &product);
        sscanf(field, "BUSNUM=%u", &bus);
        sscanf(field, "DEVNUM=%u", &number);
    }
    if (!added || !device) return;
    if (isXoneAdapter(vendor, product)) announceXoneAdapter(vendor, product);
    if (!isDiskMode(vendor, product)) return;
    char node[64];
    snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", bus, number);
    eject(node);
}

static int openUeventSocket(void) {
    int fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (bind(fd, (struct sockaddr*)&address, sizeof(address)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int runDaemon(void) {
    // Listening first, scanning second: a dongle plugged in between the two is seen by both, and a second
    // eject of a device that is gone only fails.
    int fd = openUeventSocket();
    if (fd < 0) {
        ALOGE("uevent socket: %s", strerror(errno));
        return 1;
    }
    handlePlugged();
    char message[8192];
    for (;;) {
        struct sockaddr_nl sender = {0};
        socklen_t senderLength = sizeof(sender);
        ssize_t length = recvfrom(fd, message, sizeof(message) - 1, 0, (struct sockaddr*)&sender, &senderLength);
        if (length < 0 && errno == ENOBUFS) {
            handlePlugged();
            continue;
        }
        if (length < 0 && errno != EINTR) return 1;
        if (length > 0) message[length] = '\0';
        // Only the kernel's own messages (port 0).
        if (length > 0 && sender.nl_pid == 0) handleUevent(message, (size_t)length);
    }
}

int main(int argc, char** argv) {
    if (argc == 2) return ejectNode(argv[1]) == 0 ? 0 : 1;
    return runDaemon();
}
