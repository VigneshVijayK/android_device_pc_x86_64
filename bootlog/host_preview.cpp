/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host preview of pc-bootlog's animation mode: the same model, drawing and frame decoder as the device, in an
 * X11 window, with a made-up log that walks the boot stages in about 25 s. Built and started by host_preview.sh;
 * not part of the Android build.
 *
 * Options: --zip FILE --font-dir DIR --size WxH --lang pt|en --no-progress --loop
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <png.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "bootanim_model.h"
#include "bootanim_player.h"
#include "bootlog_model.h"
#include "bootlog_render.h"

namespace pc::bootlog {
namespace {

using namespace std::chrono_literals;

// ---- zip: enough of the format for a boot animation (stored or deflated entries) ----

struct ZipEntryInfo {
    std::string name;
    uint16_t method;
    uint32_t compressedSize, size, localOffset;
};

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | p[1] << 8);
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0] | p[1] << 8 | p[2] << 16) | static_cast<uint32_t>(p[3]) << 24;
}

class HostZip : public Archive {
  public:
    static std::unique_ptr<Archive> open(std::shared_ptr<const std::vector<uint8_t>> data) {
        auto zip = std::unique_ptr<HostZip>(new HostZip(std::move(data)));
        if (!zip->readDirectory()) return nullptr;
        return zip;
    }

