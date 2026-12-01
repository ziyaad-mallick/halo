// Shared colour tokens for every Halo surface (dock, cluster, labels,
// previews, launcher, Control Center, notifications).
//
// Follows the Windows app mode (Settings > Personalization > Colors): light is
// frosted white glass, dark ink, a hairline outer edge and a soft shadow; dark
// is near-black neutral glass (#0B0B0D@78%) with faint white cards; text stays at WCAG AA or better. HALO_THEME=light|dark overrides, then settings.ini's
// [general] theme and accent. Refresh() re-reads them after settings::Reload(); P() always returns the
// same object, so a `const auto& pal = P()` kept across a Refresh() sees the new colours.
#pragma once
#include <windows.h>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <d2d1.h>
#include <winrt/Windows.UI.h>
#include "settings.h"

namespace halo::theme {

struct Argb { uint8_t a, r, g, b; };

struct Palette {
    // Glass: blur radius over the backdrop, then a tint layer, then a noise film.
    float blur;
    Argb tint;          // the frost layer over the blurred backdrop
    float noise;        // noise opacity
    Argb rimTop, rimMid, rimLow, rimBottom;  // inner rim gradient stops (0, .35, .7, 1)
    Argb edge;          // 1px outer hairline that separates glass from a light wallpaper
    Argb shadow;        // drop shadow colour (alpha = strength)
    float shadowBlur, shadowY;

    // Ink, as D2D float RGBA.
    D2D1_COLOR_F text, textSoft, dim, faint;
    D2D1_COLOR_F accent, onAccent;
    D2D1_COLOR_F fill;        // resting tile / chip fill
    D2D1_COLOR_F fillHover;   // hovered tile
    D2D1_COLOR_F fillPress;
    D2D1_COLOR_F line;        // hairline separators inside panels
    D2D1_COLOR_F off;         // inactive round toggle
    Argb divider;             // dock dividers
    Argb dot;                 // running-app dot
    Argb veil;                // full-screen dim behind the launcher
    D2D1_COLOR_F labelBg, labelRim, labelText;
    Argb hover, press;        // the highlight that glides between controls, and its stronger pressed state
    D2D1_COLOR_F muted;       // secondary text: `dim` on dark glass, `textSoft` on light (dim reads 3.6:1 there)
    D2D1_COLOR_F sliderFill;  // the filled part of a thick slider
    D2D1_COLOR_F iconPlate;   // the plate behind a transparent app logo
    D2D1_COLOR_F wash;        // a subtle wash over glass: scale its alpha with A() / Wash()
    D2D1_COLOR_F tileEdge;    // a tile's hairline edge; set by Refresh() from the contrast setting (none at "soft")
};

// The glass a surface builds: the palette's tint scaled by the surface's opacity (66 % = as designed, so a
// light theme keeps its own stronger frost) with the surface's tint colour, if it has one.
// `blur` is carried for completeness: the backdrop is DWM's host backdrop, whose blur radius is not ours to set.
struct GlassStyle {
    Argb tint;
    float blur;
};

namespace detail {
inline bool g_have = false, g_dark = true;
inline Palette& Cur() { static Palette p{}; return p; }  // constant-initialised: safe to reference at static init

inline const Palette& Base(bool dark) {
    static const Palette light{
        40.0f, {0xD6, 0xF8, 0xF8, 0xFB}, 0.018f,
        {0xCC, 0xFF, 0xFF, 0xFF}, {0x40, 0xFF, 0xFF, 0xFF}, {0x18, 0xFF, 0xFF, 0xFF}, {0x50, 0xFF, 0xFF, 0xFF},
        {0x1C, 0x00, 0x00, 0x00}, {0x2E, 0x00, 0x00, 0x00}, 28.0f, 8.0f,
        {0.11f, 0.11f, 0.12f, 0.92f}, {0.11f, 0.11f, 0.12f, 0.80f}, {0.11f, 0.11f, 0.12f, 0.52f}, {0.11f, 0.11f, 0.12f, 0.26f},
        {0x12 / 255.0f, 0x85 / 255.0f, 0x7B / 255.0f, 1.0f}, {1, 1, 1, 1},  // accent: dark teal #12857B (#0F766E read as off on dark glass)
        {1, 1, 1, 0.72f}, {1, 1, 1, 0.90f}, {0, 0, 0, 0.06f},
        {0, 0, 0, 0.08f},
        {0, 0, 0, 0.07f},
        {0x24, 0x00, 0x00, 0x00}, {0xB0, 0x1D, 0x1D, 0x1F}, {0x38, 0xF2, 0xF2, 0xF5},
        {1, 1, 1, 0.86f}, {0, 0, 0, 0.10f}, {0.11f, 0.11f, 0.12f, 0.92f},
        {0x12, 0x00, 0x00, 0x00}, {0x24, 0x00, 0x00, 0x00},
        {0.11f, 0.11f, 0.12f, 0.80f}, {1, 1, 1, 1.0f}, {1, 1, 1, 0.85f}, {0, 0, 0, 0.5f},
    };
    static const Palette darkP{
        40.0f, {0xC8, 0x0B, 0x0B, 0x0D}, 0.02f,  // near-black neutral glass: #0B0B0D at 78%
        {0x60, 0xFF, 0xFF, 0xFF}, {0x14, 0xFF, 0xFF, 0xFF}, {0x08, 0xFF, 0xFF, 0xFF}, {0x20, 0xFF, 0xFF, 0xFF},
        {0x00, 0x00, 0x00, 0x00}, {0x66, 0x00, 0x00, 0x00}, 28.0f, 10.0f,  // a shadow in dark too, or panels melt into bright windows
        {1, 1, 1, 0.96f}, {1, 1, 1, 0.88f}, {1, 1, 1, 0.72f}, {1, 1, 1, 0.34f},
        {0x14 / 255.0f, 0xA3 / 255.0f, 0x94 / 255.0f, 1.0f}, {1, 1, 1, 1},  // teal #14A394: #12857B went muddy on dark glass
        {1, 1, 1, 0.065f}, {1, 1, 1, 0.11f}, {1, 1, 1, 0.04f},
        {1, 1, 1, 0.08f},
        {1, 1, 1, 0.14f},
        {0x33, 0xFF, 0xFF, 0xFF}, {0xFF, 0xFF, 0xFF, 0xFF}, {0xB0, 0x0E, 0x0E, 0x10},
        {0x0E / 255.0f, 0x0E / 255.0f, 0x10 / 255.0f, 0.90f}, {1, 1, 1, 0.16f}, {1, 1, 1, 0.95f},
        {0x22, 0xFF, 0xFF, 0xFF}, {0x38, 0xFF, 0xFF, 0xFF},
        {1, 1, 1, 0.72f}, {1, 1, 1, 0.94f}, {1, 1, 1, 0.10f}, {1, 1, 1, 1.0f},
    };
    return dark ? darkP : light;
}

inline bool SystemDark() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light == 0;
}
}  // namespace detail

