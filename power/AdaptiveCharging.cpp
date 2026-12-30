#include "AdaptiveCharging.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace pc::power {
namespace {

constexpr int64_t kMinute = 60;
constexpr int64_t kHour = 60 * kMinute;
constexpr int64_t kDay = 24 * kHour;

// Only the last two weeks count: a new routine takes over within days.
constexpr int64_t kHistoryWindow = 14 * kDay;
// Sessions that started within this time of day of the current one (either side) predict it. Wide enough
// for a daylight saving change, as the times are UTC.
constexpr int64_t kStartWindow = 90 * kMinute;
constexpr size_t kMinSessions = 4;
// A prediction shorter than this holds nothing: the battery would barely sit at the hold level.
constexpr int64_t kMinPredicted = 5 * kHour;
// The battery is full this long before the expected unplug.
constexpr int64_t kMargin = 30 * kMinute;
// Six minutes per percent left to charge, 2 hours from 80%: slow enough for any laptop's charger near the top.
constexpr int64_t kLeadPerPercent = 6 * kMinute;
// Shorter plugs are noise (a loose cable, a quick top up); longer ones are a clock that jumped.
constexpr int64_t kMinRecorded = 15 * kMinute;
constexpr int64_t kMaxRecorded = 3 * kDay;
constexpr size_t kMaxKept = 60;
// 2026-01-01: a clock before it has not been set yet (no network, a dead RTC battery).
constexpr int64_t kValidEpoch = 1767225600;

int64_t timeOfDay(int64_t epoch) {
    return ((epoch % kDay) + kDay) % kDay;
}

int64_t dayDistance(int64_t a, int64_t b) {
    const int64_t apart = std::abs(timeOfDay(a) - timeOfDay(b));
    return std::min(apart, kDay - apart);
}

bool isPlausible(const ChargeSession& session) {
    const int64_t length = session.unplugged - session.plugged;
    return session.plugged >= kValidEpoch && length >= kMinRecorded && length <= kMaxRecorded;
}

}  // namespace

std::vector<ChargeSession> parseSessions(const std::string& text) {
    std::vector<ChargeSession> sessions;
    for (const std::string& line : android::base::Split(text, "\n")) {
        const std::vector<std::string> fields = android::base::Split(android::base::Trim(line), " ");
        ChargeSession session{};
        if (fields.size() != 2 || !android::base::ParseInt(fields[0], &session.plugged) ||
            !android::base::ParseInt(fields[1], &session.unplugged) || !isPlausible(session)) {
            continue;
        }
        sessions.push_back(session);
    }
    return sessions;
}

std::string formatSessions(const std::vector<ChargeSession>& sessions) {
    std::string text;
    for (const ChargeSession& session : sessions) {
        text += std::to_string(session.plugged) + " " + std::to_string(session.unplugged) + "\n";
    }
    return text;
}

std::optional<int64_t> predictUnplug(const std::vector<ChargeSession>& history, int64_t plugged) {
    std::vector<int64_t> lengths;
    for (const ChargeSession& session : history) {
        const bool isRecent = session.unplugged <= plugged && plugged - session.unplugged <= kHistoryWindow;
        if (!isRecent || dayDistance(session.plugged, plugged) > kStartWindow) continue;
        lengths.push_back(session.unplugged - session.plugged);
    }
    if (lengths.size() < kMinSessions) return std::nullopt;
    // The first quarter of the lengths, not the average: one long weekend does not make every night long, and
    // the short sessions that start at this time pull it down, so the battery is rarely caught at the hold level.
    std::sort(lengths.begin(), lengths.end());
    const int64_t expected = lengths[lengths.size() / 4];
    if (expected < kMinPredicted) return std::nullopt;
    return plugged + expected;
}

AdaptivePlan planCharging(const std::vector<ChargeSession>& history, int64_t plugged, int64_t now,
                          int holdPercent) {
    const std::optional<int64_t> unplug = predictUnplug(history, plugged);
    if (!unplug || now < kValidEpoch) return {AdaptivePhase::kIdle, 0};
    const int64_t readyBy = *unplug - kMargin;
    const int64_t resumeAt = readyBy - (100 - holdPercent) * kLeadPerPercent;
    return {now < resumeAt ? AdaptivePhase::kHolding : AdaptivePhase::kFinishing, readyBy};
}

AdaptiveCharging::AdaptiveCharging(std::string file) : file_(std::move(file)) {}

void AdaptiveCharging::load() {
    if (loaded_) return;
    std::string text;
    // Missing before the first session; /data is mounted before the HAL's class starts.
    android::base::ReadFileToString(file_, &text);
    history_ = parseSessions(text);
    loaded_ = true;
}

void AdaptiveCharging::save() {
    const std::string temporary = file_ + ".new";
    if (!android::base::WriteStringToFile(formatSessions(history_), temporary) ||
        rename(temporary.c_str(), file_.c_str()) != 0) {
        PLOG(WARNING) << "cannot save the charging sessions to " << file_;
    }
}

void AdaptiveCharging::observe(bool onBattery, int64_t now) {
    load();
    if (onBattery_ == onBattery) return;
    const bool isFirst = !onBattery_;
    onBattery_ = onBattery;
    if (!onBattery) {
        // A restarted HAL keeps the start of the session in progress.
        int64_t saved = 0;
        const bool isSaved = isFirst &&
                             android::base::ParseInt(android::base::GetProperty(kPluggedAtProp, ""), &saved) &&
                             saved <= now;
        plugged_ = isSaved ? saved : now;
        android::base::SetProperty(kPluggedAtProp, std::to_string(*plugged_));
        return;
    }
    const ChargeSession session{plugged_.value_or(0), now};
    plugged_.reset();
    android::base::SetProperty(kPluggedAtProp, "");
    if (isFirst || !isPlausible(session)) return;
    history_.push_back(session);
    if (history_.size() > kMaxKept) history_.erase(history_.begin(), history_.end() - kMaxKept);
    LOG(INFO) << "charging session of " << (session.unplugged - session.plugged) / kMinute << " min recorded";
    save();
}

AdaptivePlan AdaptiveCharging::plan(int64_t now, int holdPercent) {
    load();
    if (!plugged_) return {AdaptivePhase::kIdle, 0};
    return planCharging(history_, *plugged_, now, holdPercent);
}

bool AdaptiveCharging::isLearning(int64_t now) {
    load();
    const auto recent = std::count_if(history_.begin(), history_.end(), [now](const ChargeSession& session) {
        return now - session.unplugged <= kHistoryWindow;
    });
    return static_cast<size_t>(recent) < kMinSessions;
}

std::string AdaptiveCharging::describe(int64_t now) {
    load();
    std::string text = "charging sessions recorded: " + std::to_string(history_.size()) + "\n";
    text += "plugged in since: " + (plugged_ ? std::to_string(*plugged_) : std::string("not plugged in")) + "\n";
    const std::optional<int64_t> unplug = predictUnplug(history_, plugged_.value_or(now));
    text += "expected unplug: " + (unplug ? std::to_string(*unplug) : std::string("unknown")) + "\n";
    return text;
}

}  // namespace pc::power
