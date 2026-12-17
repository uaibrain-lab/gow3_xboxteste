// SPDX-License-Identifier: GPL-2.0-or-later
#include "spartanport_env.h"
#include "spartanport_overlay.h"
#ifdef GOW3_UWP
#include "../../xbox/graphics/overlay.h"
#endif

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef GOW3_EMBEDDED_HOST
#include <filesystem>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <mutex>
#include <vector>

#include <SDL3/SDL.h>
#include "spartanport_settings.h"
#include "spartanport_orbs.h"
#include "spartanport_actors.h"
#include "spartanport_graphics.h"
#include "spartanport_perf_stats.h"
#include "../../src/actor_hook.h"

extern SpartanActorSlot spartanport_actor_slots[2];
extern "C" void runtime_restart(void); // src/probe.c: starts run.py again, ends this process
#include "common/elf_info.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture (save pictures)
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderdoc.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global spartanport_font_ttf\n"
    "spartanport_font_ttf:\n"
    ".incbin \"" SPARTAN_FONT_PATH "\"\n"
    ".global spartanport_font_ttf_end\n"
    "spartanport_font_ttf_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden spartanport_font_ttf\n"
    ".global spartanport_font_ttf\n"
    "spartanport_font_ttf:\n"
    ".incbin \"" SPARTAN_FONT_PATH "\"\n"
    ".hidden spartanport_font_ttf_end\n"
    ".global spartanport_font_ttf_end\n"
    "spartanport_font_ttf_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char spartanport_font_ttf[];
extern "C" const unsigned char spartanport_font_ttf_end[];

namespace SpartanOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
std::atomic<bool> initialized{false};
ImGuiContext* overlay_context=nullptr;
// The host may own a different ImGui context. Motor callers serialize with
// imgui_mutex; the host must relinquish ImGui rendering during the session.
struct ScopedOverlayContext {
    ImGuiContext* previous;
    explicit ScopedOverlayContext(ImGuiContext* target,
                                  ImGuiContext* prior=ImGui::GetCurrentContext()) : previous(prior) {
        ImGui::SetCurrentContext(target);
    }
    ~ScopedOverlayContext() { ImGui::SetCurrentContext(previous); }
    ScopedOverlayContext(const ScopedOverlayContext&)=delete;
    ScopedOverlayContext& operator=(const ScopedOverlayContext&)=delete;
};
std::atomic<bool> menu_open{false};
// Set before the renderer is initialized; the host owns all launcher UI.
std::atomic<bool> host_owns_menu{false};
#ifdef GOW3_EMBEDDED_HOST
// 0 closed, 1 confirmation, 2 accepted (capture persists until teardown).
// 0 closed, 1 confirmation, 2 irrevocable/attempt, 3 deferred (nonmodal).
std::atomic<int> host_exit_menu{0};
bool host_exit_drawn=false; // protected by imgui_mutex
// A save normally finishes within a second or two. When the game never closes
// it, the player may leave it behind: the last committed save is untouched.
constexpr s64 HostExitDiscardAfterMs=10000;
std::atomic<s64> host_exit_deferred_at{0}; // steady clock ms, 0 = not deferred
std::atomic<bool> host_exit_discard{false};
s64 HostExitNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif
bool r3_down = false, l2_down = false;
std::atomic<bool> loading{false};
std::string loading_label;
std::atomic<u32> loading_done{0}, loading_total{0};
#ifdef GOW3_EMBEDDED_HOST
std::atomic<bool> starting{false};
std::atomic<int> loading_skip{0}; // 0 not offered, 1 offered, 2 asked for
// SetLoadingArt's picture: pixels until the present thread makes them a texture (imgui_mutex). Art: it is
// on the GPU, or waiting to be, so frames are still drawn until it has been freed.
SpartanPng::Image art_picture;
ImTextureData* art_texture = nullptr;
std::atomic<bool> art_held{false};
#endif
std::atomic<u32> background_done{0}, background_total{0};
// A short message in a corner (saved screenshot), shown until notice_until.
std::mutex notice_mutex;
std::string notice_text;
std::atomic<s64> notice_until{0}; // steady_clock milliseconds
bool dirty = false; // settings changed while open: saved on close
int requested_tab = -1; // switch on the next frame (L1/R1, Q/E, menu opened)
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
std::atomic<bool> text_entry_active{false};
std::string text_entry_prompt, text_entry_text;
// The game's save list (sceSaveDataDialog): a choice made with the arrows/D-pad.
std::atomic<bool> choice_active{false};
std::string choice_title;
std::vector<std::string> choice_items;
int choice_index = 0;
std::atomic<int> choice_result{-1}; // -1 open, -2 cancelled, else the chosen index
// Save pictures: decoded by BeginChoice, made textures on the present thread (null = none).
// Closed lists' textures wait in choice_retired until the backend has destroyed them.
std::vector<SpartanPng::Image> choice_pictures;
std::vector<ImTextureData*> choice_textures, choice_retired;
std::atomic<bool> choice_retiring{false};
float base_scale = 1.0f;

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f;

void SetOpen(bool value) {
    if (value && host_owns_menu.load(std::memory_order_acquire)) return;
    if (menu_open.exchange(value) == value) {
        return;
    }
#ifndef GOW3_UWP // the Xbox has no mouse pointer to draw
    ImGui::GetIO().MouseDrawCursor = value;
#endif
    if (value) {
        requested_tab = SpartanSettings::Get().menu_tab;
    }
    if (!value && dirty) {
        dirty = false;
        SpartanSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_Q: return ImGuiKey_Q;
    case SDLK_E: return ImGuiKey_E;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = ImGui::Checkbox(label, &v);
    Store(value, v, changed);
}

// A combo over `count` labels storing an index or a value from `values`.
void Choice(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
            int count) {
    int current = 0;
    for (int i = 0; i < count; ++i) {
        if ((values ? values[i] : i) == target.load()) current = i;
    }
    if (ImGui::Combo(label, &current, labels, count)) {
        Store(target, values ? values[current] : current, true);
    }
}

// Controller button names in the help text follow SPARTAN_GLYPHS (run.py sets xbox or nintendo when
// the glyph feature is on); unset is PlayStation. Read once: the environment is fixed for a run.
static const char* PadText(const char* playstation, const char* xbox, const char* nintendo) {
    static const char* style = SpartanEnvCopy("SPARTAN_GLYPHS");
    if (!style) return playstation;
    return !std::strcmp(style, "xbox") ? xbox : !std::strcmp(style, "nintendo") ? nintendo : playstation;
}

// Settings that only take effect when the game starts: the PC restarts it, the Xbox app cannot restart itself.
#ifdef GOW3_UWP
constexpr const char* RestartNote = "applied at the next start";
#else
constexpr const char* RestartNote = "applied on restart";
#endif
std::string RestartSection(const char* name) {
    return std::string(name) + " (" + RestartNote + ")";
}

// The note for the item under the mouse or the gamepad/keyboard focus, shown in the footer.
const char* footer_help = nullptr;

void Help(const char* text) {
    if (text && (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())) {
        footer_help = text;
    }
}

// Two-column rows: the name on the left, the control on the right.
bool BeginRows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp)) {
        return false;
    }
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.52f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.48f);
    return true;
}

void Row(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushID(label);
}

void CheckRow(const char* label, std::atomic<bool>& value, const char* help = nullptr) {
    Row(label);
    Checkbox("##value", value);
    Help(help);
    ImGui::PopID();
}

void ChoiceRow(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
               int count, const char* help = nullptr) {
    Row(label);
    Choice("##value", target, labels, values, count);
    Help(help);
    ImGui::PopID();
}

// A 0.1x to 100x multiplier with a 1x button.
void MultiplierRow(const char* label, std::atomic<float>& value, const char* help) {
    Row(label);
    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::SetNextItemWidth(-(ImGui::CalcTextSize("1x").x + style.FramePadding.x * 2 + style.ItemSpacing.x));
    float v = value;
    if (ImGui::SliderFloat("##value", &v, 0.1f, 100.0f, "%.2fx",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp)) {
        value = SpartanOrbs::ClampMultiplier(v);
        dirty = true;
    }
    Help(help);
    ImGui::SameLine();
    if (ImGui::SmallButton("1x")) {
        value = 1.0f;
        dirty = true;
    }
    Help(help);
    ImGui::PopID();
}

void InfoRow(const char* label, const char* text) {
    Row(label);
    ImGui::TextDisabled("%s", text);
    ImGui::PopID();
}