// Re-reads the theme override and accent from settings::Get() (call after settings::Reload()).
inline void Refresh() {
    auto const& cfg = halo::settings::Get();
    wchar_t v[16] = {};
    bool dark;
    if (GetEnvironmentVariableW(L"HALO_THEME", v, 16)) dark = _wcsicmp(v, L"dark") == 0;  // tests
    else if (cfg.theme != halo::settings::Theme::System) dark = cfg.theme == halo::settings::Theme::Dark;
    else dark = detail::SystemDark();
    Palette p = detail::Base(dark);
    if (cfg.accent != 0x14A394)  // the default keeps each theme's own teal
        p.accent = {((cfg.accent >> 16) & 0xFF) / 255.0f, ((cfg.accent >> 8) & 0xFF) / 255.0f, (cfg.accent & 0xFF) / 255.0f, 1.0f};
    // Contrast: 0 soft (flat tiles, no edge: the original look), 1 clear (default: firmer tiles with a hairline edge,
    // so boxes read over a bright window), 2 high (stronger fills, edges, separators and secondary text).
    const int k = std::clamp(cfg.contrast, 0, 2), g = std::clamp(cfg.glass, 0, 3);
    constexpr float kFillDark[] = {0.065f, 0.09f, 0.14f}, kFillLight[] = {0.72f, 0.80f, 0.92f}, kEdge[] = {0.0f, 0.09f, 0.20f};
    if (dark) {
        p.fill.a = kFillDark[k];
        p.fillHover.a = kFillDark[k] + 0.045f;
        p.tileEdge = {1, 1, 1, kEdge[k]};
    } else {
        p.fill.a = kFillLight[k];
        p.fillHover.a = std::min(1.0f, kFillLight[k] + 0.18f);
        p.tileEdge = {0, 0, 0, kEdge[k] * 0.75f};
    }
    if (k == 2) {
        p.line.a = std::min(1.0f, p.line.a * 1.8f);
        p.dim.a = std::max(p.dim.a, dark ? 0.84f : 0.72f);
        p.textSoft.a = std::max(p.textSoft.a, 0.92f);
        p.faint.a = std::min(1.0f, p.faint.a * 1.4f);
        p.muted = dark ? p.dim : p.textSoft;
        p.edge.a = std::max<uint8_t>(p.edge.a, 0x40);
    }
    // Glass: 0 clear (more of the desktop shows through, a brighter rim), 1 frosted (as designed), 2 solid (nearly
    // opaque and grain-free: the most legible, and the calmest over busy wallpapers), 3 liquid (the thinnest frost
    // over a more saturated backdrop, with a lit bezel and rim from liquid.h, which replace the gradient rim).
    constexpr float kTint[] = {0.82f, 1.0f, 1.25f, 0.62f};
    p.tint.a = static_cast<uint8_t>(std::min(0xF4L, std::lround(p.tint.a * kTint[g])));
    if (g == 0) p.rimTop.a = static_cast<uint8_t>(std::min(255L, std::lround(p.rimTop.a * 1.4)));
    if (g == 3) p.rimTop.a = p.rimMid.a = p.rimLow.a = p.rimBottom.a = 0;
    if (g == 2) p.noise = 0;
    detail::Cur() = p;
    detail::g_dark = dark;
    detail::g_have = true;
}

