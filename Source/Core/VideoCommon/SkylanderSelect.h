// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// In-game character select screen for the emulated Skylanders portal.
//
// Threads:
//  - Tick / RequestToggle / RequestPrevious: hotkey thread.
//  - Draw: video thread, between ImGui::NewFrame and ImGui::Render.
//  - BlocksGameInput: any thread.
namespace SkylanderSelect
{
void RequestToggle();
void RequestPrevious();

// Closes the screen. Returns false if it was not open.
bool CloseIfOpen();

// Performs pending figure swaps and keeps the screen animated while the game is paused.
void Tick();

void Draw(float scale);

// Frees the portrait textures. Must be called while the graphics backend is alive.
void ReleaseTextures();

// True while the screen is open, and just after it closes until the keys used are released.
bool BlocksGameInput();
}  // namespace SkylanderSelect
