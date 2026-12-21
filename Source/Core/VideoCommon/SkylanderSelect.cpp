// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/SkylanderSelect.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/Buffer.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileSearch.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Image.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Thread.h"

#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
#include "Core/HW/DVD/DVDThread.h"
#include "Core/IOS/USB/Emulated/Skylanders/Skylander.h"
#include "Core/IOS/USB/Emulated/Skylanders/SkylanderFigure.h"
#include "Core/System.h"

#include "DiscIO/Volume.h"

#include "InputCommon/ControlReference/ControlReference.h"

#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/SkylanderDiscPortraits.h"
#include "VideoCommon/TextureConfig.h"

namespace SkylanderSelect
{
namespace
{
using Clock = std::chrono::steady_clock;
using IOS::HLE::USB::Element;

// Time the portal stays empty between two characters, so that the game notices the change.
constexpr auto SWAP_DELAY = std::chrono::milliseconds(500);
constexpr auto REDRAW_INTERVAL = std::chrono::milliseconds(16);
constexpr auto INPUT_GRACE = std::chrono::milliseconds(200);
constexpr int NUM_TABS = NUM_SKYLANDER_ELEMENTS + 1;  // "All", then one per element.

struct Entry
{
  std::string path;
  std::string name;
  std::string file_name;
  Element element = Element::Other;
  bool is_character = true;
  u16 id = 0;
  u16 var = 0;
  u16 money = 0;
  bool on_portal = false;
};

std::mutex s_mutex;
// Protected by s_mutex.
std::vector<Entry> s_entries;
std::string s_current_path;
std::string s_previous_path;
std::optional<Entry> s_pending;
Clock::duration s_pending_delay{};
Clock::time_point s_opened_at;
int s_tab = 0;
int s_selected = 0;
bool s_scroll_to_selected = false;
bool s_resume_on_close = false;

std::atomic<bool> s_open = false;
std::atomic<bool> s_keys_held = false;
std::atomic<Clock::rep> s_grace_until = 0;
std::atomic<bool> s_redraw_queued = false;

// Video thread only.
std::map<std::string, std::unique_ptr<AbstractTexture>> s_portraits;

std::mutex s_disc_mutex;
// By figure ID, empty when the disc has no picture. Protected by s_disc_mutex.
std::map<u16, std::optional<Image>> s_disc_portraits;
std::thread s_disc_loader;
std::atomic<bool> s_disc_loader_done = true;
std::atomic<bool> s_disc_loader_stop = false;

constexpr std::array<const char*, NUM_TABS> TAB_NAMES = {
    "Tous", "Magie", "Feu",  "Air",      "Vie",     "Mort-vivant",
    "Terre", "Eau",  "Tech", "Ténèbres", "Lumière", "Objets"};

constexpr std::array<ImU32, NUM_TABS> ELEMENT_COLORS = {
    IM_COL32(230, 230, 240, 255), IM_COL32(160, 80, 220, 255), IM_COL32(230, 80, 40, 255),
    IM_COL32(110, 195, 235, 255), IM_COL32(80, 180, 70, 255),  IM_COL32(110, 100, 140, 255),
    IM_COL32(170, 115, 60, 255),  IM_COL32(45, 115, 220, 255), IM_COL32(235, 145, 30, 255),
    IM_COL32(70, 60, 95, 255),    IM_COL32(235, 215, 120, 255), IM_COL32(130, 135, 145, 255)};

ImU32 Shade(ImU32 color, float factor, float alpha = 1.0f)
{
  ImVec4 c = ImGui::ColorConvertU32ToFloat4(color);
  c.x = std::min(c.x * factor, 1.0f);
  c.y = std::min(c.y * factor, 1.0f);
  c.z = std::min(c.z * factor, 1.0f);
  c.w = alpha;
  return ImGui::ColorConvertFloat4ToU32(c);
}

IOS::HLE::USB::SkylanderPortal& Portal()
{
  return Core::System::GetInstance().GetSkylanderPortal();
}

const IOS::HLE::USB::SkyData* FindData(u16 id, u16 var)
{
  const auto it = IOS::HLE::USB::list_skylanders.find(std::make_pair(id, var));
  return it == IOS::HLE::USB::list_skylanders.end() ? nullptr : &it->second;
}

bool IsCharacter(u16 id, u16 var)
{
  const auto* data = FindData(id, var);
  return !data || IOS::HLE::USB::NormalizeSkylanderType(data->type) ==
                      IOS::HLE::USB::Type::Skylander;
}

std::optional<Entry> ReadEntry(const std::string& path)
{
  File::IOFile file(path, "rb");
  std::array<u8, IOS::HLE::USB::FIGURE_SIZE> raw{};
  if (!file || !file.ReadBytes(raw.data(), raw.size()))
    return std::nullopt;

  Entry entry;
  entry.path = path;
  SplitPath(path, nullptr, &entry.file_name, nullptr);
  std::tie(entry.id, entry.var) = Portal().CalculateIDs(raw);
  entry.is_character = IsCharacter(entry.id, entry.var);
  entry.name = entry.file_name;
  if (const auto* data = FindData(entry.id, entry.var))
  {
    entry.name = data->name;
    entry.element = data->element;
  }
  if (entry.is_character)
  {
    const IOS::HLE::USB::SkylanderFigure figure(std::move(file));
    const auto data = figure.GetData();
    if (data.normalized_type == IOS::HLE::USB::Type::Skylander)
      entry.money = data.skylander_data.money;
  }
  return entry;
}

std::vector<Entry> ScanCollection()
{
  std::string directory = Config::Get(Config::MAIN_SKYLANDERS_PATH);
  if (directory.empty())
    directory = File::GetUserPath(D_USER_IDX) + "Skylanders";

  static constexpr std::array<std::string_view, 4> extensions = {".sky", ".bin", ".dmp", ".dump"};
  std::vector<Entry> entries;
  for (const std::string& path : Common::DoFileSearch(directory, extensions))
  {
    if (auto entry = ReadEntry(path))
      entries.push_back(std::move(*entry));
  }

  const auto placed = Portal().GetPlacedFigures();
  for (Entry& entry : entries)
  {
    entry.on_portal = std::ranges::any_of(
        placed, [&](const auto& f) { return f.id == entry.id && f.var == entry.var; });
  }

  // Characters by element, items last.
  std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) {
    return std::tie(b.is_character, a.element, a.name) < std::tie(a.is_character, b.element, b.name);
  });
  return entries;
}