void SliderRow(const char* label, std::atomic<int>& value, int lo, int hi, const char* format, const char* help) {
    Row(label);
    int v = value;
    if (ImGui::SliderInt("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, std::clamp(v, lo, hi), true);
    }
    Help(help);
    ImGui::PopID();
}

const char* UpscalerLabel(int upscaler) {
    switch (upscaler) {
    case SpartanSettings::UpscalerFsr3: return "FSR 3.1";
    case SpartanSettings::UpscalerFsr4: return "FSR 4";
    case SpartanSettings::UpscalerFsr411: return "FSR 4.1.1";
    case SpartanSettings::UpscalerTaa: return "TAA";
    case SpartanSettings::UpscalerDlss: return "DLSS";
    default: return "";
    }
}

const Vulkan::Instance* overlay_instance = nullptr; // for the overlay's measurements

// The performance overlay's text with the current settings (also the menu's preview).
std::string OverlayText() {
    namespace P = SpartanPerfStats;
    const auto& s = SpartanSettings::Get();
    const unsigned items = s.overlay_items;
    if ((items & (P::Gpu | P::Cpu | P::Ram | P::Vram)) && overlay_instance) {
        P::Start(*overlay_instance);
    }
    P::Sample sample = P::Latest();
    sample.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    sample.frame_ms = frame_ms_avg;
    sample.upscaler = UpscalerLabel(s.upscaler);
    return P::Format(sample, items, s.overlay_layout == 0);
}

constexpr const char* Unsupported = "Unavailable: game version or code signature mismatch.";

void GameTab() {
    auto& s = SpartanSettings::Get();
    ImGui::SeparatorText("Cheats");
    if (BeginRows("##cheats")) {
        static const char* const names[] = {"Infinite health", "Infinite magic", "Infinite item meter",
                                            "Infinite Rage of Sparta", "Max red orbs",
                                            "Unlock Very Hard", "Infinite Double Jumps"};
        static const char* const helps[] = {
            "Health stays full. Only Kratos is protected. Turning it off does not undo past refills.",
            "Magic stays full.", "The item meter (bow, Helios' head, boots) stays full.",
            "Rage of Sparta stays full.", "Red orbs stay at the maximum.",
            "Enable before opening New Game. Does not change an existing save difficulty.",
            "Repeat air jumps without landing. Turn off for normal movement."};
        for (unsigned cheat = 0; cheat < SPARTAN_CHEAT_COUNT; ++cheat) {
            const bool available = (s.cheats_supported.load() & (1u << cheat)) != 0;
            ImGui::BeginDisabled(!available);
            CheckRow(names[cheat], s.cheats[cheat], available ? helps[cheat] : Unsupported);
            ImGui::EndDisabled();
        }
        ImGui::BeginDisabled(!s.qte_supported.load());
        CheckRow("Automatic QTE", s.auto_qte,
                 s.qte_supported.load() ? "Quick-time prompts answer themselves: single presses, repeated "
                                          "presses, holds and stick rotations."
                                        : Unsupported);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Controller");
    if (BeginRows("##controller")) {
        SliderRow("Vibration", s.vibration, 0, 100, "%d%%",
                  "Strength of the controller's vibration. 0% turns it off.");
#ifndef GOW3_UWP // the Xbox has no mouse
        SliderRow("Mouse prompt distance", s.mouse_prompt_distance, 16, 200, "%d px",
                  "With Joystick prompts on Adaptive mouse: how far the mouse moves for one step of a rotation.");
        static const char* const aim_styles[] = {"Relative", "Absolute"};
        ChoiceRow("Right stick style", s.mouse_aim_style, aim_styles, nullptr, 2,
                  "L2 aim with the mouse (Head of Helios, Bow of Apollo). Relative: the stick follows the "
                  "movement and goes back to neutral when the mouse stops. Absolute: the stick points from "
                  "where the mouse was when L2 was pressed to where it is.");
        SliderRow("Right stick sensitivity", s.mouse_aim_sensitivity, 10, 200, "%d%%",
                  "L2 aim with the mouse: lower needs more mouse movement for the same stick, higher less.");
        CheckRow("Keep mouse in window", s.mouse_lock,
                 "While you play, the mouse stays in the game window; this menu and other windows get it back.");
#endif
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Multipliers");
    if (ImGui::Button("Reset all to 1x")) {
        for (auto* m : {&s.red_orb_multiplier, &s.green_orb_multiplier, &s.blue_orb_multiplier,
                        &s.gold_orb_multiplier, &s.damage_dealt, &s.damage_taken}) {
            *m = 1.0f;
        }
        dirty = true;
    }
    Help("Every multiplier back to 1x (the game's normal values).");
    if (BeginRows("##multipliers")) {
        const bool max_orbs = (s.cheats_supported.load() & (1u << 4)) && s.cheats[4].load();
        ImGui::BeginDisabled(!s.red_orbs_supported.load() || max_orbs);
        MultiplierRow("Red orbs", s.red_orb_multiplier,
                      !s.red_orbs_supported.load() ? Unsupported
                      : max_orbs ? "Turn off Max red orbs to use the multiplier."
                                 : "Red orbs gained. Orbs you have and prices stay the same.");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!s.orb_pickup_supported.load());
        const char* pickup = s.orb_pickup_supported.load() ? nullptr : Unsupported;
        MultiplierRow("Green orbs (health)", s.green_orb_multiplier,
                      pickup ? pickup : "Health from each green orb. The bar stays within its maximum.");
        MultiplierRow("Blue orbs (magic)", s.blue_orb_multiplier,
                      pickup ? pickup : "Magic from each blue orb. The bar stays within its maximum.");
        MultiplierRow("Gold orbs (Rage of Sparta)", s.gold_orb_multiplier,
                      pickup ? pickup : "Rage of Sparta from each gold orb. The bar stays within its maximum.");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!s.damage_supported.load());
        const char* damage = s.damage_supported.load() ? nullptr : Unsupported;
        MultiplierRow("Damage dealt", s.damage_dealt, damage ? damage : "Damage Kratos does to enemies.");
        MultiplierRow("Damage taken", s.damage_taken, damage ? damage : "Damage Kratos takes.");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    ImGui::SeparatorText("HUD");
    if (BeginRows("##hud")) {
        ImGui::BeginDisabled(!s.actor_watch_supported.load());
        CheckRow("Enemy health bar", s.enemy_health_bar,
                 s.actor_watch_supported.load() ? "A thin bar at the top for the last enemy hit." : Unsupported);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
}

void ImageTab() {
    namespace G = SpartanGraphics;
    auto& s = SpartanSettings::Get();
#ifndef GOW3_UWP // the Xbox shows the game full screen in step with the TV, without sharpening
    ImGui::SeparatorText("Display");
    if (BeginRows("##display")) {
        ChoiceRow("Display mode", s.display_mode, G::DisplayModeNames.data(), nullptr, G::DisplayModeCount,
                  "Windowed, borderless window or exclusive fullscreen.");
        CheckRow("VSync", s.vsync, "Waits for the monitor: no tearing, a little more input delay.");
        ImGui::EndTable();
    }
    const int iw = s.image_width, ih = s.image_height, ww = s.window_width, wh = s.window_height;
    const bool downscaling = iw > ww || ih > wh;
    const bool rcas_blocked = s.rcas && !s.rcas_applied;
    ImGui::SeparatorText("Sharpening");
    if (BeginRows("##scaling")) {
        ImGui::BeginDisabled(rcas_blocked);
        CheckRow("Sharpening (RCAS)", s.rcas,
                 rcas_blocked && downscaling ? "No effect: the game's image is larger than the window."
                 : rcas_blocked              ? "No effect: the game's image is smaller than the window."
                                             : "Sharpens the final image.");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!s.rcas || rcas_blocked);
        SliderRow("Sharpening strength", s.rcas_strength, 0, 100, "%d%%", "How strong the sharpening is.");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
#endif
    ImGui::SeparatorText(RestartSection("Textures").c_str());
    if (BeginRows("##textures")) {
        static const char* const anisotropy_labels[] = {"Game default", "2x", "4x", "8x", "16x"};
        ChoiceRow("Anisotropic filtering", s.anisotropy, anisotropy_labels, G::Anisotropies.data(),
                  int(G::Anisotropies.size()),
                  "Sharper floors and walls seen at an angle. Little cost on most GPUs.");
        ImGui::EndTable();
    }
#ifndef GOW3_UWP
    ImGui::TextDisabled("F12 saves a screenshot to the user\\screenshots folder.");
#endif
    ImGui::SeparatorText("Information");
    if (BeginRows("##image_info")) {
        char text[96];
        std::snprintf(text, sizeof(text), "%d x %d", int(s.image_width), int(s.image_height));
        InfoRow("Game image", text);
#ifndef GOW3_UWP
        std::snprintf(text, sizeof(text), "%d x %d", int(s.window_width), int(s.window_height));
        InfoRow("Window", text);
        InfoRow("Sharpening", s.rcas_applied ? "applied" : "not applied");
#endif
        ImGui::EndTable();
    }
}

void PerformanceTab() {
    namespace G = SpartanGraphics;
    auto& s = SpartanSettings::Get();
    ImGui::SeparatorText("Live");
    if (BeginRows("##live")) {
#ifdef GOW3_UWP
        // The Xbox runs the engine at 60 FPS: higher limits mean no limit.
        static const char* const fps_labels[] = {"30", "60 (no limit)"};
        static constexpr int fps_values[] = {30, 0};
        ChoiceRow("Frame rate limit", s.fps_limit, fps_labels, fps_values, 2, "Caps the frame rate.");
#else
        static const char* const fps_labels[] = {"30", "60", "100", "120", "144", "180", "240", "Unlimited"};
        ChoiceRow("Frame rate limit", s.fps_limit, fps_labels, G::FpsLimits.data(), int(G::FpsLimits.size()),
                  "Caps the frame rate. The engine frame rate (below) is the highest it can go.");
        static const char* const engine_labels[] = {"60 (original)", "100", "120", "144", "180", "240"};
        static_assert(std::size(engine_labels) == G::EngineFps.size());
        ChoiceRow("Engine frame rate", s.engine_fps, engine_labels, G::EngineFps.data(), int(G::EngineFps.size()),
                  "The highest frame rate the game itself runs at. 60 for spots that break above it (a ledge "
                  "Kratos cannot cross, a button-mash prompt). R3 + L1 + R1 or F9 go through the list.");
        const int effective = G::EffectiveFps(s.fps_limit, SpartanSettings::EngineFpsNow());
        if (s.fps_limit == 0 || effective < s.fps_limit) {
            char text[48];
            std::snprintf(text, sizeof(text), "%d FPS (engine frame rate)", effective);
            InfoRow("Effective limit", text);
        }
        if (s.applied_engine_fps <= 60 && s.engine_fps > 60) {
            InfoRow("Engine frame rate", "60 FPS: the frame rate patch is not available for this game build");
        }
#endif
        static const char* const queued_labels[] = {"1 (lowest latency)", "2", "Unlimited"};
        ChoiceRow("Frames queued", s.frames_queued, queued_labels, G::FramesQueued.data(),
                  int(G::FramesQueued.size()), "More frames queued: steadier FPS, slower response to input.");
        CheckRow("Compile new shaders in the background", s.async_shaders,
                 "Fewer stutters in new areas; an object or effect may appear a moment later.");
        ImGui::EndTable();
    }
#ifdef GOW3_UWP
    ImGui::SeparatorText("Applied at the next start");
#else
    ImGui::SeparatorText("Applied on restart");
#endif
    if (BeginRows("##restart")) {
#ifdef GOW3_UWP
        // The resolutions the Xbox app prepares patches for; it reads the choice when it starts.
        static const char* const resolution_labels[] = {"720p · 1280 × 720", "900p · 1600 × 900",
                                                        "1080p · 1920 × 1080 (native)", "4K · 3840 × 2160"};
        static const int resolution_values[] = {G::ParseResolution("720p"), G::ParseResolution("900p"),
                                                G::ParseResolution("native"), G::ParseResolution("4K")};
        ChoiceRow("Render resolution", s.render_resolution, resolution_labels, resolution_values, 4,
                  "The resolution the game draws at. Higher is sharper and slower; 4K may not fit in the "
                  "Xbox's memory.");
#else
        // The built-in sizes, then those of the enabled mods' patch files (ultrawide, for one).
        // The same labels as the launcher (graphics_options.resolution_label): name, exact size, aspect ratio.
        static const char* const builtin_labels[] = {
            "Native · 1920 × 1080 · 16:9", "480p · 854 × 480 · 16:9",
            "720p · 1280 × 720 · 16:9", "900p · 1600 × 900 · 16:9",
            "1440p · 2560 × 1440 · 16:9",
            "1800p · 3200 × 1800 · 16:9", "4K · 3840 × 2160 · 16:9",
            "2560 × 1080 · 21:9 (beta)", "3440 × 1440 · 21:9 (beta)",
            "3840 × 1600 · 21:9 (beta)", "5120 × 1440 · 32:9 (beta)",
            "1920 × 1200 · 16:10 (beta)", "2560 × 1600 · 16:10 (beta)",
            "1280 × 800 · 16:10", "1440 × 900 · 16:10",
            "1360 × 768 · 16:9",
            "1280 × 960 · 4:3", "1440 × 1080 · 4:3 (beta)", "1920 × 1440 · 4:3 (beta)",
            "2048 × 1536 · 4:3 (beta)", "2560 × 1920 · 4:3 (beta)", "5120 × 2160 · 21:9 (beta)",
            "8K · 7680 × 4320 · 16:9 (beta)"};
        static_assert(std::size(builtin_labels) == G::Resolutions.size());
        const std::vector<std::string> resolution_names = G::ResolutionNames();
        std::vector<const char*> resolution_labels;
        for (std::size_t i = 0; i < resolution_names.size(); ++i) {
            resolution_labels.push_back(i < G::Resolutions.size() ? builtin_labels[i] : resolution_names[i].c_str());
        }
        ChoiceRow("Render resolution", s.render_resolution, resolution_labels.data(), nullptr,
                  int(resolution_labels.size()), "The resolution the game draws at. Higher is sharper and slower.");
#endif
        CheckRow("Game reads GPU data without waiting", s.stale_readback,
                 "Big FPS gain. Switch it off if lighting or objects look wrong.");
        CheckRow("Deferred GPU readbacks", s.deferred_readback,
                 "Fewer waits for the GPU. Switch it off if textures or shadows look wrong.");
        ImGui::EndTable();
    }
}

void OverlayTab() {
    namespace P = SpartanPerfStats;
    auto& s = SpartanSettings::Get();
    if (BeginRows("##overlay_on")) {
        CheckRow("Show overlay", s.show_fps, "The performance overlay in a corner of the screen.");
        ImGui::EndTable();
    }
    ImGui::BeginDisabled(!s.show_fps);
    ImGui::SeparatorText("What to show");
    if (ImGui::BeginTable("##overlay_items", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableNextColumn();
        static const char* const names[] = {"FPS", "Frametime", "Upscaler", "GPU (name and use)", "CPU (game)",
                                            "RAM (game / total)", "VRAM (used / available)"};
        for (unsigned item = 0; item < 7; ++item) {
#ifdef GOW3_UWP
            if (item == 2 || item == 3) {
                continue; // the Xbox build has no upscaler and cannot read the GPU's use
            }
#endif
            const unsigned bit = 1u << item;
            bool on = (s.overlay_items & bit) != 0;
            if (ImGui::Checkbox(names[item], &on)) {
                s.overlay_items = on ? (s.overlay_items | bit) : (s.overlay_items & ~bit);
                dirty = true;
            }
        }
        ImGui::TableNextColumn();
        ImGui::TextDisabled("Preview");
        ImGui::BeginChild("##preview", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
        const std::string text = OverlayText();
        ImGui::TextUnformatted(text.empty() ? "(nothing selected)" : text.c_str());
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Appearance");
    if (BeginRows("##appearance")) {
        SliderRow("Font size", s.overlay_scale, 50, 300, "%d%%", "Size of the overlay text.");
        static const char* const corners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        ChoiceRow("Corner", s.overlay_corner, corners, nullptr, 4, "Where the overlay sits.");
        SliderRow("Background opacity", s.overlay_opacity, 0, 100, "%d%%", "0% is no background.");
        static const char* const layouts[] = {"One line", "One item per line"};
        ChoiceRow("Layout", s.overlay_layout, layouts, nullptr, 2, "Items side by side or stacked.");
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::SeparatorText("About");
    if (BeginRows("##about")) {
        const auto& elf = Common::ElfInfo::Instance();
        char text[160];
        std::snprintf(text, sizeof(text), "%.*s v%.*s", int(elf.GameSerial().size()), elf.GameSerial().data(),
                      int(elf.AppVer().size()), elf.AppVer().data());
        InfoRow("Game", text);
        const u32 total = background_total;
        if (total) {
            std::snprintf(text, sizeof(text), "loading %u%%", u32(u64(background_done) * 100 / total));
        } else {
            std::snprintf(text, sizeof(text), "ready");
        }
        InfoRow("Shader cache", text);
        std::string hooks;
        const auto add = [&](bool on, const char* name) {
            if (on) {
                hooks += hooks.empty() ? name : std::string(", ") + name;
            }
        };
        add(s.cheats_supported.load() != 0, "cheats");
        add(s.red_orbs_supported.load(), "red orbs");
        add(s.orb_pickup_supported.load(), "orb pickups");
        add(s.damage_supported.load(), "damage");
        add(s.actor_watch_supported.load(), "enemy health");
        add(s.qte_supported.load(), "QTE prompts");
        InfoRow("Game hooks", hooks.empty() ? "none" : hooks.c_str());
        ImGui::EndTable();
    }
}

// Startup options changed since this launch (applied by "Apply and restart").
int RestartChanges() {
    const auto& s = SpartanSettings::Get();
    return (s.render_resolution != s.startup_render_resolution) +
           (s.deferred_readback != s.startup_deferred_readback) + (s.stale_readback != s.startup_stale_readback) +
           (s.anisotropy != s.startup_anisotropy);
}

void Menu() {
    auto& s = SpartanSettings::Get();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.0f * base_scale, viewport->WorkSize.x * 0.95f),
                                    std::min(680.0f * base_scale, viewport->WorkSize.y * 0.9f)),
                             ImGuiCond_Appearing);
    bool keep_open = true;
    // spartanport: the game's own title (param.sfo), not a fixed one.
    static const std::string heading = [] {
        const std::string_view title = Common::ElfInfo::Instance().Title();
        return std::string(title.empty() ? "SpartanPort" : title) + PadText("  (Insert / R3+L2)", "  (Insert / RS+LT)", "  (Insert / RS+ZL)");
    }();
    if (!ImGui::Begin(heading.c_str(), &keep_open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    footer_help = nullptr;
    constexpr int TabCount = 4;
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput) {
        const int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)
                             ? -1
                             : 0;
        if (step) {
            requested_tab = (s.menu_tab + step + TabCount) % TabCount;
        }
    }
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 2.0f;
    if (ImGui::BeginTabBar("##tabs")) {
        static const char* const tabs[TabCount] = {"Game", "Image", "Performance", "Overlay"};
        for (int tab = 0; tab < TabCount; ++tab) {
            const ImGuiTabItemFlags flags = requested_tab == tab ? ImGuiTabItemFlags_SetSelected : 0;
            if (!ImGui::BeginTabItem(tabs[tab], nullptr, flags)) {
                continue;
            }
            if (s.menu_tab != tab && requested_tab < 0) {
                s.menu_tab = tab;
                dirty = true;
            }
            if (ImGui::BeginChild("##body", ImVec2(0, -footer))) {
                switch (tab) {
                case 0: GameTab(); break;
                case 1: ImageTab(); break;
                case 2: PerformanceTab(); break;
                default: OverlayTab(); break;
                }
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (requested_tab >= 0) {
            s.menu_tab = requested_tab;
            dirty = true;
            requested_tab = -1;
        }
        ImGui::EndTabBar();
    }

    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
#ifdef GOW3_UWP // the app keeps its settings in its own storage
    ImGui::TextDisabled("%s", footer_help ? footer_help : "LB / RB: switch tabs. RS + LT: close.");
#else
    ImGui::TextDisabled("%s", footer_help ? footer_help : PadText("L1 / R1 or Q / E: switch tabs. Settings are saved in spartanport.ini.", "LB / RB or Q / E: switch tabs. Settings are saved in spartanport.ini.", "L / R or Q / E: switch tabs. Settings are saved in spartanport.ini."));
#endif
    ImGui::PopTextWrapPos();
    if (const int changes = RestartChanges()) {
#ifdef GOW3_UWP
        // The app cannot restart itself; it reads these settings the next time it starts.
        ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%d change%s take%s effect the next time you start the app.",
                           changes, changes == 1 ? "" : "s", changes == 1 ? "s" : "");
    } else {
        ImGui::NewLine();
    }
#else
        ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%d change%s need%s a restart (unsaved progress is lost).",
                           changes, changes == 1 ? "" : "s", changes == 1 ? "s" : "");
        ImGui::SameLine();
        ImGui::BeginDisabled(!std::getenv("SPARTAN_RESTART_COMMAND"));
        if (ImGui::Button("Apply and restart")) {
            // The new launch confirms the options once the game shows; run.py restores the
            // previous ones if it never does (restart_unconfirmed).
            s.restart_unconfirmed = true;
            SpartanSettings::Save();
            runtime_restart();
        }
        ImGui::EndDisabled();
    } else {
        ImGui::NewLine();
    }
#endif
    const float close_width = ImGui::CalcTextSize("Close").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - close_width);
    if (ImGui::Button("Close")) {
        keep_open = false;
    }
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}

// Enemy health bar from the damage hook's records (spartanport_actors.cpp).
// Only the copied values are read, never the game's memory: an actor may be gone by now.
void HealthDisplay() {
    struct Seen {
        uint32_t seq = 0;
        std::chrono::steady_clock::time_point at{};
    };
    static Seen seen[2];
    const auto& s = SpartanSettings::Get();
    if (!s.actor_watch_supported.load()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    SpartanActorSlot slot[2];
    for (int i = 0; i < 2; ++i) {
        std::memcpy(&slot[i], const_cast<const SpartanActorSlot*>(&spartanport_actor_slots[i]), sizeof(slot[i]));
        if (slot[i].seq != seen[i].seq) {
            seen[i] = {slot[i].seq, now};
        }
    }
    const auto recent = [&](int i, int seconds) {
        return seen[i].seq != 0 && now - seen[i].at < std::chrono::seconds(seconds);
    };
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const float scale = base_scale;
    if (s.enemy_health_bar && recent(1, 4) && SpartanActors::Valid(slot[1].health, slot[1].max_health)) {
        // Minimal: a thin green bar centered on the screen's top edge; it shrinks toward the center
        // so it stays symmetric, with the health in numbers below.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float width = 260.0f * scale, height = 5.0f * scale, center = display.x * 0.5f;
        const float top = 36.0f * scale;
        const float fraction = SpartanActors::Fraction(slot[1].health, slot[1].max_health);
        draw->AddRectFilled(ImVec2(center - width * 0.5f - scale, top - scale),
                            ImVec2(center + width * 0.5f + scale, top + height + scale),
                            IM_COL32(0, 0, 0, 140), 2 * scale);
        const float half = width * 0.5f * fraction;
        draw->AddRectFilled(ImVec2(center - half, top), ImVec2(center + half, top + height),
                            IM_COL32(70, 190, 80, 220), 2 * scale);
        char text[48];
        std::snprintf(text, sizeof(text), "%.0f / %.0f", std::ceil(slot[1].health), slot[1].max_health);
        const float font = ImGui::GetFontSize() * 0.9f;
        const ImVec2 size = ImGui::GetFont()->CalcTextSizeA(font, FLT_MAX, 0.0f, text);
        const ImVec2 at{center - size.x * 0.5f, top + height + 4.0f * scale};
        draw->AddText(ImGui::GetFont(), font, ImVec2(at.x + scale, at.y + scale), IM_COL32(0, 0, 0, 160), text);
        draw->AddText(ImGui::GetFont(), font, at, IM_COL32(225, 235, 220, 220), text);
    }
}

// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("%s", PadText("Controller: Cross (A) = OK, Circle (B) = cancel", "Controller: A = OK, B = cancel", "Controller: B = OK, A = cancel"));
    ImGui::End();
}

void ChoiceBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.36f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, viewport->WorkSize.y * 0.8f));
    ImGui::SetNextWindowBgAlpha(0.94f);
    ImGui::Begin("##choice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    const bool hosted = host_owns_menu.load(std::memory_order_acquire); // the host's colours
    ImGui::TextColored(hosted ? ImVec4(0.705f, 0.718f, 0.733f, 1.0f) : ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", choice_title.c_str());
    ImGui::Separator();
    // Save pictures are 228x128; rows without one keep the text aligned when others have one.
    const bool pictures = std::any_of(choice_textures.begin(), choice_textures.end(),
                                      [](ImTextureData* tex) { return tex != nullptr; });
    const ImVec2 picture_size(228.0f * base_scale, 128.0f * base_scale);
    for (int i = 0; i < int(choice_items.size()); ++i) {
        const bool selected = i == choice_index;
        ImGui::BeginGroup();
        ImTextureData* tex = i < int(choice_textures.size()) ? choice_textures[i] : nullptr;
        if (tex) {
            ImGui::Image(tex->GetTexRef(), picture_size);
        } else if (pictures) {
            ImGui::Dummy(picture_size);
        }
        if (pictures) {
            ImGui::SameLine();
        }
        if (selected) {
            ImGui::TextColored(hosted ? ImVec4(0.961f, 0.961f, 0.969f, 1.0f) : ImVec4(1.0f, 0.9f, 0.55f, 1.0f), "> %s", choice_items[i].c_str());
        } else {
            ImGui::Text("  %s", choice_items[i].c_str());
        }
        ImGui::EndGroup();
        if (selected) {
            if (pictures) {
                const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
                const float pad = 3.0f * base_scale;
                ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - pad, min.y - pad),
                                                    ImVec2(max.x + pad, max.y + pad),
                                                    hosted ? IM_COL32(245, 245, 247, 255) : IM_COL32(255, 230, 140, 255), hosted ? 8.0f * base_scale : 0.0f, 0,
                                                    2.0f * base_scale);
            }
            ImGui::SetScrollHereY();
        }
    }
    ImGui::Separator();
