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

// Generic legacy Wi-Fi HAL for PCs: any nl80211 driver, no vendor commands.
//
// AOSP's android.hardware.wifi-service loads it through /vendor/etc/wifi/vendor_hals/pc.xml (libwifi-hal links the
// fallback table, whose init returns NOT_SUPPORTED, so WifiLegacyHalFactory dlopens the library that file names).
// What it gives the framework, all read from the radio behind wlan0 (NL80211_CMD_GET_WIPHY):
//   - the feature set: infrastructure, 5 GHz, Passpoint (action frames for GAS/ANQP), Wi-Fi Direct, hotspot,
//     NAN, TDLS, scan MAC randomization, hotspot with Wi-Fi on;
//   - the interface concurrency matrix from the driver's interface combinations, with P2P only on a radio that has a
//     P2P device (Android runs P2P on the supplicant's p2p-dev-wlan0), so HalDeviceManager never asks a driver for
//     something it cannot do;
//   - extra interfaces (a hotspot on wlan1 while wlan0 stays connected), the regulatory domain, and the driver and
//     firmware versions.
// Everything else stays on the stubs WifiLegacyHalFactory fills in (WIFI_ERROR_NOT_SUPPORTED).

#define LOG_TAG "wifi-hal-pc"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/nl80211.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <hardware_legacy/wifi_hal.h>
#include <log/log.h>
#include <netlink/attr.h>
#include <netlink/genl/ctrl.h>
#include <netlink/genl/genl.h>
#include <netlink/msg.h>
#include <netlink/netlink.h>

namespace {

constexpr char kPrimaryIface[] = "wlan0";
constexpr char kNetClass[] = "/sys/class/net/";
// wifi_wait_for_driver_ready: the driver may still be loading its firmware when Wi-Fi is turned on at boot.
constexpr int kDriverReadyTries = 100;
constexpr useconds_t kDriverReadyStepUs = 100 * 1000;

constexpr uint32_t bit(uint32_t n) {
    return 1u << n;
}

struct IfaceLimit {
    uint32_t max = 0;
    uint32_t types = 0;  // bit per NL80211_IFTYPE_*
};

struct IfaceCombination {
    uint32_t max_total = 0;
    std::vector<IfaceLimit> limits;
};

// What one radio (wiphy) offers, gathered over the messages of a split NL80211_CMD_GET_WIPHY dump.
struct PhyCaps {
    uint32_t iftypes = 0;  // bit per NL80211_IFTYPE_*
    bool band_5ghz = false;
    bool frame_cmd = false;
    bool tdls = false;
    bool scan_random_mac = false;
    std::vector<IfaceCombination> combinations;

    bool has(uint32_t iftype) const { return (iftypes & bit(iftype)) != 0; }
    bool p2p() const {
        return has(NL80211_IFTYPE_P2P_DEVICE) && has(NL80211_IFTYPE_P2P_GO) &&
               has(NL80211_IFTYPE_P2P_CLIENT);
    }
};

}  // namespace

struct wifi_interface_info {
    std::string name;
};

struct wifi_info {
    std::mutex lock;
    nl_sock* sock = nullptr;
    int family = -1;
    uint32_t wiphy = 0;
    PhyCaps caps;
    int stop_fd = -1;
    wifi_cleaned_up_handler cleaned_up = nullptr;
    // Interfaces are never freed while the HAL runs: the framework keeps their handles between two listings.
    std::map<std::string, std::unique_ptr<wifi_interface_info>> known;
    std::vector<wifi_interface_handle> present;
    // Interfaces this HAL added (wifi_virtual_interface_create); only these are ever deleted.
    std::vector<std::string> created;
};