int TabOf(const Entry& entry)
{
  return entry.is_character ? static_cast<int>(entry.element) : NUM_TABS - 1;
}

void PlaceFigure(const Entry& entry)
{
  File::IOFile file(entry.path, "r+b");
  if (!file || file.GetSize() < IOS::HLE::USB::FIGURE_SIZE)
  {
    OSD::AddMessage(fmt::format("Impossible d'ouvrir {}", entry.file_name), OSD::Duration::NORMAL,
                    OSD::Color::RED);
    return;
  }
  const u8 slot = Portal().LoadSkylander(
      std::make_unique<IOS::HLE::USB::SkylanderFigure>(std::move(file)));
  if (slot == 0xFF)
  {
    OSD::AddMessage("Le portail est plein", OSD::Duration::NORMAL, OSD::Color::RED);
    return;
  }
  NOTICE_LOG_FMT(IOS_USB, "SkylanderSelect: placed {} in slot {}", entry.name, slot);
  OSD::AddMessage(entry.name, OSD::Duration::SHORT, OSD::Color::CYAN);
}

// s_mutex must be held.
void ChooseLocked(const Entry& entry)
{
  const auto placed = Portal().GetPlacedFigures();

  if (!entry.is_character)
  {
    // Items stay next to the character: choosing one again takes it off.
    bool removed = false;
    for (const auto& f : placed)
    {
      if (f.id == entry.id && f.var == entry.var)
        removed |= Portal().RemoveSkylander(f.slot);
    }
    if (removed)
      OSD::AddMessage(fmt::format("{} retiré", entry.name));
    else
      PlaceFigure(entry);
    return;
  }

  const bool already_placed =
      !s_pending && s_current_path == entry.path &&
      std::ranges::any_of(placed,
                          [&](const auto& f) { return f.id == entry.id && f.var == entry.var; });
  if (already_placed)
    return;

  bool removed = false;
  for (const auto& f : placed)
  {
    if (IsCharacter(f.id, f.var))
      removed |= Portal().RemoveSkylander(f.slot);
  }

  if (s_current_path != entry.path)
    s_previous_path = std::exchange(s_current_path, entry.path);

  // Keep the remaining delay when a swap is already under way.
  if (removed)
    s_pending_delay = SWAP_DELAY;
  else if (!s_pending)
    s_pending_delay = {};
  s_pending = entry;
}