#ifdef GOW3_EMBEDDED_HOST
    if (host_owns_menu.load(std::memory_order_acquire))
        ImGui::TextDisabled("%s", HostText("A  Escolher       B  Voltar", "A  Elegir       B  Volver", "A  Choose       B  Back"));
    else
#endif
    ImGui::TextDisabled("%s", PadText("Up/Down or D-pad: choose   Enter or Cross (A): OK   Esc or Circle (B): cancel", "Up/Down or D-pad: choose   Enter or A: OK   Esc or B: cancel", "Up/Down or D-pad: choose   Enter or B: OK   Esc or A: cancel"));
    ImGui::End();
}

#ifdef GOW3_EMBEDDED_HOST
s64 NowMs();
// The host's look: its typeface, colours and measures (1280x720 units), drawn without windows.
ImFont *host_title_font = nullptr, *host_text_font = nullptr;
namespace HostUi {
constexpr u32 Canvas = IM_COL32(8, 9, 11, 255), Text = IM_COL32(245, 245, 247, 255),
              Secondary = IM_COL32(146, 149, 154, 255), Hint = IM_COL32(180, 183, 187, 255),
              Warning = IM_COL32(240, 194, 122, 255);
u32 Faded(u32 color, float alpha) {
    const u32 a = (color >> IM_COL32_A_SHIFT) & 0xFFu;
    return (color & ~IM_COL32_A_MASK) | (u32(float(a) * std::clamp(alpha, 0.0f, 1.0f) + 0.5f) << IM_COL32_A_SHIFT);
}
/// A 1280x720 page centred on the screen.
struct Page {
    ImDrawList* draw;
    ImVec2 size, origin;
    float unit, alpha = 1.0f;
    Page() : draw(ImGui::GetForegroundDrawList()), size(ImGui::GetIO().DisplaySize) {
        unit = std::min(size.x / 1280.0f, size.y / 720.0f);
        origin = ImVec2((size.x - 1280.0f * unit) * 0.5f, (size.y - 720.0f * unit) * 0.5f);
    }
    ImVec2 At(float x, float y) const { return ImVec2(origin.x + x * unit, origin.y + y * unit); }
    ImFont* Font(bool title) const {
        ImFont* font = title ? host_title_font : host_text_font;
        return font ? font : ImGui::GetFont();
    }
    void Box(float x, float y, float w, float h, float radius, u32 color) const {
        draw->AddRectFilled(At(x, y), At(x + w, y + h), Faded(color, alpha), radius * unit);
    }
    float Width(const char* text, float height, bool title = false) const {
        return Font(title)->CalcTextSizeA(height * unit, FLT_MAX, 0.0f, text).x / unit;
    }
    /// Returns the height it took; wraps at `width`.
    float Write(const char* text, float x, float y, float height, u32 color, float width = 0.0f, bool title = false) const {
        const float wrap = width > 0.0f ? width * unit : 0.0f;
        draw->AddText(Font(title), height * unit, At(x, y), Faded(color, alpha), text, nullptr, wrap);
        return Font(title)->CalcTextSizeA(height * unit, FLT_MAX, wrap, text).y / unit;
    }
    void Card(float x, float y, float w, float h) const {
        Box(x, y, w, h, 24, IM_COL32(17, 19, 21, 245));
        draw->AddRect(At(x, y), At(x + w, y + h), Faded(IM_COL32(255, 255, 255, 26), alpha), 24 * unit, 0, std::max(1.0f, unit));
    }
    /// A button and what it does, as on the app's pages; returns where the next one starts.
    float Prompt(const char* key, const char* label, float x, float y, u32 color, bool primary) const {
        const float badge = std::max(26.0f, Width(key, 13) + 16), text = Width(label, 16), w = 18 + text + 12 + badge + 12;
        Box(x, y, w, 46, 23, primary ? Text : IM_COL32(28, 31, 35, 255));
        Write(label, x + 18, y + 13, 16, primary ? Canvas : Text);
        Box(x + 18 + text + 12, y + 10, badge, 26, 13, IM_COL32(28, 31, 35, 255));
        if (!primary)
            draw->AddRect(At(x + 18 + text + 12, y + 10), At(x + 18 + text + 12 + badge, y + 36),
                          Faded(IM_COL32(255, 255, 255, 60), alpha), 13 * unit, 0, std::max(1.0f, unit));
        Write(key, x + 18 + text + 12 + (badge - Width(key, 13)) * 0.5f, y + 15, 13, color);
        return x + w + 12;
    }
};
constexpr u32 ButtonA = IM_COL32(124, 205, 79, 255), ButtonB = IM_COL32(241, 107, 95, 255), ButtonY = IM_COL32(245, 215, 110, 255);
/// From 0 to 1 since `since`, quick at first.
float Ease(s64 since, float ms) {
    const float way = std::clamp(float(NowMs() - since) / ms, 0.0f, 1.0f);
    return 1.0f - (1.0f - way) * (1.0f - way);
}
} // namespace HostUi

