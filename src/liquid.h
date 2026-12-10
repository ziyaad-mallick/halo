// Liquid glass ([general] glass = 3), after Glisse (github.com/0kzh/glisse, MIT), an implementation of Apple's
// Liquid Glass for the web.
//
// Glisse bends what sits under the glass with an SVG displacement map, lights the rim from one direction, and keeps
// the frost thin so the desktop shows through. Windows.UI.Composition refuses the bending part: a DisplacementMap
// effect fails with "Unsupported effect type", and a backdrop brush "cannot be transformed" (both probed on Windows 11
// 26300). What it does allow is kept:
//   - vibrancy: the host backdrop through a colour matrix that lifts saturation, as glass concentrates colour;
//   - the bezel: a band just inside the rim where the backdrop is brighter still, fading inwards, which reads as the
//     light a curved edge gathers (Glisse's `depth` band) though nothing moves;
//   - the specular rim: a 1.5 px edge lit from the top left, with a weaker answer on the bottom right, plus a soft
//     inner glow, instead of the flat top-to-bottom gradient.
// Both drawn layers are a nine-grid over a small surface: a rounded rect's edge has one normal along each straight
// side, so stretching the sides keeps the lighting exact at any panel size.
#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <utility>
#include <vector>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.UI.Composition.h>
#include "effects.h"
#include "settings.h"
#include "theme.h"

#ifndef HALO_COMPOSITION_INTEROP_DEFINED
#define HALO_COMPOSITION_INTEROP_DEFINED
struct ICompositionDrawingSurfaceInterop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE BeginDraw(RECT const* updateRect, REFIID iid, void** updateObject, POINT* offset) = 0;
    virtual HRESULT STDMETHODCALLTYPE EndDraw() = 0;
    virtual HRESULT STDMETHODCALLTYPE Resize(SIZE size) = 0;
    virtual HRESULT STDMETHODCALLTYPE Scroll(RECT const* scrollRect, RECT const* clipRect, int dx, int dy) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResumeDraw() = 0;
    virtual HRESULT STDMETHODCALLTYPE SuspendDraw() = 0;
};
__CRT_UUID_DECL(ICompositionDrawingSurfaceInterop, 0xFD04E6E3, 0xFE0C, 0x4C3C, 0xAB, 0x19, 0xA0, 0x76, 0x01, 0xA5, 0x76, 0xEE)
#endif