// Host thread.
void Close(Core::System& system)
{
  bool resume;
  {
    std::lock_guard lock(s_mutex);
    if (!s_open)
      return;
    s_grace_until = (Clock::now() + INPUT_GRACE).time_since_epoch().count();
    s_keys_held = true;
    s_open = false;
    resume = std::exchange(s_resume_on_close, false);
  }
  if (resume && Core::GetState(system) == Core::State::Paused)
    Core::SetState(system, Core::State::Running);
}

void LoadDiscPortraits(Core::System& system, std::vector<u16> ids);

// Host thread.
void Open(Core::System& system)
{
  if (!Config::Get(Config::MAIN_EMULATE_SKYLANDER_PORTAL))
  {
    OSD::AddMessage("Active d'abord le portail Skylanders émulé", OSD::Duration::NORMAL);
    return;
  }
  const Core::State state = Core::GetState(system);
  if (state != Core::State::Running && state != Core::State::Paused)
    return;

  auto entries = ScanCollection();
  if (entries.empty())
  {
    OSD::AddMessage("Aucune figurine dans la collection", OSD::Duration::NORMAL);
    return;
  }

  const bool pause = state == Core::State::Running;
  std::vector<u16> ids;
  for (const Entry& entry : entries)
  {
    if (entry.is_character)
      ids.push_back(entry.id);
  }
  {
    std::lock_guard lock(s_mutex);
    s_entries = std::move(entries);
    s_tab = 0;
    const auto current = std::ranges::find(s_entries, s_current_path, &Entry::path);
    s_selected = current == s_entries.end() ? 0 : int(current - s_entries.begin());
    s_scroll_to_selected = true;
    s_opened_at = Clock::now();
    s_resume_on_close = pause;
    s_redraw_queued = false;
    s_open = true;
  }
  if (pause)
    Core::SetState(system, Core::State::Paused);

  LoadDiscPortraits(system, std::move(ids));
}

// Called from Draw with s_mutex held.
void ChooseFromDraw(const Entry& entry)
{
  Core::QueueHostJob([entry](Core::System& system) {
    if (!s_open)
      return;
    {
      std::lock_guard lock(s_mutex);
      ChooseLocked(entry);
    }
    Close(system);
  });
}

// Host thread. The disc is read in the background: the portraits appear when they are ready.
void LoadDiscPortraits(Core::System& system, std::vector<u16> ids)
{
  if (s_disc_loader.joinable())
  {
    if (!s_disc_loader_done)
      return;
    s_disc_loader.join();
  }
  {
    std::lock_guard lock(s_disc_mutex);
    std::erase_if(ids, [](u16 id) { return s_disc_portraits.contains(id); });
  }
  if (ids.empty())
    return;

  std::shared_ptr<DiscIO::Volume> disc;
  {
    const Core::CPUThreadGuard guard(system);
    disc = system.GetDVDThread().CopyDisc();
  }
  if (!disc)
    return;

  s_disc_loader_done = false;
  s_disc_loader_stop = false;
  s_disc_loader = std::thread([disc = std::move(disc), ids = std::move(ids)] {
    Common::SetCurrentThreadName("Skylander portraits");
    for (const u16 id : ids)
    {
      if (s_disc_loader_stop)
        break;
      auto image = ReadDiscPortrait(*disc, id);
      std::lock_guard lock(s_disc_mutex);
      s_disc_portraits[id] = std::move(image);
    }
    s_disc_loader_done = true;
  });
}