/// The host's hexagon: a bright stretch crawling round a dim track, one lap in 1.8 s.
void Hexagon(ImDrawList* draw, ImVec2 center, float radius) {
    constexpr float pi = 3.14159265f;
    const auto point = [&](float side) {
        side -= std::floor(side / 6.0f) * 6.0f;
        const int k = int(side);
        const auto corner = [&](int i) {
            const float angle = pi / 2.0f + float(i) * pi / 3.0f;
            return ImVec2(center.x + radius * std::cos(angle), center.y + radius * std::sin(angle));
        };
        const ImVec2 a = corner(k), b = corner(k + 1);
        const float t = side - float(k);
        return ImVec2(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
    };
    const float width = radius * 0.30f;
    for (int i = 0; i < 6; ++i) draw->PathLineTo(point(float(i)));
    draw->PathStroke(IM_COL32(255, 255, 255, 26), ImDrawFlags_Closed, width);
    const double seconds = double(NowMs() % 3600000) / 1000.0;
    const float head = float(std::fmod(seconds / 1.8, 1.0)) * 6.0f;
    const float length = 1.9f + 0.6f * std::sin(float(std::fmod(seconds / 2.7, 1.0)) * 2.0f * pi);
    constexpr int Steps = 24;
    for (int i = 0; i < Steps; ++i) {
        const float from = head - length + length * float(i) / Steps, to = head - length + length * float(i + 1) / Steps;
        draw->AddLine(point(from), point(to), IM_COL32(244, 244, 244, 40 + 215 * (i + 1) / Steps), width);
    }
}

/// What the host shows while its library is gone and the game has drawn nothing yet: it takes over from
/// the host's own opening card, with the indicator in the same corner.
void HostedLoadingScreen() {
    using namespace HostUi;
    static s64 since = 0, last = 0;
    if (NowMs() - last > 1000) since = NowMs();
    last = NowMs();
    Page page;
    ImDrawList* draw = page.draw;
    draw->AddRectFilledMultiColor(ImVec2(0, 0), page.size, IM_COL32(21, 23, 28, 255), IM_COL32(21, 23, 28, 255),
                                  IM_COL32(16, 17, 20, 255), IM_COL32(16, 17, 20, 255));
    page.alpha = Ease(since, 420.0f);
    if (art_texture) {
        // Filling the screen, cut on its longer side, and dark where the words are.
        const float w = float(art_texture->Width), h = float(art_texture->Height);
        const float fit = std::max(page.size.x / w, page.size.y / h);
        const float u = page.size.x / (w * fit), v = page.size.y / (h * fit);
        draw->AddImage(art_texture->GetTexRef(), ImVec2(0, 0), page.size, ImVec2((1 - u) * 0.5f, (1 - v) * 0.5f),
                       ImVec2((1 + u) * 0.5f, (1 + v) * 0.5f), Faded(IM_COL32(190, 190, 194, 255), page.alpha));
        const u32 dark = IM_COL32(8, 9, 11, 225), clear = IM_COL32(8, 9, 11, 0);
        draw->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(page.size.x * 0.72f, page.size.y), dark, clear, clear, dark);
        draw->AddRectFilledMultiColor(ImVec2(0, page.size.y * 0.5f), page.size, clear, clear, dark, dark);
    }
    const u32 done = loading_done, total = loading ? loading_total.load() : 0;
    const char* label = !loading ? HostText("Abrindo o jogo", "Abriendo el juego", "Opening the game")
                        : !loading_label.empty() ? loading_label.c_str()
                        : total ? HostText("Carregando os efeitos do jogo", "Cargando los efectos del juego", "Loading the game's effects")
                                : HostText("Preparando os gráficos", "Preparando los gráficos", "Preparing graphics");
    page.Box(64, 278, 8, 8, 4, Text);
    page.Write(HostText("SANTA MONICA STUDIO", "SANTA MONICA STUDIO", "SANTA MONICA STUDIO"), 82, 274, 13, Text, 0, true);
    page.Write("God of War III", 64, 298, 64, Text, 0, true);
    page.Write("Remastered", 66, 376, 26, Secondary);
    page.Write(label, 64, 566, 20, Text);
    const float across = 560.0f;
    if (total) {
        // Never back: the engine counts again for each stage.
        const float part = float(std::min(done, total)) / float(total);
        char count[16];
        std::snprintf(count, sizeof(count), "%u%%", u32(u64(std::min(done, total)) * 100 / total));
        page.Write(count, 64 + across - page.Width(count, 20), 566, 20, Hint);
        page.Box(64, 602, across, 4, 2, IM_COL32(255, 255, 255, 30));
        if (part > 0.0f) page.Box(64, 602, std::max(4.0f, across * part), 4, 2, Text);
    }
    if (loading_skip == 1)
        page.Prompt("B", HostText("Pular e jogar agora", "Omitir y jugar ahora", "Skip and play now"), 64, 624, ButtonB, false);
    else
        page.Write(loading_skip == 2 ? HostText("Pulando…", "Omitiendo…", "Skipping…")
                                     : HostText("A primeira vez demora mais e pode levar alguns minutos.",
                                                "La primera vez tarda más y puede llevar unos minutos.",
                                                "The first time takes longer, up to a few minutes."),
                   64, 624, 16, Secondary);
    Hexagon(draw, ImVec2(page.size.x - 49.0f * page.unit, page.size.y - 49.0f * page.unit), 21.0f * page.unit);
}

