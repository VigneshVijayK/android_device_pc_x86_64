/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 *
 * The boot animation zip as the stock bootanimation plays it (desc.txt, each part's frames in name order and
 * its trim.txt) and the thread that decodes its frames ahead of time with libpng. No Android dependency: the
 * zip comes through Archive (libziparchive on the device, bootanim_zip.cpp; a small reader in the host
 * preview).
 */
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bootanim_model.h"

namespace pc::bootlog {

class Archive {
  public:
    virtual ~Archive() = default;
    // Names of the entries right inside "dir" (no deeper) ending in "suffix", in name order.
    virtual std::vector<std::string> list(const std::string& dir, std::string_view suffix) const = 0;
    // The whole entry; false when it is missing or cannot be read.
    virtual bool read(const std::string& name, std::vector<uint8_t>& out) const = 0;
};

class AnimationSource {
  public:
    // Nothing when desc.txt is missing or broken or no part has a frame.
    static std::shared_ptr<AnimationSource> open(std::unique_ptr<Archive> archive, int screenWidth,
                                                 int screenHeight);

    const AnimationDesc& desc() const { return desc_; }
    const std::vector<PartPlan>& plan() const { return plan_; }
    // Where the animation sits on the screen.
    const Rect& placement() const { return placement_; }
    Rgb firstBackground() const;
    // Reads and decodes one frame over its part's background. Only the decoder thread calls it.
    std::optional<DecodedFrame> decode(FrameRef ref, int64_t step);

  private:
    struct Part {
        AnimationPart desc;
        std::vector<std::string> frames;
        std::vector<std::optional<Rect>> trims;
    };

    explicit AnimationSource(std::unique_ptr<Archive> archive) : archive_(std::move(archive)) {}
    bool load(int screenWidth, int screenHeight);
    std::optional<std::string> readText(const std::string& name) const;
    Rect trimOf(const Part& part, size_t frame) const;

    std::unique_ptr<Archive> archive_;
    AnimationDesc desc_;
    std::vector<Part> parts_;
    std::vector<PartPlan> plan_;
    Rect placement_{};
    std::vector<uint8_t> file_;  // decode()'s buffer
};

// Decodes the frames due from step 0 on into "queue", on a detached thread holding its own references.
// Frames already late are skipped; it ends when the animation is over or the queue is closed.
void startFrameDecoder(std::shared_ptr<AnimationSource> source, std::shared_ptr<FrameQueue> queue,
                       FrameClock clock);

}  // namespace pc::bootlog
