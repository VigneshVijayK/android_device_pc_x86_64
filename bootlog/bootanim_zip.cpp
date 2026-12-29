/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 */
#include "bootanim_zip.h"

#include <ziparchive/zip_archive.h>

#include <algorithm>

namespace pc::bootlog {

namespace {

// Far above any frame or text file of a boot animation.
constexpr uint64_t kMaxEntryBytes = 64ull << 20;

class ZipArchiveFile : public Archive {
  public:
    explicit ZipArchiveFile(ZipArchiveHandle zip) : zip_(zip) {}
    ~ZipArchiveFile() override { CloseArchive(zip_); }
    ZipArchiveFile(const ZipArchiveFile&) = delete;
    ZipArchiveFile& operator=(const ZipArchiveFile&) = delete;

    std::vector<std::string> list(const std::string& dir, std::string_view suffix) const override {
        const std::string prefix = dir + "/";
        void* cookie = nullptr;
        if (StartIteration(zip_, &cookie, prefix, suffix) != 0) return {};
        std::vector<std::string> names;
        ZipEntry64 entry;
        std::string name;
        while (Next(cookie, &entry, &name) == 0) {
            if (name.find('/', prefix.size()) == std::string::npos) names.push_back(name);
        }
        EndIteration(cookie);
        std::sort(names.begin(), names.end());
        return names;
    }

    bool read(const std::string& name, std::vector<uint8_t>& out) const override {
        ZipEntry64 entry;
        if (FindEntry(zip_, name, &entry) != 0 || entry.uncompressed_length > kMaxEntryBytes) return false;
        out.resize(entry.uncompressed_length);
        return ExtractToMemory(zip_, &entry, out.data(), out.size()) == 0;
    }

  private:
    ZipArchiveHandle zip_;
};

}  // namespace

std::unique_ptr<Archive> openZipArchive(const std::string& path) {
    ZipArchiveHandle zip = nullptr;
    // The handle is released by CloseArchive even when the open fails.
    if (OpenArchive(path.c_str(), &zip) != 0) {
        CloseArchive(zip);
        return nullptr;
    }
    return std::make_unique<ZipArchiveFile>(zip);
}

}  // namespace pc::bootlog