/// The way out, over the game: a question, a save that is not done yet, or the closing.
void HostExitScreen(int state) {
    using namespace HostUi;
    static int shown_state = 0;
    static s64 since = 0, last = 0;
    if (shown_state != state || NowMs() - last > 500) {
        // From the question to the closing the card stays where it is.
        if (!(shown_state == 1 && state == 2 && NowMs() - last <= 500)) since = NowMs();
        shown_state = state;
    }
    last = NowMs();
    Page page;
    page.alpha = Ease(since, 180.0f);
    if (state == 3) {
        // The game goes on saving: a notice in the app's corner, not a wall.
        const bool offer = HostExitDiscardOffered();
        const float x = 1280 - 24 - 440, h = offer ? 270.0f : 132.0f;
        page.Card(x, 24, 440, h);
        Hexagon(page.draw, page.At(x + 40, 62), 13.0f * page.unit);
        page.Write(HostText("Esperando o jogo salvar", "Esperando a que el juego guarde", "Waiting for the game to save"), x + 68, 42, 18, Text);
        page.Write(HostText("A saída acontece assim que terminar.", "Se saldrá en cuanto termine.", "It closes as soon as that is done."), x + 68, 68, 15, Secondary);
        page.Write(HostText("Menu + View para cancelar", "Menu + View para cancelar", "Menu + View to cancel"), x + 68, 104, 15, Hint);
        if (offer) {
            page.Write(HostText("Está demorando. Se sair agora, só esta gravação se perde; o último save completo fica.",
                                "Está tardando. Si sales ahora, solo se pierde este guardado; se conserva el último completo.",
                                "This is taking long. Leaving now loses only this save; the last complete one is kept."),
                       x + 24, 142, 15, Warning, 392);
            page.Prompt("Y", HostText("Sair mesmo assim", "Salir de todos modos", "Leave anyway"), x + 24, 202, ButtonY, false);
        }
        return;
    }
    page.draw->AddRectFilled(ImVec2(0, 0), page.size, Faded(IM_COL32(8, 9, 11, 184), page.alpha));
    // It settles into place as it appears.
    const float x = 360, w = 560, y = 246 + 14 * (1.0f - page.alpha), h = state == 1 ? 228.0f : 176.0f;
    page.Card(x, y, w, h);
    if (state == 1) {
        page.Write("GOD OF WAR III", x + 36, y + 32, 13, Secondary, 0, true);
        page.Write(HostText("Voltar para a biblioteca?", "¿Volver a la biblioteca?", "Back to the library?"), x + 36, y + 54, 30, Text, 0, true);
        page.Write(HostText("O progresso que você não salvou será perdido.", "Se perderá el progreso que no hayas guardado.",
                            "Progress you have not saved will be lost."), x + 36, y + 100, 17, Hint, w - 72);
        const float next = page.Prompt("A", HostText("Sair do jogo", "Salir del juego", "Leave the game"), x + 36, y + 150, ButtonA, true);
        page.Prompt("B", HostText("Continuar jogando", "Seguir jugando", "Keep playing"), next, y + 150, ButtonB, false);
    } else {
        Hexagon(page.draw, page.At(x + 62, y + 78), 19.0f * page.unit);
        page.Write(HostText("Fechando o jogo", "Cerrando el juego", "Closing the game"), x + 108, y + 48, 26, Text, 0, true);
        page.Write(HostText("Isso leva alguns segundos.", "Tarda unos segundos.", "This takes a few seconds."), x + 108, y + 86, 17, Hint);
    }
}
#endif

