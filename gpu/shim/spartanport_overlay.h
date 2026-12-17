// SPDX-License-Identifier: GPL-2.0-or-later
// spartanport: in-game settings menu (Dear ImGui), drawn by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or R3+L2 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in spartanport_settings.h.

#pragma once

#include <string>
#include <vector>
#include "common/types.h"
#include "spartanport_png.h"
#include "video_core/renderer_vulkan/vk_common.h"

union SDL_Event;
struct SDL_Window;

namespace Vulkan {
class Instance;
}

namespace SpartanOverlay {

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);
/// Before Init: keep only guest-required dialogs; the host owns menu UI.
bool UseHostMenu();
#ifdef GOW3_EMBEDDED_HOST
int ToggleHostExitMenu();
int HostExitMenuState();
void HostExitAttemptFinished(bool terminal);
/// The deferral has lasted long enough to offer leaving the unfinished save behind.
bool HostExitDiscardOffered();
/// The player accepted that offer.
bool HostExitDiscardRequested();
#endif
#ifdef GOW3_EMBEDDED_HOST
/// After all GPU submissions and dialog producers stop; before Vulkan device destruction.
void ShutdownQuiescent();
#endif

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Start-up loading screen (pipeline cache warm-up): `total` 0 shows no count.
void SetLoading(bool active, u32 done, u32 total);
void SetLoadingLabel(const std::string& label);
#ifdef GOW3_EMBEDDED_HOST
/// The same screen from the renderer's creation until the game's first picture, so the player never
/// looks at a black window. Cleared by the first presented game frame.
void SetStarting(bool active);
// The wide picture of the player's own copy, behind the opening screen. False when it is not a PNG.
bool SetLoadingArt(const unsigned char* data, size_t size);
bool Starting();
/// One of three texts by the host's language (SPARTAN_HOST_LANG: pt, es, anything else English).
const char* HostText(const char* pt, const char* es, const char* en);
/// While set, B on the loading screen asks to skip what is being prepared (the hint names it).
void SetLoadingSkippable(bool skippable);
bool LoadingSkipRequested();
#endif
/// Background cache warm-up: a small corner note while the game runs; `total` 0 hides it.
void SetBackgroundLoading(u32 done, u32 total);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();

/// Any thread: a short message in the lower right corner (a saved screenshot).
void ShowNotice(const std::string& text, int milliseconds = 3000);

/// Any thread (R3 + L1 + R1, F9): the next engine frame rate (60, 100, 120, 144, 180, 240), said on screen.
void CycleEngineFps();

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);

/// The menu is open or a text entry is shown: the game's input is held neutral.
bool CapturesInput();

/// Window thread: the game's text dialog (sceImeDialog). Shown as a box on screen until
/// `active` is false; typing goes to the window (sdl_window), the box only displays it.
void SetTextEntry(bool active, const std::string& prompt, const std::string& text);

/// The game's save list: shown until the player chooses (arrows/D-pad, Enter/Cross) or
/// cancels (Esc/Circle). `pictures`: one per item (empty = none), drawn beside its text.
/// PollChoice: -1 while open, -2 cancelled, else the chosen index.
void BeginChoice(const std::string& title, const std::vector<std::string>& items,
                 std::vector<SpartanPng::Image> pictures, int focus);
int PollChoice();

} // namespace SpartanOverlay