std::unique_ptr<AbstractTexture> CreatePortraitTexture(Image image)
{
  // Portraits are drawn much smaller than they are, so they need mipmaps.
  u32 levels = 1;
  while (levels < 4 && (image.width >> levels) >= 16 && (image.height >> levels) >= 16)
    ++levels;
  const TextureConfig config(image.width, image.height, levels, 1, 1, AbstractTextureFormat::RGBA8,
                             0, AbstractTextureType::Texture_2DArray);
  auto texture = g_gfx->CreateTexture(config, "Skylander portrait");
  if (!texture)
    return nullptr;

  for (u32 level = 0; level < levels; ++level)
  {
    texture->Load(level, image.width, image.height, image.width, image.rgba.data(),
                  image.rgba.size());
    Image half{image.width / 2, image.height / 2, {}};
    half.rgba.resize(size_t(half.width) * half.height * 4);
    const size_t row = size_t(image.width) * 4;
    for (u32 y = 0; y < half.height; ++y)
    {
      for (u32 x = 0; x < half.width * 4; ++x)
      {
        const u8* source = image.rgba.data() + y * 2 * row + (x / 4) * 8 + x % 4;
        half.rgba[size_t(y) * half.width * 4 + x] =
            u8((source[0] + source[4] + source[row] + source[row + 4]) / 4);
      }
    }
    image = std::move(half);
  }
  return texture;
}

std::optional<Image> ReadPNGPortrait(const std::string& name)
{
  std::string png;
  if (!File::ReadFileToString(File::GetUserPath(D_LOAD_IDX) + "SkylanderPortraits/" + name + ".png",
                              png))
  {
    return std::nullopt;
  }
  Common::UniqueBuffer<u8> pixels;
  Image image;
  if (!Common::LoadPNG(std::span(reinterpret_cast<const u8*>(png.data()), png.size()), &pixels,
                       &image.width, &image.height))
  {
    return std::nullopt;
  }
  image.rgba.assign(pixels.data(), pixels.data() + pixels.size());
  return image;
}

// A picture chosen by the user wins over the one of the disc.
AbstractTexture* GetPortrait(const Entry& entry)
{
  const auto [it, inserted] = s_portraits.try_emplace(entry.name);
  if (inserted)
  {
    if (auto image = ReadPNGPortrait(entry.name))
      it->second = CreatePortraitTexture(std::move(*image));
  }
  if (!it->second && entry.is_character)
  {
    std::lock_guard lock(s_disc_mutex);
    const auto disc_image = s_disc_portraits.find(entry.id);
    if (disc_image != s_disc_portraits.end() && disc_image->second)
    {
      // Other variants can share the same picture, so it is kept.
      it->second = CreatePortraitTexture(*disc_image->second);
    }
  }
  return it->second.get();
}

void UseLinearFilter(const ImDrawList*, const ImDrawCmd*)
{
  g_gfx->SetSamplerState(0, RenderState::GetLinearSamplerState());
}

void UsePointFilter(const ImDrawList*, const ImDrawCmd*)
{
  g_gfx->SetSamplerState(0, RenderState::GetPointSamplerState());
}

void DrawTextCentered(ImDrawList* list, float size, ImVec2 center, ImU32 color,
                      const std::string& text, float max_width)
{
  ImFont* font = ImGui::GetFont();
  ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
  if (extent.x > max_width)
  {
    size *= max_width / extent.x;
    extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
  }
  const ImVec2 pos(std::floor(center.x - extent.x / 2), std::floor(center.y - extent.y / 2));
  const float shadow = std::max(1.0f, size / 16);
  list->AddText(font, size, ImVec2(pos.x + shadow, pos.y + shadow), IM_COL32(0, 0, 0, 200),
                text.c_str());
  list->AddText(font, size, pos, color, text.c_str());
}