void LoadingScreen() {
#ifdef GOW3_EMBEDDED_HOST
    if (host_owns_menu.load(std::memory_order_acquire)) { HostedLoadingScreen(); return; }
#endif
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x * 0.4f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    const u32 done = loading_done, total = loading_total;
    ImGui::SetWindowFontScale(1.6f);
    const bool hosted = host_owns_menu.load(std::memory_order_acquire); // the host's language
    ImGui::TextUnformatted(loading_label.empty()
                              ? (hosted ? (total ? "Carregando shaders..." : "Preparando os graficos...")
                                        : (total ? "Loading shader cache..." : "Preparing graphics..."))
                              : loading_label.c_str());
    ImGui::SetWindowFontScale(1.0f);
    if (total) {
        char count[64];
        std::snprintf(count, sizeof(count), "%u / %u (%u%%)", done, total,
                      u32(u64(done) * 100 / total));
        ImGui::ProgressBar(float(done) / float(total), ImVec2(-1.0f, 0.0f), count);
    }
    ImGui::TextDisabled(loading_label.empty() ? (hosted ? "A primeira partida demora mais."
                                                       : "The first start after an update takes longer.") :
                       "Other shaders will be prepared during gameplay.");
    ImGui::End();
}

void FpsCounter() {
    const auto& s = SpartanSettings::Get();
    const std::string text = OverlayText();
    if (text.empty()) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    const int corner = s.overlay_corner;
    const bool right = corner == 1 || corner == 3, bottom = corner >= 2;
    ImGui::SetNextWindowPos(ImVec2(right ? viewport->WorkPos.x + viewport->WorkSize.x - pad : viewport->WorkPos.x + pad,
                                   bottom ? viewport->WorkPos.y + viewport->WorkSize.y - pad : viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(s.overlay_opacity / 100.0f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}

void BackgroundLoading() {
    const u32 done = background_done, total = std::max(background_total.load(), 1u);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##background_loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextDisabled("Loading shader cache %u%%", u32(u64(done) * 100 / total));
    ImGui::End();
}

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool NoticeActive() {
    return notice_until.load(std::memory_order_relaxed) > NowMs();
}

#ifdef GOW3_EMBEDDED_HOST
/// The app's notice: the same place, width and look as in its other engines.
void Notice() {
    std::string text;
    {
        std::scoped_lock lock{notice_mutex};
        text = notice_text;
    }
    const HostUi::Page page;
    constexpr float Width = 380.0f, Pad = 18.0f, Height = 18.0f;
    const float unit = page.unit, wrap = (Width - 2 * Pad) * unit;
    const ImVec2 size = page.Font(false)->CalcTextSizeA(Height * unit, FLT_MAX, wrap, text.c_str());
    const ImVec2 at(page.size.x - (24.0f + Width) * unit, 24.0f * unit);
    const ImVec2 end(at.x + Width * unit, at.y + size.y + 2 * Pad * unit);
    page.draw->AddRectFilled(at, end, IM_COL32(17, 19, 21, 240));
    page.draw->AddRect(at, end, IM_COL32(255, 255, 255, 31), 0.0f, 0, std::max(1.0f, unit));
    page.draw->AddRectFilled(at, ImVec2(at.x + 4.0f * unit, end.y), HostUi::Text);
    page.draw->AddText(page.Font(false), Height * unit, ImVec2(at.x + Pad * unit, at.y + Pad * unit), HostUi::Text,
                       text.c_str(), nullptr, wrap);
}
#else
void Notice() {
    std::string text;
    {
        std::scoped_lock lock{notice_mutex};
        text = notice_text;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}
#endif

} // namespace

void ShowNotice(const std::string& text, int milliseconds) {
    {
        std::scoped_lock lock{notice_mutex};
        notice_text = text;
    }
    notice_until.store(NowMs() + milliseconds, std::memory_order_relaxed);
}

void CycleEngineFps() {
    if (host_owns_menu.load(std::memory_order_acquire)) return;
    const int fps = SpartanSettings::CycleEngineFps();
    ShowNotice(fps ? "Engine frame rate: " + std::to_string(fps) + " FPS"
                   : std::string("Engine frame rate: 60 FPS only (no frame rate patch for this game build)"));
}

// Before Init only: preserve guest save/IME dialogs, suppress all motor-owned
// settings, shortcuts and presentation diagnostics in the embedded host.
bool UseHostMenu() {
    std::scoped_lock lock{imgui_mutex};
    if (initialized || menu_open) return false;
    r3_down = l2_down = false;
    host_owns_menu.store(true, std::memory_order_release);
    return true;
}

#ifdef GOW3_EMBEDDED_HOST
int ToggleHostExitMenu() {
    std::unique_lock lock{imgui_mutex,std::try_to_lock};
    if(!lock.owns_lock()) return 0;
    if (!host_owns_menu || !initialized || !overlay_context) return 0;
    // Host only toggles a deferred request when no stop call is in flight.
    if (host_exit_menu == 3) {
        host_exit_menu=0; host_exit_drawn=false; host_exit_deferred_at=0; host_exit_discard=false;
        return 1;
    }
    if (choice_active || text_entry_active || host_exit_menu == 2) return 0;
    host_exit_menu = host_exit_menu == 1 ? 0 : 1;
    host_exit_drawn = false;
    return 1;
}
int HostExitMenuState() { return host_exit_menu.load(std::memory_order_acquire); }
void HostExitAttemptFinished(bool terminal) {
    // Only the coordinator publishes an attempt result. A closed overlay
    // (e.g. application shutdown) is not opened by an unrelated request.
    int expected=terminal ? 3 : 2;
    if (host_exit_menu.compare_exchange_strong(expected,terminal ? 2 : 3,
                                               std::memory_order_acq_rel))
        host_exit_deferred_at=terminal ? 0 : HostExitNow();
}
bool HostExitDiscardOffered() {
    const s64 since=host_exit_deferred_at;
    return host_exit_menu == 3 && since && HostExitNow()-since >= HostExitDiscardAfterMs;
}
bool HostExitDiscardRequested() { return host_exit_discard; }
#endif

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    auto* previous=ImGui::GetCurrentContext();
    overlay_context=ImGui::CreateContext();
    ScopedOverlayContext context(overlay_context,previous);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "spartanport";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.92f;

#ifdef GOW3_EMBEDDED_HOST
    host_title_font = host_text_font = nullptr;
    if (host_owns_menu.load(std::memory_order_acquire)) {
        // The host's typeface, from its package. The first font added is also the one of the save list.
        wchar_t module[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
        if (length && length < MAX_PATH) {
            const auto fonts = std::filesystem::path{module}.parent_path() / L"Assets" / L"Fonts";
            const auto add = [&](const wchar_t* name) -> ImFont* {
                std::error_code ec;
                const auto file = fonts / name;
                return std::filesystem::is_regular_file(file, ec) ? io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char*>(file.u8string().c_str()), 18.0f)
                                                                  : nullptr;
            };
            host_text_font = add(L"Inter-Medium.ttf");
            host_title_font = add(L"Inter-SemiBold.ttf");
        }
        style.WindowRounding = 18.0f;
        style.FrameRounding = 10.0f;
        style.Colors[ImGuiCol_WindowBg] = ImVec4(0.067f, 0.075f, 0.082f, 0.96f);
        style.Colors[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
        style.Colors[ImGuiCol_Text] = ImVec4(0.961f, 0.961f, 0.969f, 1.0f);
        style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.573f, 0.584f, 0.604f, 1.0f);
    }
    if (!host_text_font) // Its glyphs, if the package has none.
#endif
    {
    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(spartanport_font_ttf),
                                   int(spartanport_font_ttf_end - spartanport_font_ttf), 18.0f, &font_config);
    }

    const vk::Instance vk_instance = instance.GetInstance();
    struct LoaderContext {VkInstance instance;VkDevice device;};
    LoaderContext loader{vk_instance,static_cast<VkDevice>(instance.GetDevice())};
    const bool functions_loaded=ImGui_ImplVulkan_LoadFunctions(
        std::min(instance.ApiVersion(),Vulkan::TargetVulkanApiVersion),
        [](const char* name, void* user) {
            auto& loader=*static_cast<LoaderContext*>(user);
            auto proc=VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(loader.device,name);
            if(!proc) proc=VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(loader.instance,name);
#ifdef GOW3_UWP
            // Dozen's UWP build has no surface or swapchain functions. The overlay draws into the presenter's
            // images and never uses imgui's window helpers, but imgui refuses to start with any function missing.
            if(!proc&&(std::strstr(name,"Surface")||std::strstr(name,"Swapchain")))
                return reinterpret_cast<PFN_vkVoidFunction>(+[] {
                    std::fputs("Overlay: imgui called a Vulkan window helper, which UWP lacks\n",stderr); std::abort(); });
#endif
            if(!proc) std::fprintf(stderr,"Overlay: Vulkan function unavailable: %s\n",name);
            return proc;
        },
        &loader);
    if(!functions_loaded) {
        std::puts("Overlay: required functions unavailable, disabled");
        ImGui::DestroyContext(overlay_context); overlay_context=nullptr; return;
    }

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = std::min(instance.ApiVersion(),Vulkan::TargetVulkanApiVersion);
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    // Font atlas plus the save list pictures (up to 33, and a closed list's until freed).
    info.DescriptorPoolSize = 128;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext(overlay_context); overlay_context=nullptr;
        return;
    }
    overlay_instance = &instance;
    initialized = true;
    std::printf("%s\n",host_owns_menu.load(std::memory_order_acquire) ?
        "Overlay: guest dialogs ready (host owns menu)" : "Overlay: menu ready (Insert or R3+L2)");
}