namespace {

bool readFile(const std::string& path, std::string* out) {
    FILE* f = fopen(path.c_str(), "re");
    if (f == nullptr) return false;
    char buf[64] = {};
    bool ok = fgets(buf, sizeof(buf), f) != nullptr;
    fclose(f);
    if (!ok) return false;
    *out = buf;
    while (!out->empty() && (out->back() == '\n' || out->back() == ' ')) out->pop_back();
    return true;
}

// The wiphy index of a net device's radio, or -1 when it is not a Wi-Fi interface.
int wiphyOf(const std::string& ifname) {
    std::string index;
    if (!readFile(kNetClass + ifname + "/phy80211/index", &index)) return -1;
    return atoi(index.c_str());
}

// netlink plumbing: one request, its answers until the kernel's ack, error or end of dump.
int onError(sockaddr_nl*, nlmsgerr* err, void* arg) {
    *static_cast<int*>(arg) = err->error;
    return NL_STOP;
}

int onFinish(nl_msg*, void* arg) {
    *static_cast<int*>(arg) = 0;
    return NL_SKIP;
}

int onAck(nl_msg*, void* arg) {
    *static_cast<int*>(arg) = 0;
    return NL_STOP;
}

nl_msg* newMessage(wifi_info* hal, uint8_t cmd, int flags) {
    nl_msg* msg = nlmsg_alloc();
    if (msg == nullptr) return nullptr;
    if (genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, hal->family, 0, flags, cmd, 0) == nullptr) {
        nlmsg_free(msg);
        return nullptr;
    }
    return msg;
}

// Sends |msg| (always freed) and reads the answers; |valid| gets each data message. 0 or a negative errno.
int transact(wifi_info* hal, nl_msg* msg, nl_recvmsg_msg_cb_t valid, void* arg) {
    int status = nl_send_auto(hal->sock, msg);
    nlmsg_free(msg);
    if (status < 0) return status;
    nl_cb* cb = nl_cb_alloc(NL_CB_DEFAULT);
    if (cb == nullptr) return -ENOMEM;
    status = 1;
    nl_cb_err(cb, NL_CB_CUSTOM, onError, &status);
    nl_cb_set(cb, NL_CB_FINISH, NL_CB_CUSTOM, onFinish, &status);
    nl_cb_set(cb, NL_CB_ACK, NL_CB_CUSTOM, onAck, &status);
    if (valid != nullptr) nl_cb_set(cb, NL_CB_VALID, NL_CB_CUSTOM, valid, arg);
    while (status > 0) {
        int received = nl_recvmsgs(hal->sock, cb);
        if (received < 0) status = received;
    }
    nl_cb_put(cb);
    return status;
}

uint32_t parseIftypes(nlattr* attr) {
    uint32_t types = 0;
    nlattr* it;
    int rem;
    nla_for_each_nested(it, attr, rem) {
        int type = nla_type(it);
        if (type >= 0 && type < 32) types |= bit(type);
    }
    return types;
}

void parseCombinations(nlattr* attr, PhyCaps* caps) {
    nlattr* comb;
    int rem;
    nla_for_each_nested(comb, attr, rem) {
        nlattr* tb[MAX_NL80211_IFACE_COMB + 1] = {};
        if (nla_parse_nested(tb, MAX_NL80211_IFACE_COMB, comb, nullptr) != 0) continue;
        if (tb[NL80211_IFACE_COMB_LIMITS] == nullptr) continue;
        IfaceCombination combination;
        if (tb[NL80211_IFACE_COMB_MAXNUM] != nullptr) {
            combination.max_total = nla_get_u32(tb[NL80211_IFACE_COMB_MAXNUM]);
        }
        nlattr* limit;
        int limit_rem;
        nla_for_each_nested(limit, tb[NL80211_IFACE_COMB_LIMITS], limit_rem) {
            nlattr* tl[MAX_NL80211_IFACE_LIMIT + 1] = {};
            if (nla_parse_nested(tl, MAX_NL80211_IFACE_LIMIT, limit, nullptr) != 0) continue;
            if (tl[NL80211_IFACE_LIMIT_MAX] == nullptr || tl[NL80211_IFACE_LIMIT_TYPES] == nullptr) {
                continue;
            }
            IfaceLimit entry;
            entry.max = nla_get_u32(tl[NL80211_IFACE_LIMIT_MAX]);
            entry.types = parseIftypes(tl[NL80211_IFACE_LIMIT_TYPES]);
            combination.limits.push_back(entry);
        }
        caps->combinations.push_back(combination);
    }
}

