/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 *
 * Animation mode of pc-bootlog, free of Android dependencies (also built for the host preview): the boot
 * animation zip's desc.txt and trim.txt as the stock bootanimation reads them, which frame is on screen at
 * each step, the queue between the frame decoder and the screen, and what is drawn over the animation (the top
 * line with the clock and the stage, and the progress bar under the animation).
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bootlog_render.h"

namespace pc::bootlog {

// One "p", "c" or "f" line of desc.txt: the part plays count times (0: until the boot ends) and holds its
// last frame for "pause" frames after each pass, on its background color.
struct AnimationPart {
    int count = 0;
    int pause = 0;
    std::string path;
    Rgb background{0, 0, 0};
};

struct AnimationDesc {
    int width = 0, height = 0, fps = 0;
    std::vector<AnimationPart> parts;
};

// "WIDTH HEIGHT FPS" and the part lines; parts it cannot play ($SYSTEM, other line types) are left out.
// Nothing when there is no valid "WIDTH HEIGHT FPS" line.
std::optional<AnimationDesc> parseDesc(std::string_view text);
// "#rrggbb".
std::optional<Rgb> parseColor(std::string_view hex);
// "WxH+X+Y": where the frame sits inside the animation.
std::optional<Rect> parseTrim(std::string_view line);
// One trim per frame, in frame order; a broken line gives nothing for its frame.
std::vector<std::optional<Rect>> parseTrims(std::string_view text);

struct FrameRef {
    size_t part = 0, frame = 0;
    bool operator==(const FrameRef&) const = default;
};

struct PartPlan {
    int frames = 0, count = 0, pause = 0;
};

// The frame on screen at "step" (one step per 1/fps since the start). Nothing once a finite animation is
// over: the last frame stays on screen.
std::optional<FrameRef> frameAt(const std::vector<PartPlan>& parts, int64_t step);

// The animation at its own size, centered; the part's background fills the rest (as the stock one does).
Rect placeAnimation(int screenWidth, int screenHeight, int width, int height);

// The smallest rectangle holding both; an empty one counts as nothing.
Rect unite(const Rect& a, const Rect& b);

class FrameClock {
  public:
    using Clock = std::chrono::steady_clock;

    FrameClock(Clock::time_point start, int fps);
    int64_t step() const { return stepAt(Clock::now()); }
    int64_t stepAt(Clock::time_point time) const;
    Clock::time_point timeOf(int64_t step) const { return start_ + period_ * step; }

  private:
    Clock::time_point start_;
    std::chrono::nanoseconds period_;
};

struct DecodedFrame {
    int64_t step = 0;
    FrameRef ref;
    // On screen; the pixels are rect.width() x rect.height(), opaque, as Canvas stores them.
    Rect rect{};
    Rgb background{0, 0, 0};
    std::vector<uint32_t> pixels;
};

// Decoded frames waiting for their time, at most "capacity" of them, so the loop of a long animation is
// never held in memory.
class FrameQueue {
  public:
    explicit FrameQueue(size_t capacity);

    // Decoder side: waits until a frame fits; false once the queue was closed.
    bool waitForRoom();
    void push(DecodedFrame frame);
    // Screen side: the newest frame due by "step". The older due ones are dropped, so a slow machine skips
    // frames and keeps the timing.
    std::optional<DecodedFrame> takeDue(int64_t step);
    // Lets the decoder leave.
    void close();

  private:
    std::mutex lock_;
    std::condition_variable room_;
    std::deque<DecodedFrame> frames_;
    size_t capacity_;
    bool closed_ = false;
};

// What pc-bootlog draws over the animation: the log view's top line (the system's name, the clock and the
// stage, and the rule under them) and the progress bar under the animation.
struct ProgressStrip {
    Rect header, rule, bar;
};

// The top line as the log view lays it out. Thin bar a quarter of the animation's width, centered at nine
// tenths of its height (clear of the logo and its texts); kept on screen when the animation is taller.
ProgressStrip makeProgressStrip(const Rect& animation, int screenWidth, int screenHeight, int cellWidth,
                                int cellHeight);

// 0 for the first second, then fades in over half a second.
uint8_t stripOpacity(int64_t sinceStartMs);

struct StripContent {
    const Font* font;  // nothing: the bar and the rule alone
    int progress;      // 0..100
    uint8_t opacity;
    FrameText header;  // the system's name and the clock with the stage
};

void drawProgressStrip(Canvas& canvas, const ProgressStrip& strip, const StripContent& content, Rgb background);

// Keeps the frame on screen and says, at each step, which part of the screen changed.
class AnimationPainter {
  public:
    AnimationPainter(std::shared_ptr<FrameQueue> queue, Rect screen, Rgb background, ProgressStrip strip)
        : queue_(std::move(queue)), screen_(screen), background_(background), strip_(strip) {}

    // Takes the frame due at "step"; the area to paint again, or nothing when nothing changed.
    std::optional<Rect> takeStep(int64_t step, uint8_t stripOpacity);
    // Paints "area" (at least what takeStep asked for): background, frame, then the top line and the bar.
    void paint(Canvas& canvas, const Rect& area, const StripContent& strip) const;
    int shownFrames() const { return shownFrames_; }

  private:
    std::shared_ptr<FrameQueue> queue_;
    Rect screen_;
    Rgb background_;
    ProgressStrip strip_;
    std::optional<DecodedFrame> frame_;
    int shownFrames_ = 0;
};

}  // namespace pc::bootlog