#ifdef GOW3_EMBEDDED_HOST
// Last scheduler submissions and all input/dialog producers have retired.
// Destroy device resources while the presenter's Vulkan device still exists.
void ShutdownQuiescent() {
    std::scoped_lock lock{imgui_mutex};
    if (overlay_context) {
        auto* previous=ImGui::GetCurrentContext();
        ScopedOverlayContext context(overlay_context,previous==overlay_context ? nullptr : previous);
        if (initialized) ImGui_ImplVulkan_Shutdown();
        for (auto* texture : choice_textures) if(texture) {
            ImGui::UnregisterUserTexture(texture); IM_DELETE(texture);
        }
        for (auto* texture : choice_retired) if(texture) {
            ImGui::UnregisterUserTexture(texture); IM_DELETE(texture);
        }
        if (art_texture) { ImGui::UnregisterUserTexture(art_texture); IM_DELETE(art_texture); }
        ImGui::DestroyContext(overlay_context);
        overlay_context=nullptr;
    }
    choice_textures.clear(); choice_retired.clear(); choice_pictures.clear();
    choice_items.clear(); choice_title.clear(); choice_index=0;
    choice_active=false; choice_retiring=false; choice_result=-2;
    text_entry_active=false; text_entry_prompt.clear(); text_entry_text.clear();
    loading=false; loading_label.clear(); loading_done=loading_total=0;
    starting=false; loading_skip=0;
    art_texture=nullptr; art_picture={}; art_held=false;
    host_title_font=host_text_font=nullptr;
    background_done=background_total=0;
    {
        std::scoped_lock notice_lock{notice_mutex};
        notice_text.clear(); notice_until=0;
    }
    menu_open=false; r3_down=l2_down=dirty=false; requested_tab=-1;
    host_exit_menu=0; host_exit_drawn=false; host_exit_deferred_at=0; host_exit_discard=false;
    base_scale=1.0f; last_present={}; frame_ms_avg=0.0f;
    overlay_instance=nullptr;
    initialized=false;
}
#endif

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        if(initialized && overlay_context) {
            ScopedOverlayContext context(overlay_context);
            want = menu_open && ImGui::GetIO().WantTextInput;
        }
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

// imgui_mutex held. The backend frees a texture some frames after its last use.
void RetireChoiceTextures() {
    for (ImTextureData* tex : choice_textures) {
        if (tex) {
            tex->WantDestroyNextFrame = true;
            choice_retired.push_back(tex);
        }
    }
    choice_textures.clear();
    choice_pictures.clear();
    choice_retiring = !choice_retired.empty();
}

// imgui_mutex held, before NewFrame: new pictures become textures, destroyed ones are freed.
void UpdateChoiceTextures() {
    if (!choice_pictures.empty()) {
        choice_textures.assign(choice_pictures.size(), nullptr);
        for (size_t i = 0; i < choice_pictures.size(); ++i) {
            const SpartanPng::Image& picture = choice_pictures[i];
            if (picture.rgba.empty()) {
                continue;
            }
            ImTextureData* tex = IM_NEW(ImTextureData)();
            tex->Create(ImTextureFormat_RGBA32, picture.width, picture.height);
            std::memcpy(tex->GetPixels(), picture.rgba.data(), picture.rgba.size());
            ImGui::RegisterUserTexture(tex);
            choice_textures[i] = tex;
        }
        choice_pictures.clear();
    }
    std::erase_if(choice_retired, [](ImTextureData* tex) {
        if (tex->Status != ImTextureStatus_Destroyed) {
            return false;
        }
        ImGui::UnregisterUserTexture(tex);
        IM_DELETE(tex);
        return true;
    });
    choice_retiring = !choice_retired.empty();
}

