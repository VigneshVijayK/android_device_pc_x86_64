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

#pragma once

#include <aidl/android/hardware/usb/BnUsb.h>
#include <aidl/android/hardware/usb/IUsbCallback.h>
#include <aidl/android/hardware/usb/PortRole.h>

#include <memory>
#include <mutex>
#include <string>

namespace aidl::android::hardware::usb {

// USB HAL for PCs: the USB-C ports Linux lists in /sys/class/typec (UCSI on most laptops), their roles and partners.
class Usb : public BnUsb {
  public:
    Usb();

    ndk::ScopedAStatus enableContaminantPresenceDetection(const std::string& in_portName, bool in_enable,
                                                          int64_t in_transactionId) override;
    ndk::ScopedAStatus enableUsbData(const std::string& in_portName, bool in_enable,
                                     int64_t in_transactionId) override;
    ndk::ScopedAStatus enableUsbDataWhileDocked(const std::string& in_portName,
                                                int64_t in_transactionId) override;
    ndk::ScopedAStatus queryPortStatus(int64_t in_transactionId) override;
    ndk::ScopedAStatus setCallback(const std::shared_ptr<IUsbCallback>& in_callback) override;
    ndk::ScopedAStatus switchRole(const std::string& in_portName, const PortRole& in_role,
                                  int64_t in_transactionId) override;
    ndk::ScopedAStatus limitPowerTransfer(const std::string& in_portName, bool in_limit,
                                          int64_t in_transactionId) override;
    ndk::ScopedAStatus resetUsbPort(const std::string& in_portName, int64_t in_transactionId) override;
    ndk::ScopedAStatus queryStaticPortInformation(const std::string& in_portName,
                                                  int64_t in_transactionId) override;

  private:
    std::shared_ptr<IUsbCallback> callback();
    // Sends the state of every port to the framework.
    void notifyPortStatus();
    // Follows the kernel's typec events (a partner plugged or unplugged, a role changed).
    void watchUevents();

    std::mutex mLock;
    std::shared_ptr<IUsbCallback> mCallback;
    // One role change at a time.
    std::mutex mRoleLock;
};

}  // namespace aidl::android::hardware::usb