int onWiphy(nl_msg* msg, void* arg) {
    PhyCaps* caps = static_cast<PhyCaps*>(arg);
    genlmsghdr* gnlh = static_cast<genlmsghdr*>(nlmsg_data(nlmsg_hdr(msg)));
    nlattr* tb[NL80211_ATTR_MAX + 1] = {};
    nla_parse(tb, NL80211_ATTR_MAX, genlmsg_attrdata(gnlh, 0), genlmsg_attrlen(gnlh, 0), nullptr);

    if (tb[NL80211_ATTR_SUPPORTED_IFTYPES] != nullptr) {
        caps->iftypes |= parseIftypes(tb[NL80211_ATTR_SUPPORTED_IFTYPES]);
    }
    if (tb[NL80211_ATTR_WIPHY_BANDS] != nullptr) {
        nlattr* band;
        int rem;
        nla_for_each_nested(band, tb[NL80211_ATTR_WIPHY_BANDS], rem) {
            if (nla_type(band) == NL80211_BAND_5GHZ) caps->band_5ghz = true;
        }
    }
    if (tb[NL80211_ATTR_SUPPORTED_COMMANDS] != nullptr) {
        nlattr* cmd;
        int rem;
        nla_for_each_nested(cmd, tb[NL80211_ATTR_SUPPORTED_COMMANDS], rem) {
            if (nla_get_u32(cmd) == NL80211_CMD_FRAME) caps->frame_cmd = true;
        }
    }
    if (tb[NL80211_ATTR_TDLS_SUPPORT] != nullptr) caps->tdls = true;
    if (tb[NL80211_ATTR_FEATURE_FLAGS] != nullptr &&
        (nla_get_u32(tb[NL80211_ATTR_FEATURE_FLAGS]) & NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR)) {
        caps->scan_random_mac = true;
    }
    if (tb[NL80211_ATTR_INTERFACE_COMBINATIONS] != nullptr) {
        parseCombinations(tb[NL80211_ATTR_INTERFACE_COMBINATIONS], caps);
    }
    return NL_SKIP;
}

int queryPhy(wifi_info* hal) {
    nl_msg* msg = newMessage(hal, NL80211_CMD_GET_WIPHY, NLM_F_DUMP);
    if (msg == nullptr) return -ENOMEM;
    nla_put_u32(msg, NL80211_ATTR_WIPHY, hal->wiphy);
    nla_put_flag(msg, NL80211_ATTR_SPLIT_WIPHY_DUMP);
    hal->caps = PhyCaps();
    return transact(hal, msg, onWiphy, &hal->caps);
}

// The net devices on the primary radio, wlan0 first. The list is rebuilt on each call; handles stay valid.
void refreshInterfaces(wifi_info* hal) {
    std::vector<std::string> names;
    DIR* dir = opendir(kNetClass);
    if (dir != nullptr) {
        while (dirent* entry = readdir(dir)) {
            std::string name = entry->d_name;
            if (name[0] == '.') continue;
            if (wiphyOf(name) != static_cast<int>(hal->wiphy)) continue;
            if (name == kPrimaryIface) {
                names.insert(names.begin(), name);
            } else {
                names.push_back(name);
            }
        }
        closedir(dir);
    }
    hal->present.clear();
    for (const auto& name : names) {
        auto& slot = hal->known[name];
        if (!slot) {
            slot = std::make_unique<wifi_interface_info>();
            slot->name = name;
        }
        hal->present.push_back(slot.get());
    }
}

// Android's interface types for one nl80211 limit. P2P needs the radio's P2P device: the supplicant runs Wi-Fi Direct
// on p2p-dev-wlan0 and puts each group on a P2P_GO or P2P_CLIENT interface.
uint32_t androidTypes(const PhyCaps& caps, uint32_t nl_types) {
    uint32_t mask = 0;
    if (nl_types & bit(NL80211_IFTYPE_STATION)) mask |= bit(WIFI_INTERFACE_TYPE_STA);
    if (nl_types & bit(NL80211_IFTYPE_AP)) mask |= bit(WIFI_INTERFACE_TYPE_AP);
    if (caps.p2p() && (nl_types & (bit(NL80211_IFTYPE_P2P_GO) | bit(NL80211_IFTYPE_P2P_CLIENT)))) {
        mask |= bit(WIFI_INTERFACE_TYPE_P2P);
    }
    if (nl_types & bit(NL80211_IFTYPE_NAN)) mask |= bit(WIFI_INTERFACE_TYPE_NAN);
    return mask;
}

