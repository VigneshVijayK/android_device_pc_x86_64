/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Generic USB HAL for PCs over the typec class (/sys/class/typec, Documentation/ABI/testing/sysfs-class-typec).
// A laptop's USB-C ports come from UCSI (ucsi_acpi): the firmware does the USB Power Delivery talk, Linux shows each
// port as portN with its roles, and portN-partner while something is plugged in. The framework gets the ports, their
// current roles and whether they can change, and changes a role when the person picks one in Settings > Connected
// devices > USB. A PC's controllers have no switch to cut USB data, limit charging or reset a port, so those calls
// answer "not supported". Thunderbolt and USB4 authorization is the framework's own (Usb4Manager).

#define LOG_TAG "android.hardware.usb-service.pc"

#include "Usb.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <thread>
#include <vector>

#include <aidl/android/hardware/usb/PortPartnerStatus.h>
#include <aidl/android/hardware/usb/PortStatus.h>
#include <aidl/android/hardware/usb/StaticPortInformation.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>
#include <cutils/uevent.h>

namespace aidl::android::hardware::usb {

namespace {

using ::android::base::ReadFileToString;
using ::android::base::Trim;
using ::android::base::WriteStringToFile;

constexpr char kTypecPath[] = "/sys/class/typec/";
constexpr int kUeventSocketBuffer = 64 * 1024;
constexpr size_t kUeventMessageSize = 2048;

std::string portNode(const std::string& port, const char* attribute) {
    return kTypecPath + port + "/" + attribute;
}

std::string partnerPath(const std::string& port) {
    return kTypecPath + port + "-partner";
}

std::string readNode(const std::string& path) {
    std::string value;
    if (!ReadFileToString(path, &value)) return "";
    return Trim(value);
}

// The selected choice of a role node: "[host] device" gives "host". A fixed role is shown without brackets.
std::string selected(const std::string& value) {
    size_t open = value.find('[');
    size_t close = value.find(']');
    if (open == std::string::npos || close == std::string::npos || close < open) return value;
    return value.substr(open + 1, close - open - 1);
}

bool offersBoth(const std::string& value, const char* first, const char* second) {
    return value.find(first) != std::string::npos && value.find(second) != std::string::npos;
}

bool exists(const std::string& path) {
    return access(path.c_str(), F_OK) == 0;
}

// portN entries; portN-partner, portN-cable and portN-plugM belong to a port.
std::vector<std::string> portNames() {
    std::vector<std::string> ports;
    DIR* dir = opendir(kTypecPath);
    if (dir == nullptr) return ports;
    while (dirent* entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name.rfind("port", 0) != 0 || name.find('-') != std::string::npos) continue;
        ports.push_back(name);
    }
    closedir(dir);
    std::sort(ports.begin(), ports.end());
    return ports;
}

bool isPort(const std::string& name) {
    std::vector<std::string> ports = portNames();
    return std::find(ports.begin(), ports.end(), name) != ports.end();
}

PortDataRole dataRoleOf(const std::string& role) {
    if (role == "host") return PortDataRole::HOST;
    if (role == "device") return PortDataRole::DEVICE;
    return PortDataRole::NONE;
}

PortPowerRole powerRoleOf(const std::string& role) {
    if (role == "source") return PortPowerRole::SOURCE;
    if (role == "sink") return PortPowerRole::SINK;
    return PortPowerRole::NONE;
}

PlugOrientation orientationOf(const std::string& port, bool connected) {
    if (!connected) return PlugOrientation::UNPLUGGED;
    std::string orientation = readNode(portNode(port, "orientation"));
    if (orientation == "normal") return PlugOrientation::PLUGGED_NORMAL;
    if (orientation == "reverse") return PlugOrientation::PLUGGED_FLIPPED;
    return PlugOrientation::PLUGGED_UNKNOWN;
}

// What the port is doing with its partner: an audio or debug accessory, or the side of the data link.
PortMode modeOf(const std::string& port, PortDataRole dataRole) {
    std::string accessory = readNode(partnerPath(port) + "/accessory_mode");
    if (accessory == "analog_audio") return PortMode::AUDIO_ACCESSORY;
    if (accessory == "debug") return PortMode::DEBUG_ACCESSORY;
    if (dataRole == PortDataRole::HOST) return PortMode::DFP;
    if (dataRole == PortDataRole::DEVICE) return PortMode::UFP;
    return PortMode::NONE;
}

// port_type exists only when the port can switch it, and shows "[dual] source sink" on a dual-role port.
std::vector<PortMode> supportedModesOf(const std::string& portType) {
    std::string type = selected(portType);
    if (portType.find('[') != std::string::npos || type == "dual") return {PortMode::DRP};
    if (type == "source") return {PortMode::DFP};
    if (type == "sink") return {PortMode::UFP};
    return {PortMode::DRP};
}

PortStatus readPort(const std::string& port) {
    PortStatus status;
    status.portName = port;
    bool connected = exists(partnerPath(port));
    std::string dataRole = readNode(portNode(port, "data_role"));
    std::string powerRole = readNode(portNode(port, "power_role"));
    std::string portType = readNode(portNode(port, "port_type"));

    if (connected) {
        status.currentDataRole = dataRoleOf(selected(dataRole));
        status.currentPowerRole = powerRoleOf(selected(powerRole));
        status.currentMode = modeOf(port, status.currentDataRole);
        status.partnerStatus = PortPartnerStatus();
    }
    // A role swap is a USB Power Delivery request: the partner has to speak PD.
    bool pd = connected && readNode(partnerPath(port) + "/supports_usb_power_delivery") == "yes";
    status.canChangeDataRole = pd && offersBoth(dataRole, "host", "device");
    status.canChangePowerRole = pd && offersBoth(powerRole, "source", "sink");
    status.canChangeMode = portType.find("[dual]") != std::string::npos;
    status.supportedModes = supportedModesOf(portType);
    status.supportedContaminantProtectionModes.push_back(ContaminantProtectionMode::NONE);
    status.contaminantProtectionStatus = ContaminantProtectionStatus::NONE;
    status.contaminantDetectionStatus = ContaminantDetectionStatus::NOT_SUPPORTED;
    status.supportsEnableContaminantPresenceDetection = false;
    status.supportsEnableContaminantPresenceProtection = false;
    status.usbDataStatus.push_back(UsbDataStatus::ENABLED);
    status.supportsComplianceWarnings = false;
    status.plugOrientation = orientationOf(port, connected);
    return status;
}

// The node and the value a role change writes; empty when the role is not one a port takes.
bool roleNode(const PortRole& role, const char** attribute, std::string* value) {
    switch (role.getTag()) {
        case PortRole::dataRole: {
            PortDataRole data = role.get<PortRole::dataRole>();
            if (data != PortDataRole::HOST && data != PortDataRole::DEVICE) return false;
            *attribute = "data_role";
            *value = data == PortDataRole::HOST ? "host" : "device";
            return true;
        }
        case PortRole::powerRole: {
            PortPowerRole power = role.get<PortRole::powerRole>();
            if (power != PortPowerRole::SOURCE && power != PortPowerRole::SINK) return false;
            *attribute = "power_role";
            *value = power == PortPowerRole::SOURCE ? "source" : "sink";
            return true;
        }
        case PortRole::mode: {
            PortMode mode = role.get<PortRole::mode>();
            *attribute = "port_type";
            if (mode == PortMode::DFP) {
                *value = "source";
            } else if (mode == PortMode::UFP) {
                *value = "sink";
            } else if (mode == PortMode::DRP) {
                *value = "dual";
            } else {
                return false;
            }
            return true;
        }
        default:
            return false;
    }
}

bool isTypecEvent(const char* message, size_t length) {
    const char* end = message + length;
    for (const char* line = message; line < end && *line != '\0'; line += strlen(line) + 1) {
        if (strcmp(line, "SUBSYSTEM=typec") == 0) return true;
    }
    return false;
}

}  // namespace