// The save list takes the keys and buttons that move and confirm; the rest stays with the game
// (held neutral by CapturesInput).
bool HandleChoiceEvent(const SDL_Event& event) {
    int move = 0, finish = 0; // finish: 1 accept, 2 cancel
    if (event.type == SDL_EVENT_KEY_DOWN) {
        const SDL_Keycode key = event.key.key;
        move = key == SDLK_UP || key == SDLK_W ? -1 : key == SDLK_DOWN || key == SDLK_S ? 1 : 0;
        finish = key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE ? 1
                 : key == SDLK_ESCAPE || key == SDLK_BACKSPACE                   ? 2
                                                                                 : 0;
    } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        const u8 button = event.gbutton.button;
        move = button == SDL_GAMEPAD_BUTTON_DPAD_UP ? -1 : button == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? 1 : 0;
        finish = button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : button == SDL_GAMEPAD_BUTTON_EAST ? 2 : 0;
    } else {
        return event.type == SDL_EVENT_KEY_UP || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP;
    }
    const int count = int(choice_items.size());
    if (move && count) {
        choice_index = (choice_index + move + count) % count;
    }
    if (finish) {
        choice_result = finish == 1 && count ? choice_index : -2;
        choice_active = false;
        RetireChoiceTextures();
    }
    return true;
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized || !overlay_context) {
        return false;
    }
    ScopedOverlayContext context(overlay_context);
#ifdef GOW3_EMBEDDED_HOST
    if (host_exit_menu == 1 || host_exit_menu == 2) {
        if (host_exit_menu == 1 && (choice_active || text_entry_active)) {
            host_exit_menu=0; host_exit_drawn=false;
        } else {
            if (host_exit_menu == 1 && host_exit_drawn && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) host_exit_menu=0;
                else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) host_exit_menu=2;
            }
            return true;
        }
    }
    if (HostExitDiscardOffered() && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
        event.gbutton.button == SDL_GAMEPAD_BUTTON_NORTH) {
        host_exit_discard=true;
        return true;
    }
#endif
#ifdef GOW3_EMBEDDED_HOST
    if (loading_skip == 1 && !choice_active) {
        if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) loading_skip = 2;
        return true;
    }
#endif
    if (choice_active && !menu_open) {
        return HandleChoiceEvent(event);
    }
    if (host_owns_menu.load(std::memory_order_acquire)) return false;
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        static const bool capture_key = [] {
            const char* env = std::getenv("SPARTAN_FRAME_CAPTURE_KEY");
            return env && *env == '1';
        }();
        if (event.key.key == SDLK_F9) {
            if (down && !event.key.repeat) {
                CycleEngineFps();
            }
            return true;
        }
        if (event.key.key == SDLK_F12) {
            if (down && !event.key.repeat) {
                VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            }
            return true;
        }
        if (down && !event.key.repeat && capture_key && event.key.key == SDLK_F11) {
            Vulkan::FrameCapture::Request();
            return true;
        }
        if (down && !event.key.repeat &&
            (event.key.key == SDLK_INSERT || (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(event.key.key == SDLK_INSERT ? !is_open : false);
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        // R3+L2 opens the menu: L3+R3 is a game action.
        if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
            if (down && l2_down) {
                SetOpen(!is_open);
                return true;
            }
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
            const bool down = event.gaxis.value > 16000;
            if (down && !l2_down && r3_down) {
                l2_down = true;
                SetOpen(!is_open);
                return true;
            }
            l2_down = down;
        }
        return false;
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

// After "Apply and restart", the new options are kept once the game has shown about ten
// seconds of frames after loading (run.py restores the previous ones otherwise).
void ConfirmRestart() {
    static u32 frames = 0;
    auto& s = SpartanSettings::Get();
    if (!s.restart_unconfirmed || loading || ++frames < 600) {
        return;
    }
    s.restart_unconfirmed = false;
    SpartanSettings::Save();
    std::puts("Settings: graphics options confirmed after restart");
}

void SetBackgroundLoading(u32 done, u32 total) {
    background_done = done;
    background_total = total;
}

void SetLoading(bool active, u32 done, u32 total) {
    loading_done = done;
    loading_total = total;
    loading = active;
}
#ifdef GOW3_EMBEDDED_HOST
void SetStarting(bool active) {
    if (starting.exchange(active) && !active) std::puts("Embedded: first game frame presented");
}
bool Starting() { return starting; }
bool SetLoadingArt(const unsigned char* data, size_t size) {
    SpartanPng::Image picture;
    if (!SpartanPng::DecodeRgba(data, size, picture) || picture.width < 640) return false;
    std::scoped_lock lock{imgui_mutex};
    art_picture = std::move(picture);
    art_held = true;
    return true;
}
const char* HostText(const char* pt, const char* es, const char* en) {
    const char* language = std::getenv("SPARTAN_HOST_LANG");
    return language && !std::strcmp(language, "pt") ? pt : language && !std::strcmp(language, "es") ? es : en;
}
void SetLoadingSkippable(bool skippable) { loading_skip = skippable ? 1 : 0; }
bool LoadingSkipRequested() { return loading_skip == 2; }
#endif
void SetLoadingLabel(const std::string& label) {
    std::scoped_lock lock{imgui_mutex};
    loading_label = label;
}

bool Visible() {
    if (host_owns_menu.load(std::memory_order_acquire))
        return initialized && (loading || SpartanSettings::Get().show_fps ||
#ifdef GOW3_EMBEDDED_HOST
                               starting || art_held ||
#endif
                               text_entry_active || choice_active || choice_retiring
#ifdef GOW3_EMBEDDED_HOST
                               || host_exit_menu != 0
#endif
        );
    const auto& s = SpartanSettings::Get();
    return initialized && (loading || background_total || menu_open || text_entry_active || choice_active ||
#ifdef GOW3_UWP
                           Gow3Uwp::Overlay::Visible() ||
#endif
                           choice_retiring || s.show_fps || NoticeActive() ||
                           (s.actor_watch_supported && s.enemy_health_bar));
}

bool CapturesInput() {
    return menu_open || text_entry_active || choice_active
#ifdef GOW3_EMBEDDED_HOST
        || host_exit_menu == 1 || host_exit_menu == 2 || loading_skip == 1
#endif
        ;
}

void BeginChoice(const std::string& title, const std::vector<std::string>& items,
                 std::vector<SpartanPng::Image> pictures, int focus) {
    std::scoped_lock lock{imgui_mutex};
    RetireChoiceTextures();
    choice_pictures = std::move(pictures);
    choice_pictures.resize(items.size());
    choice_title = title;
    choice_items = items;
    choice_index = focus >= 0 && focus < int(items.size()) ? focus : 0;
    choice_result = -1;
    choice_active = true;
}

int PollChoice() {
    return choice_result;
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    // Present interval for the FPS readout (measured also while nothing is drawn).
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
    }
    if (!host_owns_menu.load(std::memory_order_acquire)) ConfirmRestart();
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    if (!initialized || !overlay_context) return;
    ScopedOverlayContext context(overlay_context);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

#ifdef GOW3_EMBEDDED_HOST
    if (art_held) {
        if (loading || starting) {
            if (!art_picture.rgba.empty()) {
                art_texture = IM_NEW(ImTextureData)();
                art_texture->Create(ImTextureFormat_RGBA32, art_picture.width, art_picture.height);
                std::memcpy(art_texture->GetPixels(), art_picture.rgba.data(), art_picture.rgba.size());
                ImGui::RegisterUserTexture(art_texture);
                art_picture = {};
            }
        } else if (art_texture) {
            // The game draws now. Freed the way a closed save list's pictures are.
            art_texture->WantDestroyNextFrame = true;
            choice_retired.push_back(art_texture);
            choice_retiring = true;
            art_texture = nullptr;
            art_held = false;
        } else {
            art_picture = {}; // It came too late.
            art_held = false;
        }
    }
#endif
    UpdateChoiceTextures();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (!host_owns_menu.load(std::memory_order_acquire)) {
#ifdef GOW3_UWP
        Gow3Uwp::Overlay::Render(*overlay_instance);
#endif
        if (loading) {
            LoadingScreen();
        }
        if (menu_open) {
            Menu();
        }
        if (SpartanSettings::Get().show_fps && !menu_open) {
            FpsCounter();
        }
        if (NoticeActive()) {
            Notice();
        }
        if (!loading && !menu_open) {
            HealthDisplay();
        }
        if (background_total && !loading && !menu_open) {
            BackgroundLoading();
        }
    } else {
        // The host owns the menus, but only the motor can tell the player that a
        // first start is preparing shaders and not frozen. The performance
        // readout follows the host's own setting (SPARTAN_HOST_HUD).
        if (loading
#ifdef GOW3_EMBEDDED_HOST
            || (starting && !choice_active)
#endif
        ) {
            LoadingScreen();
        } else if (SpartanSettings::Get().show_fps) {
            FpsCounter();
        }
    }
#ifdef GOW3_EMBEDDED_HOST
    if (host_exit_menu == 1 && (choice_active || text_entry_active)) {
        host_exit_menu=0; host_exit_drawn=false;
    }
    if (host_exit_menu != 0) {
        HostExitScreen(host_exit_menu);
        if (host_exit_menu == 1) host_exit_drawn=true;
    }
#endif
    if (text_entry_active && 
#ifdef GOW3_EMBEDDED_HOST
        host_exit_menu != 2 &&
#endif
        true) {
        TextEntryBox();
    }
    if (choice_active && !menu_open
#ifdef GOW3_EMBEDDED_HOST
        && host_exit_menu != 2
#endif
    ) {
        ChoiceBox();
    }
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace SpartanOverlay