namespace halo::liquid {

namespace wuc = winrt::Windows::UI::Composition;

inline bool On() { return halo::settings::Get().glass == 3; }

// The colour matrix for saturation `k` (Rec. 709 luma), with every channel scaled by `gain` and lifted by `lift`.
inline winrt::Windows::Foundation::IInspectable Matrix(float k, float gain, float lift) {
    const float r = 0.2126f * (1 - k), g = 0.7152f * (1 - k), b = 0.0722f * (1 - k);
    // D2D's 5x4 matrix, row-major: rows are the input R, G, B, A and the offset; columns the output R, G, B, A.
    float m[20] = {(r + k) * gain, r * gain,       r * gain,       0,
                   g * gain,       (g + k) * gain, g * gain,       0,
                   b * gain,       b * gain,       (b + k) * gain, 0,
                   0,              0,              0,              1,
                   lift,           lift,           lift,           0};
    return winrt::Windows::Foundation::PropertyValue::CreateSingleArray(m);
}

// The host backdrop (already blurred by DWM) through a colour matrix, optionally blurred further by `blur` px
// (stddev) so busy content behind the glass (text, album grids) melts into colour instead of reading through.
inline wuc::CompositionBrush Graded(wuc::Compositor const& comp, float saturation, float gain, float lift, float blur = 0) {
    using winrt::Windows::Foundation::PropertyValue;
    wge::IGraphicsEffectSource src = wuc::CompositionEffectSourceParameter(L"bg");
    if (blur > 0) src = winrt::make<halo::GaussianBlurEffect>(src, blur);
    auto fx = winrt::make<halo::Effect>(
        CLSID_D2D1ColorMatrix,
        std::vector<winrt::Windows::Foundation::IInspectable>{Matrix(saturation, gain, lift), PropertyValue::CreateUInt32(1),
                                                              PropertyValue::CreateBoolean(true)},
        std::vector<wge::IGraphicsEffectSource>{src});
    auto brush = comp.CreateEffectFactory(fx).CreateBrush();
    brush.SetSourceParameter(L"bg", comp.CreateHostBackdropBrush());
    return brush;
}

// The glass's backdrop: plain in every look but liquid, where it is more saturated.
inline wuc::CompositionBrush Backdrop(wuc::Compositor const& comp, bool liquid = On(), float blur = 0) {
    if (!liquid) return comp.CreateHostBackdropBrush();
    try {
        return Graded(comp, 1.45f, 1.0f, 0.0f, blur);
    } catch (...) {
        return comp.CreateHostBackdropBrush();
    }
}

// A nine-grid surface for a rounded rect of corner `radius` px: `alpha(dist, nx, ny)` for each pixel, where `dist` is
// how far inside the edge it lies (px) and (nx, ny) the outward normal there. Premultiplied white.
// `maxHalfExtent` (<= min(w, h) / 2) keeps 2 * inset < min(w, h) on tight stadium capsules and circles.
template <class F>
wuc::CompositionNineGridBrush RingBrush(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev, float radius,
                                        float reach, float maxHalfExtent, F alpha) {
    const float limit = maxHalfExtent > 0 ? std::max(1.0f, maxHalfExtent - 1.0f) : 1e6f;
    const float effRadius = std::min(radius, limit);
    const float effReach = std::min(reach, limit);
    const int inset = maxHalfExtent > 0
        ? std::max(1, static_cast<int>(std::floor(std::max(effRadius, effReach))))
        : static_cast<int>(std::ceil(std::max(effRadius, effReach))) + 1;
    const int n = 2 * inset + 2;
    std::vector<uint32_t> px(static_cast<size_t>(n) * n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = x + 0.5f, fy = y + 0.5f;
            // In a corner square, the corner's centre gives the normal and the distance to the edge; elsewhere the
            // nearest straight side does.
            const float cx = std::clamp(fx, effRadius, n - effRadius), cy = std::clamp(fy, effRadius, n - effRadius);
            float dx = fx - cx, dy = fy - cy, dist, nx, ny;
            if (dx != 0 && dy != 0) {
                const float len = std::sqrt(dx * dx + dy * dy);
                dist = effRadius - len;
                nx = dx / len; ny = dy / len;
            } else {
                const float l = fx, r = n - fx, t = fy, b = n - fy;
                dist = std::min({l, r, t, b});
                nx = dist == l ? -1.0f : dist == r ? 1.0f : 0.0f;
                ny = nx != 0 ? 0.0f : dist == t ? -1.0f : 1.0f;
            }
            float a = dist < 0 ? 0.0f : std::clamp(alpha(dist, nx, ny), 0.0f, 1.0f);
            const uint32_t v = static_cast<uint32_t>(std::lround(a * 255));
            px[static_cast<size_t>(y) * n + x] = v << 24 | v << 16 | v << 8 | v;
        }
    auto surface = gdev.CreateDrawingSurface({static_cast<float>(n), static_cast<float>(n)},
                                             winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                             winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
    if (!surface) throw winrt::hresult_error(E_POINTER, L"empty drawing surface");
    auto interop = surface.as<ICompositionDrawingSurfaceInterop>();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    POINT offset{};
    winrt::check_hresult(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &offset));
    try {
        dc->Clear(D2D1::ColorF(0, 0.0f));
        winrt::com_ptr<ID2D1Bitmap> bitmap;
        auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::check_hresult(dc->CreateBitmap(D2D1::SizeU(n, n), px.data(), n * 4, &props, bitmap.put()));
        auto dest = D2D1::RectF(static_cast<float>(offset.x), static_cast<float>(offset.y), static_cast<float>(offset.x + n),
                                static_cast<float>(offset.y + n));
        dc->DrawBitmap(bitmap.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
    } catch (...) {
        interop->EndDraw();
        throw;
    }
    winrt::check_hresult(interop->EndDraw());
    auto sb = comp.CreateSurfaceBrush(surface);
    sb.Stretch(wuc::CompositionStretch::Fill);
    auto grid = comp.CreateNineGridBrush();
    grid.Source(sb);
    grid.SetInsets(static_cast<float>(inset));
    grid.IsCenterHollow(false);
    return grid;
}

template <class F>
wuc::CompositionNineGridBrush RingBrush(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev, float radius,
                                        float reach, F alpha) {
    return RingBrush(comp, gdev, radius, reach, 0.0f, std::move(alpha));
}

// The bezel and the specular rim for glass of corner `radius` px at `scale` (device px per logical px), sized
// relative to their parent. Empty unless the look is liquid. Insert it above the tint and noise, below the content.
inline wuc::ContainerVisual Layer(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev, float radius, float scale) {
    if (!On() || !gdev) return nullptr;
    auto layer = comp.CreateContainerVisual();
    layer.RelativeSizeAdjustment({1, 1});
    const bool dark = halo::theme::Dark();
    const float depth = 14 * scale;  // the bezel band

    // Bezel: a brighter, more saturated copy of the backdrop, strongest at the rim.
    try {
        auto mask = comp.CreateMaskBrush();
        mask.Source(Graded(comp, 1.7f, dark ? 1.35f : 1.12f, dark ? 0.03f : 0.05f));
        mask.Mask(RingBrush(comp, gdev, radius, depth, [&](float d, float, float) {
            const float t = 1 - d / depth;
            return t <= 0 ? 0.0f : 0.85f * t * t;
        }));
        auto bezel = comp.CreateSpriteVisual();
        bezel.RelativeSizeAdjustment({1, 1});
        bezel.Brush(mask);
        layer.Children().InsertAtTop(bezel);
    } catch (...) {}

    // Specular rim: light from the top left (and a weaker bounce from the bottom right) on a 1.5 px edge, with a
    // faint glow inside it.
    try {
        const float lx = -0.70710678f, ly = -0.70710678f, edge = 1.5f * scale, glow = 7 * scale;
        auto rim = comp.CreateSpriteVisual();
        rim.RelativeSizeAdjustment({1, 1});
        rim.Brush(RingBrush(comp, gdev, radius, glow, [&](float d, float nx, float ny) {
            const float dot = nx * lx + ny * ly;
            const float lit = 0.24f + 0.76f * std::pow(std::max(0.0f, dot), 1.6f) + 0.5f * std::pow(std::max(0.0f, -dot), 2.0f);
            const float line = d < edge ? 1.0f : std::max(0.0f, 1 - (d - edge));  // 1 px antialiased fall-off
            const float g = std::max(0.0f, 1 - d / glow);
            return lit * (line * (dark ? 0.66f : 0.9f) + g * g * 0.10f);
        }));
        layer.Children().InsertAtTop(rim);
    } catch (...) {}
    return layer;
}

// Shared multi-island liquid glass resources: 2 EffectFactory instances total across N floating islands,
// with NineGrid bezel/rim brushes cached per rounded (radiusPx, maxHalfPx) geometry.
struct Material {
    wuc::CompositionBrush backdrop{nullptr};
    wuc::CompositionBrush bezelSrc{nullptr};
    struct Pair {
        wuc::CompositionNineGridBrush bezelMask{nullptr}, specRim{nullptr};
    };
    std::map<std::pair<int, int>, Pair> rings;
    bool dark = true;
    float scale = 1.0f;

    bool liquid = false;  // this material's look: the shell-wide setting, or forced on by its surface

    // `bezel` false skips the bezel (one effect brush per glass) and keeps only the cheap specular rim.
    void Init(wuc::Compositor const& comp, float s, bool force = false, float blur = 0, bool bezel = true) {
        Reset();
        scale = s;
        dark = halo::theme::Dark();
        liquid = force || On();
        backdrop = Backdrop(comp, liquid, blur);
        if (liquid && bezel) {
            try {
                bezelSrc = Graded(comp, 1.6f, dark ? 1.22f : 1.08f, dark ? 0.025f : 0.04f, blur);
            } catch (...) {
                bezelSrc = nullptr;
            }
        }
    }

    wuc::ContainerVisual MakeLayer(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev,
                                   float wPx, float hPx, float radPx) {
        if (!liquid || !gdev || wPx < 4 || hPx < 4) return nullptr;
        const float maxHalf = std::min(wPx, hPx) * 0.5f;
        const float effRad = std::clamp(radPx, 1.0f, std::max(1.0f, maxHalf - 1.0f));
        const std::pair<int, int> key{static_cast<int>(std::lround(effRad)), static_cast<int>(std::lround(maxHalf))};
        auto it = rings.find(key);
        if (it == rings.end()) {
            Pair pair;
            const float depth = std::min(14 * scale, std::max(2.0f, maxHalf - 1.0f));
            const float glow = std::min(7 * scale, std::max(2.0f, maxHalf - 1.0f));
            const float lx = -0.70710678f, ly = -0.70710678f, edge = 1.0f * scale;
            try {
                pair.bezelMask = RingBrush(comp, gdev, effRad, depth, maxHalf, [&](float d, float, float) {
                    const float t = 1 - d / depth;
                    return t <= 0 ? 0.0f : 0.5f * t * t;
                });
            } catch (...) {}
            try {
                pair.specRim = RingBrush(comp, gdev, effRad, glow, maxHalf, [&](float d, float nx, float ny) {
                    const float dot = nx * lx + ny * ly;
                    const float lit = 0.18f + 0.62f * std::pow(std::max(0.0f, dot), 1.8f) + 0.30f * std::pow(std::max(0.0f, -dot), 2.0f);
                    const float line = d < edge ? 1.0f : std::max(0.0f, 1 - (d - edge));
                    const float g = std::max(0.0f, 1 - d / glow);
                    return lit * (line * (dark ? 0.40f : 0.62f) + g * g * 0.05f);
                });
            } catch (...) {}
            it = rings.emplace(key, std::move(pair)).first;
        }
        auto layer = comp.CreateContainerVisual();
        layer.RelativeSizeAdjustment({1, 1});
        if (bezelSrc && it->second.bezelMask) {
            try {
                auto mask = comp.CreateMaskBrush();
                mask.Source(bezelSrc);
                mask.Mask(it->second.bezelMask);
                auto bezel = comp.CreateSpriteVisual();
                bezel.RelativeSizeAdjustment({1, 1});
                bezel.Brush(mask);
                layer.Children().InsertAtTop(bezel);
            } catch (...) {}
        }
        if (it->second.specRim) {
            try {
                auto rim = comp.CreateSpriteVisual();
                rim.RelativeSizeAdjustment({1, 1});
                rim.Brush(it->second.specRim);
                layer.Children().InsertAtTop(rim);
            } catch (...) {}
        }
        return layer;
    }

    void Reset() {
        rings.clear();
        bezelSrc = nullptr;
        backdrop = nullptr;
    }
};

}  // namespace halo::liquid