void addCombination(wifi_iface_concurrency_matrix* matrix, const wifi_iface_combination& combination) {
    if (combination.num_iface_limits == 0) return;
    if (matrix->num_iface_combinations >= MAX_IFACE_COMBINATIONS) return;
    matrix->iface_combinations[matrix->num_iface_combinations++] = combination;
}

// A driver without interface combinations runs one interface at a time.
void addSingleInterfaceModes(const PhyCaps& caps, wifi_iface_concurrency_matrix* matrix) {
    static const struct {
        uint32_t nl_type;
        wifi_interface_type type;
    } kModes[] = {
            {NL80211_IFTYPE_STATION, WIFI_INTERFACE_TYPE_STA},
            {NL80211_IFTYPE_AP, WIFI_INTERFACE_TYPE_AP},
    };
    for (const auto& mode : kModes) {
        if (!caps.has(mode.nl_type)) continue;
        wifi_iface_combination combination = {};
        combination.max_ifaces = 1;
        combination.num_iface_limits = 1;
        combination.iface_limits[0].max_limit = 1;
        combination.iface_limits[0].iface_mask = bit(mode.type);
        addCombination(matrix, combination);
    }
}

bool allowsStaWithAp(const PhyCaps& caps) {
    for (const auto& combination : caps.combinations) {
        uint32_t seen = 0;
        uint32_t count = 0;
        for (const auto& limit : combination.limits) {
            if (limit.types & bit(NL80211_IFTYPE_STATION)) seen |= 1;
            if (limit.types & bit(NL80211_IFTYPE_AP)) seen |= 2;
            count += limit.max;
        }
        // One limit may offer both types, and then it holds only |max| of them.
        if (seen == 3 && combination.max_total >= 2 && count >= 2) return true;
    }
    return false;
}

feature_set featuresOf(const PhyCaps& caps) {
    feature_set set = 0;
    if (caps.has(NL80211_IFTYPE_STATION)) set |= WIFI_FEATURE_INFRA;
    if (caps.band_5ghz) set |= WIFI_FEATURE_INFRA_5G;
    if (caps.frame_cmd && caps.has(NL80211_IFTYPE_STATION)) set |= WIFI_FEATURE_HOTSPOT;
    if (caps.p2p()) set |= WIFI_FEATURE_P2P;
    if (caps.has(NL80211_IFTYPE_AP)) set |= WIFI_FEATURE_SOFT_AP;
    if (caps.has(NL80211_IFTYPE_NAN)) set |= WIFI_FEATURE_NAN;
    if (caps.tdls) set |= WIFI_FEATURE_TDLS;
    if (caps.scan_random_mac) set |= WIFI_FEATURE_SCAN_RAND;
    if (allowsStaWithAp(caps)) set |= WIFI_FEATURE_AP_STA;
    return set;
}

void freeHal(wifi_info* hal) {
    if (hal->sock != nullptr) nl_socket_free(hal->sock);
    if (hal->stop_fd >= 0) close(hal->stop_fd);
    delete hal;
}

// --- the function table ---

wifi_error pcWaitForDriverReady() {
    for (int i = 0; i < kDriverReadyTries; i++) {
        if (wiphyOf(kPrimaryIface) >= 0) return WIFI_SUCCESS;
        usleep(kDriverReadyStepUs);
    }
    ALOGE("%s never appeared", kPrimaryIface);
    return WIFI_ERROR_TIMED_OUT;
}