void DrawCard(ImDrawList* list, ImVec2 min, ImVec2 max, const Entry& entry, bool selected,
              float scale)
{
  const ImU32 color = ELEMENT_COLORS[TabOf(entry)];
  if (selected)
  {
    const float grow = 5 * scale;
    min = ImVec2(min.x - grow, min.y - grow);
    max = ImVec2(max.x + grow, max.y + grow);
  }
  const float width = max.x - min.x;
  // "Spyro (Legendary)" is shown as two lines.
  std::string name = entry.name;
  std::string variant;
  if (const size_t pos = name.find(" ("); pos != std::string::npos && name.ends_with(')'))
  {
    variant = name.substr(pos + 2, name.size() - pos - 3);
    name.resize(pos);
  }
  const float strip = (max.y - min.y) * (variant.empty() ? 0.24f : 0.36f);
  const ImVec2 center((min.x + max.x) / 2, (min.y + max.y - strip) / 2);

  list->AddRectFilledMultiColor(min, max, Shade(color, 1.25f), Shade(color, 0.9f),
                                Shade(color, 0.35f), Shade(color, 0.5f));

  if (AbstractTexture* portrait = GetPortrait(entry))
  {
    // Fill the card, cropping what sticks out.
    const float height = max.y - strip - min.y;
    const float ratio = std::max(width / portrait->GetWidth(), height / portrait->GetHeight());
    const ImVec2 uv(width / (portrait->GetWidth() * ratio) / 2,
                    height / (portrait->GetHeight() * ratio) / 2);
    list->AddCallback(UseLinearFilter, nullptr);
    list->AddImage(*portrait, min, ImVec2(max.x, max.y - strip), ImVec2(0.5f - uv.x, 0.5f - uv.y),
                   ImVec2(0.5f + uv.x, 0.5f + uv.y));
    list->AddCallback(UsePointFilter, nullptr);
    list->AddRectFilled(ImVec2(min.x, max.y - strip - 3 * scale), ImVec2(max.x, max.y - strip),
                        color);
  }
  else
  {
    DrawTextCentered(list, width * 0.5f, center, IM_COL32(255, 255, 255, 215),
                     entry.name.substr(0, 1), width);
  }

  list->AddRectFilled(ImVec2(min.x, max.y - strip), max, IM_COL32(12, 12, 20, 225));
  const float name_size = (max.y - min.y) * 0.145f;
  const float name_y = variant.empty() ? max.y - strip / 2 : max.y - strip * 0.68f;
  DrawTextCentered(list, name_size, ImVec2(center.x, name_y), IM_COL32(255, 255, 255, 255), name,
                   width - 8 * scale);
  if (!variant.empty())
  {
    DrawTextCentered(list, name_size * 0.8f, ImVec2(center.x, max.y - strip * 0.26f),
                     IM_COL32(255, 220, 110, 255), variant, width - 8 * scale);
  }

  if (entry.on_portal)
  {
    const float height = 20 * scale;
    list->AddRectFilled(min, ImVec2(max.x, min.y + height), IM_COL32(20, 200, 190, 235));
    DrawTextCentered(list, height * 0.7f, ImVec2(center.x, min.y + height / 2),
                     IM_COL32(255, 255, 255, 255), "SUR LE PORTAIL", width - 6 * scale);
  }

  if (selected)
  {
    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 6.0f);
    list->AddRect(min, max, IM_COL32(255, 200 + int(55 * pulse), int(120 * pulse), 255), 0.0f, 0,
                  4 * scale);
  }
  else
  {
    list->AddRect(min, max, IM_COL32(0, 0, 0, 160), 0.0f, 0, 1.5f * scale);
  }
}
}  // namespace

void RequestToggle()
{
  Core::QueueHostJob([](Core::System& system) {
    if (s_open)
      Close(system);
    else
      Open(system);
  });
}