Usb::Usb() {
    std::thread([this] { watchUevents(); }).detach();
}

std::shared_ptr<IUsbCallback> Usb::callback() {
    std::lock_guard<std::mutex> guard(mLock);
    return mCallback;
}

void Usb::notifyPortStatus() {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb == nullptr) return;
    std::vector<PortStatus> ports;
    for (const auto& name : portNames()) ports.push_back(readPort(name));
    ndk::ScopedAStatus ret = cb->notifyPortStatusChange(ports, Status::SUCCESS);
    if (!ret.isOk()) LOG(ERROR) << "notifyPortStatusChange: " << ret.getDescription();
}

void Usb::watchUevents() {
    int fd = uevent_open_socket(kUeventSocketBuffer, true);
    if (fd < 0) {
        PLOG(ERROR) << "no uevent socket, port changes will not be reported";
        return;
    }
    std::vector<char> message(kUeventMessageSize + 2);
    while (true) {
        ssize_t n = uevent_kernel_multicast_recv(fd, message.data(), kUeventMessageSize);
        if (n < 0) {
            if (errno != EINTR) usleep(100 * 1000);
            continue;
        }
        if (n == 0 || static_cast<size_t>(n) >= kUeventMessageSize) continue;
        message[n] = '\0';
        message[n + 1] = '\0';
        if (isTypecEvent(message.data(), static_cast<size_t>(n))) notifyPortStatus();
    }
}