wifi_error pcInitialize(wifi_handle* handle) {
    if (handle == nullptr) return WIFI_ERROR_INVALID_ARGS;
    int wiphy = wiphyOf(kPrimaryIface);
    if (wiphy < 0) {
        ALOGE("%s has no radio", kPrimaryIface);
        return WIFI_ERROR_NOT_AVAILABLE;
    }
    wifi_info* hal = new wifi_info();
    hal->wiphy = static_cast<uint32_t>(wiphy);
    hal->stop_fd = eventfd(0, EFD_CLOEXEC);
    hal->sock = nl_socket_alloc();
    if (hal->stop_fd < 0 || hal->sock == nullptr || genl_connect(hal->sock) != 0) {
        ALOGE("no generic netlink socket");
        freeHal(hal);
        return WIFI_ERROR_UNKNOWN;
    }
    hal->family = genl_ctrl_resolve(hal->sock, "nl80211");
    if (hal->family < 0) {
        ALOGE("no nl80211 family");
        freeHal(hal);
        return WIFI_ERROR_NOT_AVAILABLE;
    }
    int status = queryPhy(hal);
    if (status != 0) {
        ALOGE("phy%d: GET_WIPHY failed: %s", wiphy, strerror(-status));
        freeHal(hal);
        return WIFI_ERROR_UNKNOWN;
    }
    refreshInterfaces(hal);
    ALOGI("phy%d: interface modes 0x%x, %zu combinations, features 0x%llx", wiphy, hal->caps.iftypes,
          hal->caps.combinations.size(), static_cast<unsigned long long>(featuresOf(hal->caps)));
    *handle = hal;
    return WIFI_SUCCESS;
}

// Nothing arrives from the driver that this HAL acts on; the loop only waits for wifi_cleanup.
void pcEventLoop(wifi_handle hal) {
    pollfd pfd = {};
    pfd.fd = hal->stop_fd;
    pfd.events = POLLIN;
    while (poll(&pfd, 1, -1) < 0 && errno == EINTR) {
    }
    wifi_cleaned_up_handler handler;
    {
        std::lock_guard<std::mutex> guard(hal->lock);
        handler = hal->cleaned_up;
    }
    if (handler != nullptr) handler(hal);
    freeHal(hal);
}

void pcCleanup(wifi_handle hal, wifi_cleaned_up_handler handler) {
    {
        std::lock_guard<std::mutex> guard(hal->lock);
        hal->cleaned_up = handler;
        // Interfaces this HAL added go with it, as the driver's own wlan0 stays.
        for (const auto& name : hal->created) {
            nl_msg* msg = newMessage(hal, NL80211_CMD_DEL_INTERFACE, 0);
            unsigned int index = if_nametoindex(name.c_str());
            if (msg == nullptr || index == 0) {
                if (msg != nullptr) nlmsg_free(msg);
                continue;
            }
            nla_put_u32(msg, NL80211_ATTR_IFINDEX, index);
            transact(hal, msg, nullptr, nullptr);
        }
        hal->created.clear();
    }
    uint64_t one = 1;
    if (write(hal->stop_fd, &one, sizeof(one)) != sizeof(one)) ALOGE("cannot stop the event loop");
}

wifi_error pcGetIfaces(wifi_handle hal, int* num, wifi_interface_handle** handles) {
    if (num == nullptr || handles == nullptr) return WIFI_ERROR_INVALID_ARGS;
    std::lock_guard<std::mutex> guard(hal->lock);
    refreshInterfaces(hal);
    *num = static_cast<int>(hal->present.size());
    *handles = hal->present.data();
    return WIFI_SUCCESS;
}

wifi_error pcGetIfaceName(wifi_interface_handle iface, char* name, size_t size) {
    if (iface == nullptr || name == nullptr || size == 0) return WIFI_ERROR_INVALID_ARGS;
    snprintf(name, size, "%s", iface->name.c_str());
    return WIFI_SUCCESS;
}

// The HAL has one radio, so the interface features and the chip features are the same.
wifi_handle gHal = nullptr;

wifi_error pcGetSupportedFeatureSet(wifi_interface_handle iface, feature_set* set) {
    if (iface == nullptr || set == nullptr || gHal == nullptr) return WIFI_ERROR_INVALID_ARGS;
    *set = featuresOf(gHal->caps);
    return WIFI_SUCCESS;
}