void RequestPrevious()
{
  Core::QueueHostJob([](Core::System& system) {
    if (s_open || Core::GetState(system) != Core::State::Running ||
        !Config::Get(Config::MAIN_EMULATE_SKYLANDER_PORTAL))
    {
      return;
    }
    std::lock_guard lock(s_mutex);
    if (s_previous_path.empty())
    {
      OSD::AddMessage("Pas encore de perso précédent");
      return;
    }
    if (const auto entry = ReadEntry(s_previous_path))
      ChooseLocked(*entry);
  });
}

bool CloseIfOpen()
{
  if (!s_open)
    return false;
  Core::QueueHostJob([](Core::System& system) { Close(system); });
  return true;
}

void Tick()
{
  static Clock::time_point last_tick = Clock::now();
  static Clock::time_point last_redraw = last_tick;
  const auto now = Clock::now();
  const auto elapsed = now - std::exchange(last_tick, now);

  const Core::State state = Core::GetState(Core::System::GetInstance());
  if (state != Core::State::Running && state != Core::State::Paused)
  {
    s_open = false;
    std::lock_guard lock(s_mutex);
    s_pending.reset();
    s_resume_on_close = false;
    return;
  }

  if (state == Core::State::Running)
  {
    std::lock_guard lock(s_mutex);
    if (s_pending)
    {
      s_pending_delay -= std::min<Clock::duration>(elapsed, std::chrono::milliseconds(50));
      if (s_pending_delay <= Clock::duration::zero())
      {
        PlaceFigure(*s_pending);
        s_pending.reset();
      }
    }
    return;
  }

  // Paused: the game no longer produces frames, so ask the video thread for them.
  if (s_open && now - last_redraw >= REDRAW_INTERVAL && !s_redraw_queued.exchange(true))
  {
    last_redraw = now;
    // The CPU thread owns the graphics context in single core mode and is the only producer of
    // video requests in dual core mode, so the request has to come from there, even when paused.
    Core::QueueHostJob([](Core::System& system) {
      if (!s_open || Core::GetState(system) != Core::State::Paused)
      {
        s_redraw_queued = false;
        return;
      }
      system.GetCPU().AddCPUThreadJob([] {
        // The gate is only updated once per field: close it now, or the key used to choose would
        // reach the game in the first instants after resuming.
        ControlReference::SetInputGate(false);
        AsyncRequests::GetInstance()->PushEvent([] {
          g_presenter->Present();
          s_redraw_queued = false;
        });
      });
    });
  }
}

bool BlocksGameInput()
{
  if (s_open)
    return true;
  return s_keys_held || Clock::now().time_since_epoch().count() < s_grace_until;
}

void ReleaseTextures()
{
  // The next game can have other pictures.
  s_disc_loader_stop = true;
  if (s_disc_loader.joinable())
    s_disc_loader.join();
  s_disc_portraits.clear();
  s_portraits.clear();
}

