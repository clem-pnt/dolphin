// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <vector>

#include "Common/CommonTypes.h"

namespace DiscIO
{
class Volume;
}

namespace SkylanderSelect
{
struct Image
{
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> rgba;
};

// Reads the illustration of a character from the game disc (Skylanders: Spyro's Adventure).
// Returns nullopt if the disc doesn't have one, or is another game.
std::optional<Image> ReadDiscPortrait(const DiscIO::Volume& disc, u16 figure_id);
}  // namespace SkylanderSelect