    std::vector<std::string> list(const std::string& dir, std::string_view suffix) const override {
        const std::string prefix = dir + "/";
        std::vector<std::string> names;
        for (const ZipEntryInfo& entry : entries_) {
            const std::string_view name = entry.name;
            if (name.starts_with(prefix) && name.ends_with(suffix) && name.find('/', prefix.size()) == std::string::npos)
                names.push_back(entry.name);
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    bool read(const std::string& name, std::vector<uint8_t>& out) const override {
        const auto entry = std::find_if(entries_.begin(), entries_.end(),
                                        [&](const ZipEntryInfo& e) { return e.name == name; });
        if (entry == entries_.end()) return false;
        const std::vector<uint8_t>& data = *data_;
        if (size_t{entry->localOffset} + 30 > data.size()) return false;
        const uint8_t* local = data.data() + entry->localOffset;
        const size_t start = size_t{entry->localOffset} + 30 + le16(local + 26) + le16(local + 28);
        if (start + entry->compressedSize > data.size()) return false;
        out.resize(entry->size);
        if (entry->method == 0) {
            std::copy_n(data.data() + start, entry->size, out.begin());
            return entry->compressedSize == entry->size;
        }
        return inflateRaw(data.data() + start, entry->compressedSize, out);
    }

  private:
    explicit HostZip(std::shared_ptr<const std::vector<uint8_t>> data) : data_(std::move(data)) {}

    bool readDirectory() {
        const std::vector<uint8_t>& data = *data_;
        if (data.size() < 22) return false;
        size_t end = data.size() - 22;
        const size_t lowest = end > 65557 ? end - 65557 : 0;
        while (end > lowest && le32(&data[end]) != 0x06054b50) --end;
        if (le32(&data[end]) != 0x06054b50) return false;
        size_t at = le32(&data[end + 16]);
        for (int count = le16(&data[end + 10]); count > 0 && at + 46 <= data.size(); --count) {
            const uint8_t* h = &data[at];
            if (le32(h) != 0x02014b50) return false;
            const size_t nameLength = le16(h + 28);
            entries_.push_back({std::string(reinterpret_cast<const char*>(h + 46), nameLength), le16(h + 10),
                                le32(h + 20), le32(h + 24), le32(h + 42)});
            at += 46 + nameLength + le16(h + 30) + le16(h + 32);
        }
        return !entries_.empty();
    }

    static bool inflateRaw(const uint8_t* in, uint32_t inSize, std::vector<uint8_t>& out) {
        z_stream stream{};
        if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return false;
        stream.next_in = const_cast<uint8_t*>(in);
        stream.avail_in = inSize;
        stream.next_out = out.data();
        stream.avail_out = static_cast<uInt>(out.size());
        const int result = inflate(&stream, Z_FINISH);
        inflateEnd(&stream);
        return result == Z_STREAM_END;
    }

    std::shared_ptr<const std::vector<uint8_t>> data_;
    std::vector<ZipEntryInfo> entries_;
};

std::shared_ptr<const std::vector<uint8_t>> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    return std::make_shared<const std::vector<uint8_t>>(std::istreambuf_iterator<char>(in),
                                                        std::istreambuf_iterator<char>());
}

// ---- font: the device's glyph strips ----

std::optional<Font> readFont(const std::string& dir, int screenWidth, int screenHeight) {
    std::vector<GrayImage> strips;
    for (const char* file : {"font-12x22.png", "font-17x32.png"}) {
        png_image image;
        memset(&image, 0, sizeof(image));
        image.version = PNG_IMAGE_VERSION;
        if (!png_image_begin_read_from_file(&image, (dir + "/" + file).c_str())) continue;
        image.format = PNG_FORMAT_GRAY;
        GrayImage strip{static_cast<int>(image.width), static_cast<int>(image.height),
                        std::vector<uint8_t>(PNG_IMAGE_SIZE(image))};
        if (png_image_finish_read(&image, nullptr, strip.gray.data(), 0, nullptr)) strips.push_back(std::move(strip));
    }
    if (strips.empty()) return std::nullopt;
    std::vector<int> cellHeights;
    for (const GrayImage& strip : strips) cellHeights.push_back(strip.height / 2);
    const FontChoice choice = chooseFont(screenWidth, screenHeight, 0.f, cellHeights);
    return Font::fromStrip(std::move(strips[choice.index]), choice.scale);
}

// ---- made-up boot log ----

struct FakeLine {
    std::chrono::milliseconds at;
    const char* line;
};

constexpr FakeLine kFakeBoot[] = {
        {300ms, "I/SurfaceFlinger(  310): SurfaceFlinger is starting"},
        {1500ms, "I/boot_progress_start(  402): 1500"},
        {3000ms, "I/boot_progress_preload_start(  402): 3000"},
        {6000ms, "I/boot_progress_preload_end(  402): 6000"},
        {8000ms, "I/boot_progress_system_run(  640): 8000"},
        {10000ms, "I/boot_progress_pms_start(  640): 10000"},
        {12000ms, "I/boot_progress_pms_data_scan_start(  640): 12000"},
        {16000ms, "I/boot_progress_pms_ready(  640): 16000"},
        {20000ms, "I/boot_progress_ams_ready(  640): 20000"},
        {25000ms, "I/boot_progress_enable_screen(  640): 25000"},
};

void startFakeLog(std::shared_ptr<BootModel> model, std::chrono::steady_clock::time_point start) {
    std::thread([model = std::move(model), start]() {
        for (const FakeLine& line : kFakeBoot) {
            std::this_thread::sleep_until(start + line.at);
            model->addLine(line.line);
        }
    }).detach();
}

// ---- window ----

class Window {
  public:
    static std::unique_ptr<Window> open(int width, int height) {
        ::Display* display = XOpenDisplay(nullptr);
        if (display == nullptr) return nullptr;
        return std::unique_ptr<Window>(new Window(display, width, height));
    }

    ~Window() {
        image_->data = nullptr;  // owned by pixels_
        XDestroyImage(image_);
        XCloseDisplay(display_);
    }

    Canvas canvas() { return Canvas(pixels_.data(), width_, height_, width_); }