wifi_error pcGetChipFeatureSet(wifi_handle hal, feature_set* set) {
    if (set == nullptr) return WIFI_ERROR_INVALID_ARGS;
    *set = featuresOf(hal->caps);
    return WIFI_SUCCESS;
}

wifi_error pcGetConcurrencyMatrix(wifi_handle hal, wifi_iface_concurrency_matrix* matrix) {
    if (matrix == nullptr) return WIFI_ERROR_INVALID_ARGS;
    *matrix = {};
    const PhyCaps& caps = hal->caps;
    for (const auto& combination : caps.combinations) {
        wifi_iface_combination out = {};
        out.max_ifaces = combination.max_total;
        for (const auto& limit : combination.limits) {
            uint32_t mask = androidTypes(caps, limit.types);
            if (mask == 0 || out.num_iface_limits >= MAX_IFACE_LIMITS) continue;
            out.iface_limits[out.num_iface_limits].max_limit = limit.max;
            out.iface_limits[out.num_iface_limits].iface_mask = mask;
            out.num_iface_limits++;
        }
        addCombination(matrix, out);
    }
    if (matrix->num_iface_combinations == 0) addSingleInterfaceModes(caps, matrix);
    return matrix->num_iface_combinations > 0 ? WIFI_SUCCESS : WIFI_ERROR_NOT_SUPPORTED;
}

wifi_error pcVirtualInterfaceCreate(wifi_handle hal, const char* ifname, wifi_interface_type type) {
    if (ifname == nullptr) return WIFI_ERROR_INVALID_ARGS;
    if (if_nametoindex(ifname) != 0) return WIFI_SUCCESS;
    uint32_t nl_type;
    switch (type) {
        case WIFI_INTERFACE_TYPE_STA:
            nl_type = NL80211_IFTYPE_STATION;
            break;
        case WIFI_INTERFACE_TYPE_AP:
            nl_type = NL80211_IFTYPE_AP;
            break;
        default:
            // P2P interfaces are the supplicant's, NAN's too (the mainline supplicant makes aware0).
            return WIFI_ERROR_NOT_SUPPORTED;
    }
    std::lock_guard<std::mutex> guard(hal->lock);
    nl_msg* msg = newMessage(hal, NL80211_CMD_NEW_INTERFACE, 0);
    if (msg == nullptr) return WIFI_ERROR_OUT_OF_MEMORY;
    nla_put_u32(msg, NL80211_ATTR_WIPHY, hal->wiphy);
    nla_put_string(msg, NL80211_ATTR_IFNAME, ifname);
    nla_put_u32(msg, NL80211_ATTR_IFTYPE, nl_type);
    int status = transact(hal, msg, nullptr, nullptr);
    if (status != 0) {
        ALOGE("cannot add %s (type %d): %s", ifname, type, strerror(-status));
        return WIFI_ERROR_UNKNOWN;
    }
    hal->created.push_back(ifname);
    ALOGI("added %s (type %d)", ifname, type);
    return WIFI_SUCCESS;
}

wifi_error pcVirtualInterfaceDelete(wifi_handle hal, const char* ifname) {
    if (ifname == nullptr) return WIFI_ERROR_INVALID_ARGS;
    std::lock_guard<std::mutex> guard(hal->lock);
    auto it = hal->created.begin();
    while (it != hal->created.end() && *it != ifname) ++it;
    // The driver's own interfaces (wlan0) are never deleted.
    if (it == hal->created.end()) return WIFI_SUCCESS;
    hal->created.erase(it);
    unsigned int index = if_nametoindex(ifname);
    if (index == 0) return WIFI_SUCCESS;
    nl_msg* msg = newMessage(hal, NL80211_CMD_DEL_INTERFACE, 0);
    if (msg == nullptr) return WIFI_ERROR_OUT_OF_MEMORY;
    nla_put_u32(msg, NL80211_ATTR_IFINDEX, index);
    int status = transact(hal, msg, nullptr, nullptr);
    if (status != 0) {
        ALOGE("cannot delete %s: %s", ifname, strerror(-status));
        return WIFI_ERROR_UNKNOWN;
    }
    return WIFI_SUCCESS;
}

