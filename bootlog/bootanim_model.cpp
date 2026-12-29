/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 */
#include "bootanim_model.h"

#include <algorithm>
#include <charconv>

namespace pc::bootlog {

namespace {

constexpr std::string_view kPartTypes = "pcf";
// A part taken from the system's own animation: not played here.
constexpr std::string_view kSystemPart = "$SYSTEM";
constexpr std::string_view kSpaces = " \t\r";
constexpr int kMinFps = 1, kMaxFps = 120;
// Nine tenths of the animation's height, in tenths.
constexpr int kStripAtTenths = 9;
constexpr int64_t kStripDelayMs = 1000;
constexpr int64_t kStripFadeMs = 500;

std::string_view trim(std::string_view text) {
    const size_t first = text.find_first_not_of(kSpaces);
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(kSpaces) - first + 1);
}

// The lines that are not blank, without their surrounding spaces.
std::vector<std::string_view> splitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        const std::string_view line = trim(text.substr(0, end));
        if (!line.empty()) lines.push_back(line);
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return lines;
}

std::vector<std::string_view> splitWords(std::string_view line) {
    std::vector<std::string_view> words;
    while (!(line = trim(line)).empty()) {
        const size_t end = std::min(line.find_first_of(kSpaces), line.size());
        words.push_back(line.substr(0, end));
        line.remove_prefix(end);
    }
    return words;
}

std::optional<int> parseInt(std::string_view word) {
    int value = 0;
    const char* end = word.data() + word.size();
    const auto [stop, error] = std::from_chars(word.data(), end, value);
    if (word.empty() || error != std::errc() || stop != end) return std::nullopt;
    return value;
}

bool isPartLine(const std::vector<std::string_view>& words) {
    return words.size() >= 4 && words[0].size() == 1 && kPartTypes.find(words[0][0]) != std::string_view::npos &&
           words[3] != kSystemPart;
}

std::optional<AnimationPart> parsePart(const std::vector<std::string_view>& words) {
    if (!isPartLine(words)) return std::nullopt;
    const std::optional<int> count = parseInt(words[1]), pause = parseInt(words[2]);
    if (!count || !pause || *count < 0) return std::nullopt;
    AnimationPart part{*count, std::max(*pause, 0), std::string(words[3]), Rgb{0, 0, 0}};
    // "p count pause path #rrggbb ..."; "f" lines have the frames to fade before the color.
    const auto color = std::find_if(words.begin() + 4, words.end(),
                                    [](std::string_view word) { return word.starts_with('#'); });
    if (color != words.end()) part.background = parseColor(*color).value_or(part.background);
    return part;
}

bool readHeader(const std::vector<std::string_view>& words, AnimationDesc& desc) {
    if (words.size() < 3) return false;
    const std::optional<int> width = parseInt(words[0]), height = parseInt(words[1]), fps = parseInt(words[2]);
    if (!width || !height || !fps || *width <= 0 || *height <= 0 || *fps <= 0) return false;
    desc.width = *width;
    desc.height = *height;
    desc.fps = std::clamp(*fps, kMinFps, kMaxFps);
    return true;
}

bool isEmpty(const Rect& rect) {
    return rect.width() <= 0 || rect.height() <= 0;
}

}  // namespace

std::optional<AnimationDesc> parseDesc(std::string_view text) {
    AnimationDesc desc;
    bool hasHeader = false;
    for (std::string_view line : splitLines(text)) {
        const std::vector<std::string_view> words = splitWords(line);
        if (!hasHeader && readHeader(words, desc)) {
            hasHeader = true;
            continue;
        }
        if (std::optional<AnimationPart> part = parsePart(words)) desc.parts.push_back(std::move(*part));
    }
    if (!hasHeader) return std::nullopt;
    return desc;
}

std::optional<Rgb> parseColor(std::string_view hex) {
    if (hex.size() != 7 || hex[0] != '#') return std::nullopt;
    uint8_t channels[3];
    for (size_t i = 0; i < 3; ++i) {
        const char* first = hex.data() + 1 + 2 * i;
        unsigned value = 0;
        const auto [stop, error] = std::from_chars(first, first + 2, value, 16);
        if (error != std::errc() || stop != first + 2) return std::nullopt;
        channels[i] = static_cast<uint8_t>(value);
    }
    return Rgb{channels[0], channels[1], channels[2]};
}

std::optional<Rect> parseTrim(std::string_view line) {
    line = trim(line);
    const size_t times = line.find('x');
    const size_t plusX = line.find('+');
    if (times == std::string_view::npos || plusX == std::string_view::npos || plusX < times) return std::nullopt;
    const size_t plusY = line.find('+', plusX + 1);
    if (plusY == std::string_view::npos) return std::nullopt;
    const std::optional<int> width = parseInt(line.substr(0, times));
    const std::optional<int> height = parseInt(line.substr(times + 1, plusX - times - 1));
    const std::optional<int> x = parseInt(line.substr(plusX + 1, plusY - plusX - 1));
    const std::optional<int> y = parseInt(line.substr(plusY + 1));
    if (!width || !height || !x || !y || *width <= 0 || *height <= 0 || *x < 0 || *y < 0) return std::nullopt;
    return Rect{*x, *y, *x + *width, *y + *height};
}

std::vector<std::optional<Rect>> parseTrims(std::string_view text) {
    std::vector<std::optional<Rect>> trims;
    for (std::string_view line : splitLines(text)) trims.push_back(parseTrim(line));
    return trims;
}

