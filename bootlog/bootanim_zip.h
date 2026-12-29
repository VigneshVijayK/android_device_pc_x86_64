/*
 * SPDX-FileCopyrightText: 2026 Mateus Seiboth
 * SPDX-License-Identifier: Apache-2.0
 *
 * The boot animation zip through libziparchive (the library the stock bootanimation reads it with).
 */
#pragma once

#include <memory>
#include <string>

#include "bootanim_player.h"

namespace pc::bootlog {

// Nothing when the file cannot be opened as a zip.
std::unique_ptr<Archive> openZipArchive(const std::string& path);

}  // namespace pc::bootlog
