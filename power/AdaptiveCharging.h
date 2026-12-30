// Adaptive charging (opt-in, persist.sys.pc.power.adaptive_charging): a PC that is plugged in at about the
// same time every day and stays plugged in for hours (overnight, a desk) holds the battery at kHoldPercent and
// finishes to 100% shortly before it is usually unplugged. The usual unplug comes from the past charging
// sessions, kept in /data/vendor/pc_power/charge_sessions; nothing is held until there are enough of them.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pc::power {

// Set by Settings (system_ext policy: pc_power_settings_prop), read here.
constexpr char kAdaptiveChargingProp[] = "persist.sys.pc.power.adaptive_charging";
// Set here (vendor policy: vendor_pc_power_prop), read by Settings: "off", "learning", "idle",
// "holding <epoch>" or "finishing <epoch>", the epoch (seconds, UTC) being when the battery should be full.
constexpr char kAdaptiveStateProp[] = "vendor.pc.power.adaptive_charging";
// 1 while this HAL holds the battery: outlives a crash of the HAL (not a reboot), so a run that finds the
// feature turned off gives the full charge back.
constexpr char kAdaptiveHeldProp[] = "vendor.pc.power.adaptive_held";
// When the charger was plugged in, so a restarted HAL keeps the session's start.
constexpr char kPluggedAtProp[] = "vendor.pc.power.plugged_at";

constexpr int kHoldPercent = 80;

struct ChargeSession {
    int64_t plugged;    // seconds since the epoch, UTC
    int64_t unplugged;
    bool operator==(const ChargeSession&) const = default;
};

// "1767225600 1767254400" per line; lines that do not parse are left out.
std::vector<ChargeSession> parseSessions(const std::string& text);
std::string formatSessions(const std::vector<ChargeSession>& sessions);

// When a session plugged in at `plugged` is expected to end, from the sessions of the last two weeks that
// lasted at least kLongSession and started within kStartWindow of the same time of day. Empty while
// there are fewer than kMinSessions of them, or when they are too short to be worth holding.
std::optional<int64_t> predictUnplug(const std::vector<ChargeSession>& history, int64_t plugged);

enum class AdaptivePhase { kIdle, kHolding, kFinishing };

struct AdaptivePlan {
    AdaptivePhase phase;
    int64_t readyBy;  // when the battery should be full; 0 in kIdle
};

// What to do now in a session plugged in at `plugged`, holding at `holdPercent`: hold until there is just
// enough time left to charge the rest before the expected unplug, then finish.
AdaptivePlan planCharging(const std::vector<ChargeSession>& history, int64_t plugged, int64_t now,
                          int holdPercent);

// The session log and the state of the current session. Not thread safe: the Controller's lock covers it.
class AdaptiveCharging {
  public:
    explicit AdaptiveCharging(std::string file);

    // The power source as of now; records a session when the charger comes out after a long one.
    void observe(bool onBattery, int64_t now);

    // The plan for this moment; kIdle on battery.
    AdaptivePlan plan(int64_t now, int holdPercent);

    // Whether the last two weeks have too few sessions to predict any.
    bool isLearning(int64_t now);

    std::string describe(int64_t now);

  private:
    void load();
    void save();

    std::string file_;
    bool loaded_ = false;
    std::vector<ChargeSession> history_;
    std::optional<bool> onBattery_;
    std::optional<int64_t> plugged_;
};

}  // namespace pc::power