wifi_error pcSetCountryCode(wifi_interface_handle iface, const char* code) {
    if (iface == nullptr || code == nullptr || gHal == nullptr || strlen(code) != 2) {
        return WIFI_ERROR_INVALID_ARGS;
    }
    std::lock_guard<std::mutex> guard(gHal->lock);
    nl_msg* msg = newMessage(gHal, NL80211_CMD_REQ_SET_REG, 0);
    if (msg == nullptr) return WIFI_ERROR_OUT_OF_MEMORY;
    nla_put_string(msg, NL80211_ATTR_REG_ALPHA2, code);
    int status = transact(gHal, msg, nullptr, nullptr);
    if (status != 0) {
        ALOGE("cannot set the country to %s: %s", code, strerror(-status));
        return WIFI_ERROR_UNKNOWN;
    }
    return WIFI_SUCCESS;
}

bool driverInfo(const std::string& ifname, ethtool_drvinfo* info) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    ifreq ifr = {};
    *info = {};
    info->cmd = ETHTOOL_GDRVINFO;
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname.c_str());
    ifr.ifr_data = info;
    bool ok = ioctl(fd, SIOCETHTOOL, &ifr) == 0;
    close(fd);
    return ok;
}

wifi_error pcGetDriverVersion(wifi_interface_handle iface, char* buffer, int size) {
    if (iface == nullptr || buffer == nullptr || size <= 0) return WIFI_ERROR_INVALID_ARGS;
    ethtool_drvinfo info;
    if (!driverInfo(iface->name, &info)) return WIFI_ERROR_NOT_AVAILABLE;
    snprintf(buffer, size, "%s %s", info.driver, info.version);
    return WIFI_SUCCESS;
}

wifi_error pcGetFirmwareVersion(wifi_interface_handle iface, char* buffer, int size) {
    if (iface == nullptr || buffer == nullptr || size <= 0) return WIFI_ERROR_INVALID_ARGS;
    ethtool_drvinfo info;
    if (!driverInfo(iface->name, &info)) return WIFI_ERROR_NOT_AVAILABLE;
    snprintf(buffer, size, "%s", info.fw_version);
    return WIFI_SUCCESS;
}

wifi_error pcInitializeTracked(wifi_handle* handle) {
    wifi_error status = pcInitialize(handle);
    if (status == WIFI_SUCCESS) gHal = *handle;
    return status;
}

void pcCleanupTracked(wifi_handle hal, wifi_cleaned_up_handler handler) {
    if (gHal == hal) gHal = nullptr;
    pcCleanup(hal, handler);
}

}  // namespace

wifi_error init_wifi_vendor_hal_func_table(wifi_hal_fn* fn) {
    if (fn == nullptr) return WIFI_ERROR_INVALID_ARGS;
    fn->wifi_initialize = pcInitializeTracked;
    fn->wifi_wait_for_driver_ready = pcWaitForDriverReady;
    fn->wifi_cleanup = pcCleanupTracked;
    fn->wifi_event_loop = pcEventLoop;
    fn->wifi_get_ifaces = pcGetIfaces;
    fn->wifi_get_iface_name = pcGetIfaceName;
    fn->wifi_get_supported_feature_set = pcGetSupportedFeatureSet;
    fn->wifi_get_chip_feature_set = pcGetChipFeatureSet;
    fn->wifi_get_supported_iface_concurrency_matrix = pcGetConcurrencyMatrix;
    fn->wifi_virtual_interface_create = pcVirtualInterfaceCreate;
    fn->wifi_virtual_interface_delete = pcVirtualInterfaceDelete;
    fn->wifi_set_country_code = pcSetCountryCode;
    fn->wifi_get_driver_version = pcGetDriverVersion;
    fn->wifi_get_firmware_version = pcGetFirmwareVersion;
    return WIFI_SUCCESS;
}