    // Shows "area" of the canvas; false once the window was closed (Esc, q or the close button).
    bool show(const Rect& area) {
        const Rect clipped{std::max(area.left, 0), std::max(area.top, 0), std::min(area.right, width_),
                           std::min(area.bottom, height_)};
        for (int y = clipped.top; y < clipped.bottom; ++y)
            for (int x = clipped.left; x < clipped.right; ++x) {
                const uint32_t p = pixels_[static_cast<size_t>(y) * width_ + x];
                xpixels_[static_cast<size_t>(y) * width_ + x] = (p & 0xff00ff00u) | (p & 0xffu) << 16 | ((p >> 16) & 0xffu);
            }
        if (clipped.width() > 0 && clipped.height() > 0)
            XPutImage(display_, window_, gc_, image_, clipped.left, clipped.top, clipped.left, clipped.top,
                      clipped.width(), clipped.height());
        XFlush(display_);
        return handleEvents();
    }

  private:
    Window(::Display* display, int width, int height)
        : display_(display), width_(width), height_(height), pixels_(static_cast<size_t>(width) * height),
          xpixels_(static_cast<size_t>(width) * height) {
        const int screen = DefaultScreen(display_);
        window_ = XCreateSimpleWindow(display_, RootWindow(display_, screen), 0, 0, width, height, 0, 0, 0);
        XStoreName(display_, window_, "pc-bootlog preview");
        XSizeHints hints{};
        hints.flags = PMinSize | PMaxSize;
        hints.min_width = hints.max_width = width;
        hints.min_height = hints.max_height = height;
        XSetWMNormalHints(display_, window_, &hints);
        deleteAtom_ = XInternAtom(display_, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(display_, window_, &deleteAtom_, 1);
        XSelectInput(display_, window_, ExposureMask | KeyPressMask);
        XMapWindow(display_, window_);
        gc_ = DefaultGC(display_, screen);
        Visual* visual = DefaultVisual(display_, screen);
        if (visual->red_mask != 0xff0000) fprintf(stderr, "unexpected visual (red mask %lx): colors may be off\n", visual->red_mask);
        image_ = XCreateImage(display_, visual, DefaultDepth(display_, screen), ZPixmap, 0,
                              reinterpret_cast<char*>(xpixels_.data()), width, height, 32, width * 4);
    }

    bool handleEvents() {
        while (XPending(display_)) {
            XEvent event;
            XNextEvent(display_, &event);
            if (event.type == Expose) XPutImage(display_, window_, gc_, image_, 0, 0, 0, 0, width_, height_);
            if (event.type == ClientMessage && static_cast<Atom>(event.xclient.data.l[0]) == deleteAtom_) return false;
            if (event.type == KeyPress) {
                const KeySym key = XLookupKeysym(&event.xkey, 0);
                if (key == XK_Escape || key == XK_q) return false;
            }
        }
        return true;
    }

    ::Display* display_;
    int width_, height_;
    std::vector<uint32_t> pixels_, xpixels_;
    ::Window window_{};
    GC gc_{};
    Atom deleteAtom_{};
    XImage* image_ = nullptr;
};

// ---- one boot ----

struct Options {
    std::string zip, fontDir = ".";
    int width = 1366, height = 768;
    Language language = Language::kEnglish;
    bool progress = true, loop = false;
};

enum class BootEnd { kDone, kClosed, kBroken };

BootEnd playOnce(Window& window, const Options& options, const std::shared_ptr<const std::vector<uint8_t>>& zip,
                 const std::optional<Font>& font) {
    std::shared_ptr<AnimationSource> source = AnimationSource::open(HostZip::open(zip), options.width, options.height);
    if (!source) return BootEnd::kBroken;
    const int cellWidth = font ? font->cellWidth() : 12, cellHeight = font ? font->cellHeight() : 22;
    const ProgressStrip strip = makeProgressStrip(source->placement(), options.width, options.height, cellWidth, cellHeight);
    const Rect screen{0, 0, options.width, options.height};
    auto queue = std::make_shared<FrameQueue>(4);
    AnimationPainter painter(queue, screen, source->firstBackground(), strip);
    auto model = std::make_shared<BootModel>();
    const auto start = std::chrono::steady_clock::now();
    const FrameClock clock(start, source->desc().fps);
    startFakeLog(model, start);
    startFrameDecoder(source, queue, clock);
    printf("%dx%d, %d fps, %zu parts, on %dx%d\n", source->desc().width, source->desc().height, source->desc().fps,
           source->desc().parts.size(), options.width, options.height);
    Canvas canvas = window.canvas();
    canvas.fill(screen, source->firstBackground());
    window.show(screen);
    int shownProgress = 0;
    ExitWatch watch(false);
    while (!watch.shouldExit(false, model->screenEnabled())) {
        const auto now = std::chrono::steady_clock::now();
        const int64_t sinceStartMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        const uint8_t opacity = options.progress ? stripOpacity(sinceStartMs) : 0;
        const std::optional<Rect> dirty = painter.takeStep(clock.stepAt(now), opacity);
        shownProgress = stepProgress(shownProgress, model->progress());
        const std::string_view stage = stageName(model->stage(), options.language);
        // The preview's clock starts at 5 s, about where a real boot is when the animation starts.
        const StripContent content{font ? &*font : nullptr, shownProgress, opacity,
                                   FrameText{std::string(title(options.language)), formatClock(sinceStartMs + 5000, stage)}};
        if (dirty) painter.paint(canvas, *dirty, content);
        if (!window.show(dirty.value_or(Rect{}))) {
            queue->close();
            return BootEnd::kClosed;
        }
        std::this_thread::sleep_until(clock.timeOf(clock.step() + 1));
    }
    printf("boot done: %d frames shown in %lld steps\n", painter.shownFrames(), static_cast<long long>(clock.step()));
    queue->close();
    return BootEnd::kDone;
}

bool parseSize(const char* text, Options& options) {
    return sscanf(text, "%dx%d", &options.width, &options.height) == 2 && options.width > 0 && options.height > 0;
}

std::optional<Options> parseOptions(int argc, char** argv) {
    Options options;
    const char* lang = getenv("LANG");
    options.language = pickLanguage(lang ? lang : "", "");
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--zip" && hasValue) { options.zip = argv[++i]; continue; }
        if (arg == "--font-dir" && hasValue) { options.fontDir = argv[++i]; continue; }
        if (arg == "--size" && hasValue && parseSize(argv[++i], options)) continue;
        if (arg == "--lang" && hasValue) { options.language = pickLanguage(argv[++i], ""); continue; }
        if (arg == "--no-progress") { options.progress = false; continue; }
        if (arg == "--loop") { options.loop = true; continue; }
        fprintf(stderr, "usage: %s --zip FILE [--font-dir DIR] [--size WxH] [--lang pt|en] [--no-progress] [--loop]\n", argv[0]);
        return std::nullopt;
    }
    if (options.zip.empty()) return std::nullopt;
    return options;
}

int run(int argc, char** argv) {
    const std::optional<Options> options = parseOptions(argc, argv);
    if (!options) return 2;
    const std::shared_ptr<const std::vector<uint8_t>> zip = readFile(options->zip);
    if (!zip) return fprintf(stderr, "cannot read %s\n", options->zip.c_str()), 1;
    const std::optional<Font> font = readFont(options->fontDir, options->width, options->height);
    if (!font) fprintf(stderr, "no font in %s: the bar shows without the stage name\n", options->fontDir.c_str());
    std::unique_ptr<Window> window = Window::open(options->width, options->height);
    if (!window) return fprintf(stderr, "cannot open the X display (DISPLAY=%s)\n", getenv("DISPLAY") ? getenv("DISPLAY") : ""), 1;
    BootEnd end;
    while ((end = playOnce(*window, *options, zip, font)) == BootEnd::kDone && options->loop) continue;
    if (end == BootEnd::kBroken) fprintf(stderr, "%s is not a boot animation this program can play\n", options->zip.c_str());
    return end == BootEnd::kBroken ? 1 : 0;
}

}  // namespace
}  // namespace pc::bootlog

int main(int argc, char** argv) {
    return pc::bootlog::run(argc, argv);
}
