/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 */
#include "bootanim_player.h"

#include <png.h>

#include <algorithm>
#include <cstring>
#include <thread>

namespace pc::bootlog {

namespace {

constexpr uint32_t kMaxFrameSide = 8192;

struct PngImage {
    png_image image;

    PngImage() {
        memset(&image, 0, sizeof(image));
        image.version = PNG_IMAGE_VERSION;
    }
    ~PngImage() { png_image_free(&image); }
    PngImage(const PngImage&) = delete;
    PngImage& operator=(const PngImage&) = delete;

    bool hasUsableSize() const {
        return image.width > 0 && image.height > 0 && image.width <= kMaxFrameSide && image.height <= kMaxFrameSide;
    }
};

}  // namespace

std::shared_ptr<AnimationSource> AnimationSource::open(std::unique_ptr<Archive> archive, int screenWidth,
                                                       int screenHeight) {
    if (archive == nullptr) return nullptr;
    std::shared_ptr<AnimationSource> source(new AnimationSource(std::move(archive)));
    if (!source->load(screenWidth, screenHeight)) return nullptr;
    return source;
}

bool AnimationSource::load(int screenWidth, int screenHeight) {
    const std::optional<std::string> descText = readText("desc.txt");
    std::optional<AnimationDesc> desc = descText ? parseDesc(*descText) : std::nullopt;
    if (!desc) return false;
    desc_ = std::move(*desc);
    for (const AnimationPart& part : desc_.parts) {
        Part loaded{part, archive_->list(part.path, ".png"), {}};
        if (const std::optional<std::string> trims = readText(part.path + "/trim.txt")) loaded.trims = parseTrims(*trims);
        plan_.push_back(PartPlan{static_cast<int>(loaded.frames.size()), part.count, part.pause});
        parts_.push_back(std::move(loaded));
    }
    placement_ = placeAnimation(screenWidth, screenHeight, desc_.width, desc_.height);
    return frameAt(plan_, 0).has_value();
}

std::optional<std::string> AnimationSource::readText(const std::string& name) const {
    std::vector<uint8_t> bytes;
    if (!archive_->read(name, bytes)) return std::nullopt;
    return std::string(bytes.begin(), bytes.end());
}

Rgb AnimationSource::firstBackground() const {
    const std::optional<FrameRef> first = frameAt(plan_, 0);
    return first ? parts_[first->part].desc.background : Rgb{0, 0, 0};
}

// Without a trim line the frame starts at the animation's corner (the stock animation's untrimmed frames).
Rect AnimationSource::trimOf(const Part& part, size_t frame) const {
    if (frame < part.trims.size() && part.trims[frame]) return *part.trims[frame];
    return Rect{0, 0, desc_.width, desc_.height};
}

std::optional<DecodedFrame> AnimationSource::decode(FrameRef ref, int64_t step) {
    const Part& part = parts_[ref.part];
    if (!archive_->read(part.frames[ref.frame], file_)) return std::nullopt;
    PngImage png;
    if (!png_image_begin_read_from_memory(&png.image, file_.data(), file_.size())) return std::nullopt;
    png.image.format = PNG_FORMAT_RGBA;
    if (!png.hasUsableSize()) return std::nullopt;
    const auto width = static_cast<int>(png.image.width), height = static_cast<int>(png.image.height);
    const Rect trim = trimOf(part, ref.frame);
    const int left = placement_.left + trim.left, top = placement_.top + trim.top;
    DecodedFrame frame{step, ref, Rect{left, top, left + width, top + height}, part.desc.background,
                       std::vector<uint32_t>(static_cast<size_t>(width) * height)};
    if (!png_image_finish_read(&png.image, nullptr, frame.pixels.data(), 0, nullptr)) return std::nullopt;
    flattenOnto(frame.pixels, frame.background);
    return frame;
}

void startFrameDecoder(std::shared_ptr<AnimationSource> source, std::shared_ptr<FrameQueue> queue,
                       FrameClock clock) {
    std::thread([source = std::move(source), queue = std::move(queue), clock]() {
        std::optional<FrameRef> last;
        for (int64_t step = 0; queue->waitForRoom(); ++step) {
            step = std::max(step, clock.step());
            const std::optional<FrameRef> ref = frameAt(source->plan(), step);
            if (!ref) return;
            // A held frame (pause): nothing to decode, wait for the step to come.
            if (ref == last) {
                std::this_thread::sleep_until(clock.timeOf(step));
                continue;
            }
            last = ref;
            // A frame that cannot be decoded is skipped; the previous one stays on screen.
            if (std::optional<DecodedFrame> frame = source->decode(*ref, step)) queue->push(std::move(*frame));
        }
    }).detach();
}

}  // namespace pc::bootlog