void Draw(float scale)
{
  const ImGuiIO& io = ImGui::GetIO();
  if (!s_open)
  {
    if (s_keys_held)
    {
      s_keys_held = io.MouseDown[0] || io.MouseDown[1] || ImGui::IsKeyDown(ImGuiKey_Enter) ||
                    ImGui::IsKeyDown(ImGuiKey_KeypadEnter) || ImGui::IsKeyDown(ImGuiKey_Escape);
    }
    return;
  }

  std::lock_guard lock(s_mutex);

  // Scale with the window so the grid looks the same at every size.
  const ImVec2 screen = io.DisplaySize;
  scale = std::max(0.5f, std::min(screen.x / 1280, screen.y / 720));
  const float margin = 32 * scale;

  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(screen);
  ImGui::SetNextWindowFocus();
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  constexpr ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav;
  ImGui::Begin("##SkylanderSelect", nullptr, flags);
  ImDrawList* list = ImGui::GetWindowDrawList();

  const float age = std::chrono::duration<float>(Clock::now() - s_opened_at).count();
  const float fade = std::clamp(age / 0.12f, 0.0f, 1.0f);
  list->AddRectFilledMultiColor(ImVec2(0, 0), screen, IM_COL32(10, 14, 40, int(215 * fade)),
                                IM_COL32(10, 14, 40, int(215 * fade)),
                                IM_COL32(30, 10, 50, int(240 * fade)),
                                IM_COL32(30, 10, 50, int(240 * fade)));

  // Title
  const ImVec2 title_max(screen.x * 0.5f, 64 * scale);
  list->AddQuadFilled(ImVec2(0, 14 * scale), ImVec2(title_max.x, 14 * scale),
                      ImVec2(title_max.x - 30 * scale, title_max.y), ImVec2(0, title_max.y),
                      IM_COL32(20, 170, 180, 255));
  list->AddText(ImGui::GetFont(), 32 * scale, ImVec2(margin, 21 * scale),
                IM_COL32(255, 255, 255, 255), "CHOISIS TON SKYLANDER");

  // Tabs, only for the elements in the collection.
  float x = margin;
  const float tab_y = 78 * scale;
  const float tab_height = 30 * scale;
  std::vector<int> tabs = {0};
  for (int tab = 1; tab < NUM_TABS; ++tab)
  {
    if (std::ranges::any_of(s_entries, [tab](const Entry& e) { return TabOf(e) == tab; }))
      tabs.push_back(tab);
  }
  int new_tab = s_tab;
  for (const int tab : tabs)
  {
    const float size = 17 * scale;
    const float width =
        ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, TAB_NAMES[tab]).x + 26 * scale;
    ImGui::SetCursorScreenPos(ImVec2(x, tab_y));
    ImGui::PushID(tab);
    if (ImGui::InvisibleButton("tab", ImVec2(width, tab_height)))
      new_tab = tab;
    const bool lit = tab == s_tab || ImGui::IsItemHovered();
    ImGui::PopID();
    list->AddRectFilled(ImVec2(x, tab_y), ImVec2(x + width, tab_y + tab_height),
                        Shade(ELEMENT_COLORS[tab], lit ? 0.85f : 0.35f), 5 * scale);
    if (tab == s_tab)
    {
      list->AddRect(ImVec2(x, tab_y), ImVec2(x + width, tab_y + tab_height),
                    IM_COL32(255, 230, 90, 255), 5 * scale, 0, 2.5f * scale);
    }
    DrawTextCentered(list, size, ImVec2(x + width / 2, tab_y + tab_height / 2),
                     IM_COL32(255, 255, 255, 255), TAB_NAMES[tab], width);
    x += width + 8 * scale;
  }
  const auto tab_it = std::ranges::find(tabs, s_tab);
  const int tab_index = tab_it == tabs.end() ? 0 : int(tab_it - tabs.begin());
  if (ImGui::IsKeyPressed(ImGuiKey_PageDown))
    new_tab = tabs[(tab_index + 1) % tabs.size()];
  if (ImGui::IsKeyPressed(ImGuiKey_PageUp))
    new_tab = tabs[(tab_index + tabs.size() - 1) % tabs.size()];
  if (new_tab != s_tab)
  {
    s_tab = new_tab;
    s_selected = 0;
    s_scroll_to_selected = true;
  }

  std::vector<const Entry*> shown;
  for (const Entry& entry : s_entries)
  {
    if (s_tab == 0 || TabOf(entry) == s_tab)
      shown.push_back(&entry);
  }
  const int count = int(shown.size());
  s_selected = std::clamp(s_selected, 0, std::max(count - 1, 0));

  // Grid: the largest cards that all fit, down to a minimum size after which it scrolls.
  const float footer_height = 92 * scale;
  const float gap = 12 * scale;
  const ImVec2 area_min(margin, tab_y + tab_height + 10 * scale);
  const ImVec2 area(screen.x - 2 * margin, screen.y - footer_height - area_min.y - 8 * scale);
  int columns = 1;
  float card = 0;
  for (int c = 1; c <= std::max(count, 1); ++c)
  {
    const int rows = (count + c - 1) / c;
    const float fit = std::min((area.x - gap * (c + 1)) / c, (area.y - gap * (rows + 1)) / rows);
    if (fit > card)
    {
      card = fit;
      columns = c;
    }
  }
  card = std::min(card, 190 * scale);
  if (card < 92 * scale)
  {
    card = 92 * scale;
    columns = std::max(1, int((area.x - gap) / (card + gap)));
  }

  if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
    ++s_selected;
  if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
    --s_selected;
  if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
    s_selected += columns;
  if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
    s_selected -= columns;
  if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow) ||
      ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow))
  {
    s_scroll_to_selected = true;
  }
  s_selected = std::clamp(s_selected, 0, std::max(count - 1, 0));

  // Ignore the first instants, in case a button was already held when opening.
  const bool accepts_input = age > 0.15f;
  const Entry* chosen = nullptr;

  ImGui::SetCursorScreenPos(area_min);
  ImGui::BeginChild("grid", area, ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav);
  ImDrawList* grid_list = ImGui::GetWindowDrawList();
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float left = origin.x + (area.x - (columns * (card + gap) - gap)) / 2;
  const bool mouse_moved = io.MouseDelta.x != 0 || io.MouseDelta.y != 0;
  for (int i = 0; i < count; ++i)
  {
    const ImVec2 min(left + (i % columns) * (card + gap), origin.y + gap + (i / columns) * (card + gap));
    ImGui::SetCursorScreenPos(min);
    ImGui::PushID(i);
    if (ImGui::InvisibleButton("card", ImVec2(card, card)) && accepts_input)
      chosen = shown[i];
    if (ImGui::IsItemHovered() && mouse_moved)
      s_selected = i;
    if (i == s_selected && s_scroll_to_selected)
      ImGui::SetScrollHereY();
    ImGui::PopID();
    if (i != s_selected)
      DrawCard(grid_list, min, ImVec2(min.x + card, min.y + card), *shown[i], false, scale);
  }
  s_scroll_to_selected = false;
  if (count > 0)
  {
    const ImVec2 min(left + (s_selected % columns) * (card + gap),
                     origin.y + gap + (s_selected / columns) * (card + gap));
    DrawCard(grid_list, min, ImVec2(min.x + card, min.y + card), *shown[s_selected], true, scale);
  }
  ImGui::EndChild();

  // Footer: the highlighted character.
  if (count > 0)
  {
    const Entry& entry = *shown[s_selected];
    const ImU32 color = ELEMENT_COLORS[TabOf(entry)];
    const float y = screen.y - footer_height;
    list->AddRectFilledMultiColor(ImVec2(0, y), screen, Shade(color, 0.9f), IM_COL32(10, 10, 20, 235),
                                  IM_COL32(10, 10, 20, 235), Shade(color, 0.45f));
    list->AddText(ImGui::GetFont(), 42 * scale, ImVec2(margin, y + 8 * scale),
                  IM_COL32(255, 255, 255, 255), entry.name.c_str());
    const std::string details =
        entry.is_character ? fmt::format("{}   -   {} or", TAB_NAMES[TabOf(entry)], entry.money) :
        entry.on_portal    ? "Objet   -   clique pour le retirer" :
                             "Objet   -   se pose à côté du perso";
    list->AddText(ImGui::GetFont(), 20 * scale, ImVec2(margin, y + 57 * scale),
                  IM_COL32(225, 230, 240, 255), details.c_str());

    const char* help = "Clic / Entrée : poser     Échap : fermer";
    const ImVec2 size = ImGui::GetFont()->CalcTextSizeA(17 * scale, FLT_MAX, 0.0f, help);
    list->AddText(ImGui::GetFont(), 17 * scale, ImVec2(screen.x - margin - size.x, y + 60 * scale),
                  IM_COL32(200, 205, 220, 255), help);

    if (accepts_input && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                          ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
    {
      chosen = &entry;
    }
  }

  if (chosen)
    ChooseFromDraw(*chosen);

  ImGui::End();
  ImGui::PopStyleVar(3);
}
}  // namespace SkylanderSelect