ndk::ScopedAStatus Usb::setCallback(const std::shared_ptr<IUsbCallback>& in_callback) {
    {
        std::lock_guard<std::mutex> guard(mLock);
        mCallback = in_callback;
    }
    notifyPortStatus();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::queryPortStatus(int64_t in_transactionId) {
    notifyPortStatus();
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret = cb->notifyQueryPortStatus("all", Status::SUCCESS, in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyQueryPortStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::switchRole(const std::string& in_portName, const PortRole& in_role,
                                   int64_t in_transactionId) {
    const char* attribute = nullptr;
    std::string value;
    bool done = false;
    {
        std::lock_guard<std::mutex> guard(mRoleLock);
        if (isPort(in_portName) && roleNode(in_role, &attribute, &value)) {
            std::string path = portNode(in_portName, attribute);
            // UCSI waits for the partner's answer before the write returns, so the node already shows the result.
            if (WriteStringToFile(value, path)) {
                done = selected(readNode(path)) == value;
            } else {
                PLOG(ERROR) << "cannot write " << value << " to " << path;
            }
        }
    }
    LOG(INFO) << in_portName << ": " << (attribute != nullptr ? attribute : "?") << " " << value
              << (done ? " done" : " failed");
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret = cb->notifyRoleSwitchStatus(in_portName, in_role,
                                                            done ? Status::SUCCESS : Status::ERROR,
                                                            in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyRoleSwitchStatus: " << ret.getDescription();
    }
    notifyPortStatus();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::queryStaticPortInformation(const std::string& in_portName,
                                                   int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb == nullptr) return ndk::ScopedAStatus::ok();
    StaticPortInformation info;
    info.portName = in_portName;
    info.sysfsPath = kTypecPath + in_portName;
    Status status = Status::INVALID_ARGUMENT;
    if (isPort(in_portName)) {
        info.connectorType = ConnectorType::C;
        info.capabilities = {Capability::HOST_MODE};
        std::string dataRole = readNode(portNode(in_portName, "data_role"));
        std::string powerRole = readNode(portNode(in_portName, "power_role"));
        info.dataRolesSupported.clear();
        info.powerRolesSupported.clear();
        if (dataRole.find("host") != std::string::npos) info.dataRolesSupported.push_back(PortDataRole::HOST);
        if (dataRole.find("device") != std::string::npos) {
            info.dataRolesSupported.push_back(PortDataRole::DEVICE);
        }
        if (powerRole.find("source") != std::string::npos) {
            info.powerRolesSupported.push_back(PortPowerRole::SOURCE);
        }
        if (powerRole.find("sink") != std::string::npos) info.powerRolesSupported.push_back(PortPowerRole::SINK);
        if (info.dataRolesSupported.empty()) info.dataRolesSupported.push_back(PortDataRole::NONE);
        if (info.powerRolesSupported.empty()) info.powerRolesSupported.push_back(PortPowerRole::NONE);
        status = Status::SUCCESS;
    }
    ndk::ScopedAStatus ret = cb->notifyQueryStaticPortInformation(in_portName, info, status, in_transactionId);
    if (!ret.isOk()) LOG(ERROR) << "notifyQueryStaticPortInformation: " << ret.getDescription();
    return ndk::ScopedAStatus::ok();
}

// No contaminant detection on a PC's ports.
ndk::ScopedAStatus Usb::enableContaminantPresenceDetection(const std::string& in_portName, bool in_enable,
                                                           int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret = cb->notifyContaminantEnabledStatus(in_portName, in_enable, Status::NOT_SUPPORTED,
                                                                    in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyContaminantEnabledStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

// USB data cannot be cut on a PC's controllers: data stays on, which is what "enable" asks for.
ndk::ScopedAStatus Usb::enableUsbData(const std::string& in_portName, bool in_enable, int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret = cb->notifyEnableUsbDataStatus(
                in_portName, in_enable, in_enable ? Status::SUCCESS : Status::NOT_SUPPORTED, in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyEnableUsbDataStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::enableUsbDataWhileDocked(const std::string& in_portName, int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret =
                cb->notifyEnableUsbDataWhileDockedStatus(in_portName, Status::NOT_SUPPORTED, in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyEnableUsbDataWhileDockedStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::limitPowerTransfer(const std::string& in_portName, bool in_limit,
                                           int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr && in_transactionId >= 0) {
        ndk::ScopedAStatus ret = cb->notifyLimitPowerTransferStatus(in_portName, in_limit, Status::NOT_SUPPORTED,
                                                                    in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyLimitPowerTransferStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::resetUsbPort(const std::string& in_portName, int64_t in_transactionId) {
    std::shared_ptr<IUsbCallback> cb = callback();
    if (cb != nullptr) {
        ndk::ScopedAStatus ret = cb->notifyResetUsbPortStatus(in_portName, Status::NOT_SUPPORTED, in_transactionId);
        if (!ret.isOk()) LOG(ERROR) << "notifyResetUsbPortStatus: " << ret.getDescription();
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::usb
