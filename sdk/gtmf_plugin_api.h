#pragma once
#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// Graviteam Tactics: Mius-Front — Universal Plugin SDK (ABI v1)
//
// Drop your compiled plugin DLL into `gtmf_plugins/<your_mod>/` (or package it
// in a .zip with `"kind": "plugin"` in `gtmf_mod.json`).
// GTMF Mod Manager automatically deploys the `dbghelp.dll` plugin loader when
// any plugin mod is enabled, and calls your optional `gtmf_plugin_init` export.
//
// Zero proxy-DLL boilerplate. Zero slot collisions. Works in both SP and Co-op!
// ============================================================================

constexpr uint32_t GTMF_LOADER_ABI_V1 = 1;
constexpr uint32_t GTMF_PLUGIN_ABI_V1 = 1;

struct GtmfPluginLoaderInfoV1 {
    uint32_t    abi_version;      // GTMF_LOADER_ABI_V1
    const char* loader_version;   // e.g. "1.4.0"
    const wchar_t* game_dir;      // Absolute path to game root
    const wchar_t* plugin_dir;    // Absolute path to this plugin's directory
    void (*log_info)(const char* plugin_name, const char* message);
};

// Optional export in your plugin DLL (called once on a background loader thread after LoadLibrary):
//   extern "C" __declspec(dllexport) void __cdecl gtmf_plugin_init(const GtmfPluginLoaderInfoV1* info);
using GtmfPluginInitFn = void(__cdecl*)(const GtmfPluginLoaderInfoV1*);

// Optional Co-op Host ABI v1 (exposed by dinput8.dll when gtmf-coop is enabled)
struct GtmfOverlayDrawV1 {
    void (*push_rect)(float x, float y, float w, float h, float r, float g, float b, float a);
    void (*push_border)(float x, float y, float w, float h, float thick, float r, float g, float b, float a);
    void (*push_line)(float x0, float y0, float x1, float y1, float thick, float r, float g, float b, float a);
    void (*push_tri)(float x0, float y0, float x1, float y1, float x2, float y2, float r, float g, float b, float a);
    void (*push_ring)(float cx, float cy, float rad, float thick, int segs, float r, float g, float b, float a);
    void (*push_text)(float x, float y, float scale, const char* text, float r, float g, float b, float a);
    void (*push_text_centered)(float x, float y, float w, float h, float scale, const char* text, float r, float g, float b, float a);
    void (*push_pill_tag)(float cx, float cy, float scale, const char* text, float ar, float ag, float ab, float a);
    bool (*project_world)(float wx, float wy, float wz, float* out_sx, float* out_sy);
    bool (*ui_button)(float x, float y, float w, float h, const char* label, float scale,
                      float ar, float ag, float ab, bool active, bool disabled, float alpha);
    void (*show_toast)(const char* msg);
    void (*close_menu)();
    float screen_w;
    float screen_h;
};

struct GtmfPluginCallbacksV1 {
    uint32_t    abi_version;   // GTMF_PLUGIN_ABI_V1
    uint32_t    event_magic;   // 4-byte magic prefix for custom lockstep events (0 if unused)
    const char* name;          // Short display name

    void (*on_battle_init)(uintptr_t adv_game_base);
    void (*on_frame_update)(void* intereff, bool battle_started, bool coop_active, bool menu_open, bool window_focused);
    void (*on_sim_tick)(void* intereff, uint32_t phys_ms, bool coop_active);
    void (*on_committed_event)(void* intereff, const uint8_t* data, uint32_t len);
    void (*on_render_world_overlay)(const GtmfOverlayDrawV1* draw, bool is_tacgame);
    float (*on_render_battle_tab)(const GtmfOverlayDrawV1* draw, float x, float y, float w, float alpha,
                                  bool is_tacgame, bool battle_started);
};

struct GtmfCoopHostApiV1 {
    uint32_t abi_version; // GTMF_PLUGIN_ABI_V1
    bool (*register_plugin)(const GtmfPluginCallbacksV1* cb);
    bool (*is_lockstep_active)();
    bool (*is_tacgame)();
    bool (*is_battle_phase_started)();
    void (*emit_lockstep_event)(const uint8_t* data, uint32_t len);
    void* (*get_real_foreground_window)();
};

using GtmfCoopGetPluginApiFn = const GtmfCoopHostApiV1* (__cdecl*)();

#ifdef _WIN32
// Helper: returns the active gtmf-coop host API if gtmf-coop is loaded, or nullptr in standalone SP.
inline const GtmfCoopHostApiV1* gtmf_try_get_coop_api() {
    HMODULE h = GetModuleHandleA("dinput8.dll");
    if (!h) return nullptr;
    auto fn = reinterpret_cast<GtmfCoopGetPluginApiFn>(GetProcAddress(h, "gtmf_coop_get_plugin_api"));
    if (!fn) return nullptr;
    const GtmfCoopHostApiV1* api = fn();
    if (!api || api->abi_version != GTMF_PLUGIN_ABI_V1) return nullptr;
    return api;
}
#endif
