// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/SkylanderDiscPortraits.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/StringUtil.h"
#include "Common/Swap.h"

#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"

#include "VideoCommon/TextureDecoder.h"

namespace SkylanderSelect
{
namespace
{
// The illustrations are 512x512 CMPR textures stored at the end of their file. The picture itself
// is upside down, in a band with rounded corners. This is the part inside the corners.
constexpr u32 TEXTURE_SIZE = 512;
constexpr u32 TEXTURE_BYTES = TEXTURE_SIZE * TEXTURE_SIZE / 2;
constexpr u32 TEXTURE_BYTES_WITH_ALPHA = TEXTURE_BYTES * 2;
constexpr u32 CROP_LEFT = 22;
constexpr u32 CROP_RIGHT = 490;
constexpr u32 CROP_TOP = 84;
constexpr u32 CROP_BOTTOM = 428;

constexpr u32 IGA_HEADER_SIZE = 0x30;
constexpr u32 IGA_MAX_ENTRIES = 0x4000;
constexpr u32 IGA_MAX_NAMES_SIZE = 0x200000;
constexpr u32 IGA_UNCOMPRESSED = 0xffffffff;

std::unique_ptr<DiscIO::FileInfo> FindArchive(const DiscIO::FileSystem& file_system, u16 id)
{
  std::string_view suffix;
  if (id == 28)  // Spyro (Dark)
  {
    id = 16;
    suffix = "_Dark.arc";
  }
  else if (id >= 400 && id < 500)
  {
    id -= 400;
    suffix = "_Legendary.arc";
  }

  const auto directory = file_system.FindFileInfo("character");
  if (!directory || !directory->IsDirectory())
    return nullptr;

  const std::string prefix = fmt::format("{:03}_", id);
  std::unique_ptr<DiscIO::FileInfo> best;
  size_t best_length = 0;
  for (const DiscIO::FileInfo& file : *directory)
  {
    const std::string name = file.GetName();
    if (file.IsDirectory() || !name.starts_with(prefix) || !name.ends_with(".arc"))
      continue;
    if (!suffix.empty() && name.ends_with(suffix))
      return file.clone();
    // The regular version has the shortest name.
    if (!best || name.size() < best_length)
    {
      best = file.clone();
      best_length = name.size();
    }
  }
  return best;
}
}  // namespace

std::optional<Image> ReadDiscPortrait(const DiscIO::Volume& disc, u16 figure_id)
{
  const DiscIO::Partition partition = disc.GetGamePartition();
  const DiscIO::FileSystem* file_system = disc.GetFileSystem(partition);
  if (!file_system)
    return std::nullopt;
  const auto archive = FindArchive(*file_system, figure_id);
  if (!archive)
    return std::nullopt;

  const auto read = [&](u64 offset, u32 size) -> std::optional<std::vector<u8>> {
    std::vector<u8> data(size);
    if (DiscIO::ReadFile(disc, partition, archive.get(), data.data(), size, offset) != size)
      return std::nullopt;
    return data;
  };
  // Everything is little endian.
  const auto get = [](const std::vector<u8>& data, size_t offset) {
    u32 value;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
  };

  const auto header = read(0, IGA_HEADER_SIZE);
  if (!header || std::memcmp(header->data(), "IGA\x1a", 4) != 0 || get(*header, 4) != 4)
    return std::nullopt;
  const u32 count = get(*header, 0xC);
  const u32 names_offset = get(*header, 0x18);
  const u32 names_size = get(*header, 0x1C);
  if (count > IGA_MAX_ENTRIES || names_size > IGA_MAX_NAMES_SIZE || names_size < count * 4)
    return std::nullopt;

  // Name hashes, then {offset, size, compression} for each file.
  const auto table = read(IGA_HEADER_SIZE + count * 4, count * 12);
  const auto names = read(names_offset, names_size);
  if (!table || !names)
    return std::nullopt;

  for (u32 i = 0; i < count; ++i)
  {
    const u32 name_offset = get(*names, i * 4);
    if (name_offset >= names_size)
      return std::nullopt;
    const auto name_start = names->begin() + name_offset;
    std::string name(name_start, std::find(name_start, names->end(), u8(0)));
    Common::ToLower(&name);
    if (!name.contains("_primary.png"))
      continue;

    const u32 offset = get(*table, i * 12);
    const u32 size = get(*table, i * 12 + 4);
    if (get(*table, i * 12 + 8) != IGA_UNCOMPRESSED || size < TEXTURE_BYTES_WITH_ALPHA)
      return std::nullopt;
    const auto texture = read(u64(offset) + size - TEXTURE_BYTES_WITH_ALPHA, TEXTURE_BYTES);
    if (!texture)
      return std::nullopt;

    std::vector<u32> decoded(TEXTURE_SIZE * TEXTURE_SIZE);
    TexDecoder_Decode(reinterpret_cast<u8*>(decoded.data()), texture->data(), TEXTURE_SIZE,
                      TEXTURE_SIZE, TextureFormat::CMPR, nullptr, TLUTFormat::IA8);

    Image image{CROP_RIGHT - CROP_LEFT, CROP_BOTTOM - CROP_TOP, {}};
    image.rgba.resize(size_t(image.width) * image.height * 4);
    for (u32 y = 0; y < image.height; ++y)
    {
      std::memcpy(image.rgba.data() + size_t(y) * image.width * 4,
                  decoded.data() + (CROP_BOTTOM - 1 - y) * TEXTURE_SIZE + CROP_LEFT,
                  image.width * 4);
    }
    for (size_t alpha = 3; alpha < image.rgba.size(); alpha += 4)
      image.rgba[alpha] = 0xFF;
    return image;
  }
  return std::nullopt;
}
}  // namespace SkylanderSelect