std::optional<FrameRef> frameAt(const std::vector<PartPlan>& parts, int64_t step) {
    step = std::max<int64_t>(step, 0);
    for (size_t i = 0; i < parts.size(); ++i) {
        const PartPlan& part = parts[i];
        if (part.frames <= 0) continue;
        const int64_t pass = int64_t{part.frames} + std::max(part.pause, 0);
        const int64_t length = pass * part.count;
        if (part.count > 0 && step >= length) {
            step -= length;
            continue;
        }
        return FrameRef{i, static_cast<size_t>(std::min<int64_t>(step % pass, part.frames - 1))};
    }
    return std::nullopt;
}

Rect placeAnimation(int screenWidth, int screenHeight, int width, int height) {
    const int left = (screenWidth - width) / 2, top = (screenHeight - height) / 2;
    return {left, top, left + width, top + height};
}

Rect unite(const Rect& a, const Rect& b) {
    if (isEmpty(a)) return b;
    if (isEmpty(b)) return a;
    return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right), std::max(a.bottom, b.bottom)};
}

FrameClock::FrameClock(Clock::time_point start, int fps)
    : start_(start), period_(std::chrono::nanoseconds(1'000'000'000LL / std::clamp(fps, kMinFps, kMaxFps))) {}

int64_t FrameClock::stepAt(Clock::time_point time) const {
    if (time <= start_) return 0;
    return (time - start_) / period_;
}

FrameQueue::FrameQueue(size_t capacity) : capacity_(std::max<size_t>(capacity, 1)) {}

bool FrameQueue::waitForRoom() {
    std::unique_lock<std::mutex> guard(lock_);
    room_.wait(guard, [this] { return closed_ || frames_.size() < capacity_; });
    return !closed_;
}

void FrameQueue::push(DecodedFrame frame) {
    std::lock_guard<std::mutex> guard(lock_);
    frames_.push_back(std::move(frame));
}

std::optional<DecodedFrame> FrameQueue::takeDue(int64_t step) {
    std::optional<DecodedFrame> due;
    {
        std::lock_guard<std::mutex> guard(lock_);
        while (!frames_.empty() && frames_.front().step <= step) {
            due = std::move(frames_.front());
            frames_.pop_front();
        }
    }
    room_.notify_one();
    return due;
}

void FrameQueue::close() {
    {
        std::lock_guard<std::mutex> guard(lock_);
        closed_ = true;
    }
    room_.notify_all();
}

ProgressStrip makeProgressStrip(const Rect& animation, int screenWidth, int screenHeight, int cellWidth,
                                int cellHeight) {
    const int barWidth = std::clamp(animation.width() / 4, 1, std::max(1, screenWidth - 2 * cellWidth));
    const int barHeight = std::max(3, cellHeight / 6);
    // The lowest the bar can sit and keep a line's height under it.
    const int lowest = screenHeight - cellHeight - barHeight;
    const int barTop = std::max(0, std::min(animation.top + animation.height() * kStripAtTenths / 10, lowest));
    const int barLeft = (screenWidth - barWidth) / 2;
    const Layout layout = makeLayout(screenWidth, screenHeight, cellWidth, cellHeight);
    return ProgressStrip{layout.header, layout.rule, Rect{barLeft, barTop, barLeft + barWidth, barTop + barHeight}};
}

uint8_t stripOpacity(int64_t sinceStartMs) {
    return static_cast<uint8_t>(std::clamp<int64_t>((sinceStartMs - kStripDelayMs) * 255 / kStripFadeMs, 0, 255));
}

void drawProgressStrip(Canvas& canvas, const ProgressStrip& strip, const StripContent& content, Rgb background) {
    if (content.opacity == 0) return;
    const Palette& palette = defaultPalette();
    const Rect& bar = strip.bar;
    const int filled = bar.width() * std::clamp(content.progress, 0, 100) / 100;
    canvas.fill(bar, mixColor(background, palette.barTrack, content.opacity));
    canvas.fill({bar.left, bar.top, bar.left + filled, bar.bottom}, mixColor(background, palette.barFill, content.opacity));
    const HeaderColors colors{mixColor(background, palette.title, content.opacity),
                              mixColor(background, palette.clock, content.opacity),
                              mixColor(background, palette.rule, content.opacity)};
    canvas.fill(strip.rule, colors.rule);
    if (content.font == nullptr) return;
    drawHeader(canvas, strip.header, strip.rule, *content.font, content.header, colors);
}

std::optional<Rect> AnimationPainter::takeStep(int64_t step, uint8_t stripOpacity) {
    std::optional<DecodedFrame> due = queue_->takeDue(step);
    if (!due && stripOpacity == 0) return std::nullopt;
    // The clock changes at every step: the top line is painted again with the strip.
    const Rect strip = stripOpacity > 0 ? unite(strip_.bar, unite(strip_.header, strip_.rule)) : Rect{};
    if (!due) return strip;
    // The old frame's place too: a smaller frame leaves it to the background.
    const Rect changed = unite(strip, unite(due->rect, frame_ ? frame_->rect : Rect{}));
    const Rect dirty = due->background == background_ ? changed : screen_;
    background_ = due->background;
    frame_ = std::move(due);
    ++shownFrames_;
    return dirty;
}

void AnimationPainter::paint(Canvas& canvas, const Rect& area, const StripContent& strip) const {
    canvas.fill(area, background_);
    if (frame_) canvas.copy(frame_->pixels.data(), frame_->rect, area);
    drawProgressStrip(canvas, strip_, strip, background_);
}

}  // namespace pc::bootlog