inline bool Dark() {
    if (!detail::g_have) Refresh();
    return detail::g_dark;
}

inline const Palette& P() {
    if (!detail::g_have) Refresh();
    return detail::Cur();
}

inline GlassStyle Glass(halo::settings::Surface const& g) {
    auto const& p = P();
    Argb t = p.tint;
    t.a = static_cast<uint8_t>(std::min(255L, std::lround(p.tint.a * g.opacity / 66.0)));
    if (g.hasTint) { t.r = (g.tint >> 16) & 0xFF; t.g = (g.tint >> 8) & 0xFF; t.b = g.tint & 0xFF; }
    return {t, static_cast<float>(g.blur)};
}

// A tile's edge: a hairline just inside the rounded rect `rr`, `hair` thick in the target's units (1 device px:
// 1 / scale when the target draws in logical px). Nothing at "soft" contrast.
inline void TileEdge(ID2D1RenderTarget* rt, D2D1_ROUNDED_RECT rr, float hair) {
    const D2D1_COLOR_F c = P().tileEdge;
    if (c.a <= 0) return;
    winrt::com_ptr<ID2D1SolidColorBrush> b;
    if (FAILED(rt->CreateSolidColorBrush(c, b.put()))) return;
    const float h = hair / 2;
    rr.rect = {rr.rect.left + h, rr.rect.top + h, rr.rect.right - h, rr.rect.bottom - h};
    rr.radiusX = std::max(0.0f, rr.radiusX - h);
    rr.radiusY = std::max(0.0f, rr.radiusY - h);
    rt->DrawRoundedRectangle(rr, b.get(), hair);
}

// Muted text (captions, hints): `dim` on dark glass; on light glass `dim` is 3.6:1, so the soft ink (4.5:1 or better).
inline D2D1_COLOR_F Muted() { auto const& p = P(); return Dark() ? p.dim : p.textSoft; }
// A slider: a white fill over the `off` track in both themes, with near-black ink for the glyph that sits on the fill.
inline D2D1_COLOR_F SliderFill() { return {1, 1, 1, 1}; }
inline D2D1_COLOR_F SliderOnFill() { return {0.11f, 0.11f, 0.12f, 0.92f}; }
// A menu raised over Start: a frost over the backdrop (its alpha), then a lighter sheet.
inline uint8_t MenuVeilAlpha() { return Dark() ? 0xB0 : 0xD8; }
inline Argb MenuSheet() { return Dark() ? Argb{0x1A, 0xFF, 0xFF, 0xFF} : Argb{0x70, 0xFF, 0xFF, 0xFF}; }
inline uint8_t MenuShadowAlpha() { return 0x70; }

inline winrt::Windows::UI::Color C(Argb c) { return winrt::Windows::UI::ColorHelper::FromArgb(c.a, c.r, c.g, c.b); }
inline D2D1_COLOR_F A(D2D1_COLOR_F c, float alpha) { c.a *= alpha; return c; }
// A wash over glass at `alpha` (as designed for dark): white in dark, half as strong ink in light.
inline D2D1_COLOR_F Wash(float alpha) { return A(P().wash, alpha); }


// A tonal palette from the accent: tinted surfaces instead of neutral grey. `tint1` / `tint2` are the accent at low
// alpha (resting tile, resting badge); `pc` is the "primary container" an ON tile is filled with, and `onpc` the ink on it.
struct Tonal { D2D1_COLOR_F tint1, tint2, pc, onpc; };
inline Tonal TonalNow() {
    const auto a = P().accent;
    auto mix = [](D2D1_COLOR_F c, float k, float t) { return D2D1::ColorF(c.r + (k - c.r) * t, c.g + (k - c.g) * t, c.b + (k - c.b) * t, 1.0f); };
    Tonal t;
    const bool dark = Dark();
    t.tint1 = D2D1::ColorF(a.r, a.g, a.b, dark ? 0.15f : 0.11f);
    t.tint2 = D2D1::ColorF(a.r, a.g, a.b, dark ? 0.26f : 0.19f);
    t.pc = dark ? mix(a, 1.0f, 0.55f) : mix(a, 0.0f, 0.12f);
    t.onpc = dark ? mix(a, 0.0f, 0.82f) : D2D1::ColorF(1, 1, 1, 1);
    return t;
}

}  // namespace halo::theme
