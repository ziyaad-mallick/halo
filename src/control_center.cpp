#include "control_center.h"

#include <d2d1_1.h>
#include <wincodec.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellscalingapi.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.UI.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <powrprof.h>
#include <thread>
#include <utility>
#include <vector>

#include "effects.h"
#include "motion.h"
#include "services.h"
#include "theme.h"
#include "tokens.h"
#include "liquid.h"

// Interop interfaces missing from the MinGW SDK headers (same layouts as halo.cpp).
struct ICompositorDesktopInterop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateDesktopWindowTarget(HWND hwnd, BOOL isTopmost, void** target) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnsureOnThread(DWORD threadId) = 0;
};
__CRT_UUID_DECL(ICompositorDesktopInterop, 0x29E691FA, 0x4567, 0x4DCA, 0xB3, 0x19, 0xD0, 0xF2, 0x07, 0xEB, 0x68, 0x07)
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

namespace wuc = winrt::Windows::UI::Composition;
namespace wfn = winrt::Windows::Foundation::Numerics;
using namespace std::chrono_literals;
using D2D1::ColorF;

namespace halo {
namespace {

// Geometry, all from tokens.h: 360 px column width, floating liquid-glass islands separated by transparent
// desktop gaps (kIslandGap). The window keeps motion::kPad of empty margin on every side so shadows and
// springs never clip; everything below is in panel coordinates (logical px).
constexpr float kW = ui::kPanelW;
constexpr float kTitleLine = ui::kS4 + ui::kS1, kCaptionLine = ui::kS4;
constexpr float kMaxH = 900, kMargin = ui::kS2;
// Non-dense home height of the Tahoe floating-island stack.
constexpr float kHomeH = ui::kClockH + ui::kIslandGap + (2 * ui::kHeroPillH + ui::kIslandGap) + ui::kIslandGap + ui::kUtilH + ui::kIslandGap + 2 * (ui::kSliderIslandH + ui::kIslandGap) + ui::kFooterH;

constexpr UINT kMsgAudio = WM_APP + 1, kMsgMic = WM_APP + 2, kMsgRadios = WM_APP + 3, kMsgBright = WM_APP + 4,
               kMsgMedia = WM_APP + 5, kMsgWifi = WM_APP + 6, kMsgBt = WM_APP + 7, kMsgLate = WM_APP + 8,
               kMsgOutputs = WM_APP + 10, kMsgTestClick = WM_APP + 30;
constexpr UINT_PTR kTimerClose = 1, kTimerChord = 2, kTimerClock = 3, kTimerLeave = 4, kTimerSettle = 5;
constexpr UINT kSettleMs = 240;
constexpr UINT kLeaveTickMs = 50, kLeaveMs = 200;
constexpr float kLeaveSlack = 18, kPulseFrom = 0.9f, kPulseTo = 1.5f, kSliderStep = 0.05f;
constexpr float kIslandShadowBlur = 12.0f, kIslandShadowY = 4.0f;  // fits inside motion::kPad (16 px)
constexpr wchar_t kPanelClass[] = L"HaloControlCenter", kHotClass[] = L"HaloControlCenterTimers";

// Existing ordinals are kept identical for tools/panel_preview.cpp (WifiText=3, BtText=4, OutRow=15, Power=28).
enum class Id {
    None, WifiPill, BtPill, WifiText, BtText, Wifi, Bluetooth, Airplane, Hotspot, Night, Dark, Dnd,
    DisplayTile, Bright, Vol, OutRow, OutDev, WifiNet, BtDev, MediaTile, Prev, PlayPause, Next,
    Snip, Cast, Settings, Battery, Lock, Power, Mic, PowerTile, PowSleep, PowRestart, PowShut, Clock, Back, DeviceListTile, DiscoveryAction, RadioSettings,
    UtilityTile, SoundTile
};

bool IsIsland(Id id) {
    switch (id) {
        case Id::Clock:
        case Id::WifiPill:
        case Id::BtPill:
        case Id::MediaTile:
        case Id::UtilityTile:
        case Id::DisplayTile:
        case Id::SoundTile:
        case Id::DeviceListTile:
        case Id::Battery:
        case Id::Lock:
        case Id::Settings:
        case Id::Power:
        case Id::PowerTile:
            return true;
        default:
            return false;
    }
}

// Passive items hold an island surface or container; pointer and keyboard focus skip them.
bool Passive(Id id) {
    return id == Id::WifiPill || id == Id::BtPill || id == Id::DisplayTile || id == Id::SoundTile ||
           id == Id::MediaTile || id == Id::UtilityTile || id == Id::PowerTile || id == Id::DeviceListTile;
}
enum class Expand { None, Wifi, Bluetooth };

struct Item {
    Id id = Id::None;
    D2D1_RECT_F r{};
    int arg = 0;
    float rad = ui::kRadiusHover;
    std::wstring key;
};

bool Same(Item const& a, Item const& b) {
    if (a.id != b.id) return false;
    return a.key.empty() || b.key.empty() ? a.arg == b.arg : a.key == b.key;
}

template <class Rows>
int RowIndex(Rows const& rows, Item const& it) {
    for (size_t i = 0; i < rows.size(); ++i)
        if (it.key.empty() ? static_cast<int>(i) == it.arg : rows[i].id == it.key) return static_cast<int>(i);
    return -1;
}

bool In(D2D1_RECT_F const& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
winrt::Windows::UI::Color Col(D2D1_COLOR_F c) {
    auto b = [](float v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
    return winrt::Windows::UI::ColorHelper::FromArgb(b(c.a), b(c.r), b(c.g), b(c.b));
}

const D2D1_COLOR_F &kText = theme::detail::Cur().text, &kDim = theme::detail::Cur().muted, &kOff = theme::detail::Cur().off,
                   &kAccent = theme::detail::Cur().accent, &kOnAccent = theme::detail::Cur().onAccent;

// Quarter-res 16-layer concentric baked drop shadow (from notifications.cpp) so N floating islands cost
// zero live compositor DropShadow blur passes.
wuc::SpriteVisual MakeBakedShadow(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev, float wPx, float hPx,
                                  float radPx, float blur, float dy, theme::Argb col) {
    if (col.a == 0 || blur <= 0 || wPx < 2 || hPx < 2) return nullptr;
    try {
        constexpr float q = 0.25f;
        const float m = std::ceil(blur + dy), fw = wPx + 2 * m, fh = hPx + 2 * m;
        auto surface = gdev.CreateDrawingSurface({std::max(2.0f, std::ceil(fw * q)), std::max(2.0f, std::ceil(fh * q))},
                                                 winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                                 winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
        auto interop = surface.as<ICompositionDrawingSurfaceInterop>();
        winrt::com_ptr<ID2D1DeviceContext> dc;
        POINT off{};
        if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off))) return nullptr;
        dc->Clear(ColorF(0, 0.0f));
        winrt::com_ptr<ID2D1SolidColorBrush> b;
        dc->CreateSolidColorBrush(ColorF(col.r / 255.0f, col.g / 255.0f, col.b / 255.0f, 1), b.put());
        constexpr int layers = 16;
        const float a = col.a / 255.0f, each = 1 - std::pow(1 - a, 1.0f / layers);
        b->SetOpacity(each);
        for (int i = 0; i < layers; i++) {
            const float e = blur * 0.85f * (1 - static_cast<float>(i) / layers);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(off.x + (m - e) * q, off.y + (m + dy - e) * q,
                                                                   off.x + (m + wPx + e) * q, off.y + (m + dy + hPx + e) * q),
                                                       (radPx + e) * q, (radPx + e) * q),
                                     b.get());
        }
        interop->EndDraw();
        auto brush = comp.CreateSurfaceBrush(surface);
        brush.Stretch(wuc::CompositionStretch::Fill);
        brush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
        auto v = comp.CreateSpriteVisual();
        v.Size({fw, fh});
        v.Offset({-m, -m, 0});
        v.Brush(brush);
        return v;
    } catch (...) { return nullptr; }
}

struct Late {
    bool hotspotAvail = false, hotspotOn = false;
};

}  // namespace

struct ControlCenter::Impl {
    ControlCenter* api;
    HINSTANCE inst;
    HWND owner;
    wuc::Compositor comp;
    wuc::CompositionGraphicsDevice gdev;

    // ---- window + composition (exist only while open) ----
    enum class St { Closed, Open, Closing } st = St::Closed;
    HWND hwnd{}, hot{};
    float s = 1;
    RECT mon{}, rect{};
    float height = 0;
    wuc::Desktop::DesktopWindowTarget target{nullptr};
    wuc::ContainerVisual root{nullptr}, pill{nullptr}, islandsLayer{nullptr}, fx{nullptr};
    wuc::ShapeVisual hv{nullptr};
    wuc::CompositionDrawingSurface surf{nullptr};
    wuc::CompositionSurfaceBrush sharedSurfBrush{nullptr};
    wuc::CompositionBrush glassTintBrush{nullptr}, rimGradientBrush{nullptr}, edgeBrush{nullptr};
    wuc::CompositionRoundedRectangleGeometry hvGeo{nullptr};
    wuc::CompositionColorBrush hvBrush{nullptr};
    bool hvShown = false;
    float shownPx = 0;
    liquid::Material liquidMat;

    struct IslandVis {
        wuc::ContainerVisual outer{nullptr}, inner{nullptr}, lq{nullptr};
        wuc::SpriteVisual shadow{nullptr}, glass{nullptr}, tint{nullptr}, noise{nullptr}, contentSlice{nullptr};
        wuc::ShapeVisual rimVis{nullptr};
        wuc::CompositionRoundedRectangleGeometry clipGeo{nullptr}, rimGeo{nullptr};
        float x = 0, y = 0, w = 0, h = 0, rad = 0;
    };
    std::map<Id, IslandVis> islands;

    // Kept across opens: the DirectWrite factory and formats, and the grain texture.
    winrt::com_ptr<IDWriteFactory> dw;
    winrt::com_ptr<IDWriteTextFormat> fTime, fDate, fTitle, fSub, fSubR, fBatt, fIcon, fIconS, fIconL, fCap, fBtn, fLabel, fMicro, fMediaTitle;
    wuc::CompositionBrush noiseBrush{nullptr};
    int noiseW = 0;

    // Cached blurred/saturated 32x32 ambient cover-art wash for the 2x2 Now Playing card.
    std::wstring washSource, washTitle, washArtist;
    int washSize = 0;
    std::vector<uint32_t> washPx;

    // ---- state ----
    svc::AudioEndpoint speaker, mic;
    svc::Radios radios;
    svc::Media media;
    std::vector<svc::Device> outs;
    std::vector<svc::WifiNet> wifiRows;
    std::vector<svc::BtDevice> btRows;
    bool outsOpen = false;
    bool outsLoaded = false;
    size_t outOffset = 0, outVisible = 0;
    size_t listOffset = 0, listVisible = 0;
    Expand expand = Expand::None;
    float volume = 0;
    bool muted = false, micMuted = false, dnd = false, wifiOn = false, btOn = false, dark = false, energy = false, night = false;
    bool hotspotAvail = false, hotspotOn = false, savedWifi = true, savedBt = true, btAsked = false, btDone = false;
    int bright = -1;
    svc::Battery battery;
    svc::PowerMode mode = svc::PowerMode::Unknown;
    std::wstring ssid;
    std::vector<Item> items;
    Item hover, pressed;
    Item focus;
    bool kbFocus = false;
    svc::MediaState demoMedia;
    bool demoMediaOn = false;
    svc::MediaState const& Playing() const { return demoMediaOn ? demoMedia : media.State(); }
    bool tracking = false, synced = false, settling = false, held = false, needSync = false;
    bool byPointer = false, entered = false;
    ULONGLONG outSince = 0;
    bool powerOpen = false;
    WORD lastMin = 0xFFFF;
    Id drag = Id::None;
    ULONGLONG lastBrightSet = 0;
    WORD chordKey = 0;
    bool chordShift = false;
    size_t listCap = SIZE_MAX;

    Impl(ControlCenter* a, HINSTANCE i, HWND o, wuc::Compositor c, wuc::CompositionGraphicsDevice g)
        : api(a), inst(i), owner(o), comp(std::move(c)), gdev(std::move(g)) {}

    void RegisterClasses();
    void Open(bool pointer);
    void Close();
    void Teardown();
    void Park();
    float builtScale = 0;
    bool stale = false;
    settings::ControlCenter const& cfg() const { return settings::Get().cc; }
    void CheckPointer();
    void Snapshot();
    wfn::float2 Travel() const { return {0, ui::kEnterTravel * s}; }
    wfn::float2 Corner() const { return {1, 1}; }
    void Settle();
    void Focus();
    void BuildFonts();
    void SyncAll();
    void SyncSpeaker();
    void SyncMic();
    void SyncRadios();
    void StartLate();
    void SetHotspotAsync(bool on);
    void Layout();
    void LabelRows();
    void ApplySize();
    void Render();
    void Paint(ID2D1DeviceContext* dc, float tx, float ty, Item const* only, Item const* skip, D2D1_RECT_F const* region = nullptr);
    void RepaintRegion(D2D1_RECT_F r);
    void EnsureMediaWash(svc::MediaState const& ms);
    void PressFeedback(Item const* it);
    bool Enabled(Item const& it) const;
    void MoveFocus(int step);
    void MoveFocusDir(int dy);
    void NudgeSlider(int dir);
    void FocusItem(Item const& it);
    std::chrono::milliseconds Fast(int ms) const {
        return settings::Get().reduceMotion ? 1ms : std::chrono::milliseconds(std::max(1, static_cast<int>(std::lround(ms / settings::Speed(cfg())))));
    }
    void BuildVisuals();
    void BuildIslandVisual(IslandVis& iv, float xPx, float yPx, float wPx, float hPx, float radPx);
    void SyncIslands(bool animate, float oldPx);
    void StaggerEntrance();
    wuc::CompositionBrush NoiseBrush(int w, int h);
    void Pulse(Item const& it);
    void SetHover(Item const* it);
    void Click(Item const& it);
    void ScrollDetails(int rows);
    void LaunchAfterClose(wchar_t const* uri);
    void DeferChord(WORD key, bool shift);
    void DragTo(float x);
    void RunPowerAfterClose(int item);
    Item const* HitAt(float x, float y) const;
    Item const* HitIsland(float x, float y) const;
    float TextWidth(std::wstring const& t, IDWriteTextFormat* f);
    float MaxPx() const { return std::ceil(MaxH() * s); }
    float TopPx() const { return std::lround(motion::kPad * s) + MaxPx() - shownPx; }
    float MaxH() const { return std::min(kMaxH, std::max(200.0f, (mon.bottom - mon.top) / s - 2 * kMargin)); }
    bool Dense() const { return (mon.bottom - mon.top) / s < 636.0f; }
    SIZE WindowPx() const;

    LRESULT PanelProc(HWND h, UINT m, WPARAM w, LPARAM l);
    static LRESULT CALLBACK PanelThunk(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK HotThunk(HWND, UINT, WPARAM, LPARAM);
};

// ---------------------------------------------------------------------------------------------
// windows

void ControlCenter::Impl::RegisterClasses() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = PanelThunk;
    wc.lpszClassName = kPanelClass;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = HotThunk;
    wc.lpszClassName = kHotClass;
    RegisterClassExW(&wc);
    hot = CreateWindowExW(0, kHotClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, this);
}

LRESULT CALLBACK ControlCenter::Impl::HotThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self && m == kMsgMedia) { self->media.Pull(); return 0; }
    if (self && (m == kMsgAudio || m == kMsgMic || m == kMsgRadios || m == kMsgBt)) {
        try {
            return self->PanelProc(h, m, w, l);
        } catch (winrt::hresult_error const& e) {
            svc::Log(L"hot message " + std::to_wstring(m) + L" failed: " + std::wstring(e.message().c_str()));
            return 0;
        }
    }
    if (self && m == WM_TIMER && w == kTimerChord) {
        KillTimer(h, kTimerChord);
        svc::SendWinChord(self->chordKey, self->chordShift);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

LRESULT CALLBACK ControlCenter::Impl::PanelThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self) return DefWindowProcW(h, m, w, l);
    try {
        return self->PanelProc(h, m, w, l);
    } catch (winrt::hresult_error const& e) {
        svc::Log(L"panel message " + std::to_wstring(m) + L" failed: " + std::wstring(e.message().c_str()));
        return DefWindowProcW(h, m, w, l);
    }
}

Item const* ControlCenter::Impl::HitAt(float x, float y) const {
    for (auto it = items.rbegin(); it != items.rend(); ++it)
        if (!Passive(it->id) && In(it->r, x, y)) return &*it;
    return nullptr;
}

Item const* ControlCenter::Impl::HitIsland(float x, float y) const {
    for (auto it = items.rbegin(); it != items.rend(); ++it)
        if (IsIsland(it->id) && In(it->r, x, y)) return &*it;
    return nullptr;
}

LRESULT ControlCenter::Impl::PanelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    const float x = static_cast<short>(LOWORD(l)) / s - motion::kPad, y = (static_cast<short>(HIWORD(l)) - TopPx()) / s;
    switch (m) {
        case WM_ERASEBKGND: return 1;
        case WM_DPICHANGED:
            stale = true;
            if (st == St::Open) Close();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE && st == St::Open) {
                HWND other = reinterpret_cast<HWND>(l);
                if (other && api->siblingHwnd && other == api->siblingHwnd()) return 0;
                svc::Log(L"panel deactivated, closing (focus went to " + std::to_wstring(reinterpret_cast<uintptr_t>(other)) + L")");
                Close();
            }
            return 0;
        case WM_KEYDOWN: {
            const bool details = outsOpen || expand != Expand::None;
            if (w == VK_ESCAPE) {
                if (details) Click(Item{Id::Back});
                else Close();
            } else if (w == VK_TAB) {
                MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
            } else if (w == VK_LEFT || w == VK_RIGHT) {
                if (focus.id == Id::Bright || focus.id == Id::Vol) NudgeSlider(w == VK_LEFT ? -1 : 1);
                else MoveFocus(w == VK_LEFT ? -1 : 1);
            } else if (w == VK_UP || w == VK_DOWN) {
                if (details) ScrollDetails(w == VK_UP ? -1 : 1);
                else MoveFocusDir(w == VK_UP ? -1 : 1);
            } else if ((w == VK_RETURN || w == VK_SPACE) && focus.id != Id::Bright && focus.id != Id::Vol) {
                for (auto const& it : items)
                    if (Same(it, focus) && Enabled(it)) { Item c = it; Click(c); break; }
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT p{static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
            ScreenToClient(h, &p);
            const float px = p.x / s - motion::kPad, py = (p.y - TopPx()) / s;
            auto tile = std::find_if(items.begin(), items.end(), [](auto const& item) { return item.id == Id::DeviceListTile; });
            if (st == St::Open && tile != items.end() && In(tile->r, px, py)) {
                const int delta = GET_WHEEL_DELTA_WPARAM(w);
                if (delta) ScrollDetails((delta > 0 ? -1 : 1) * std::max(1, std::abs(delta) / WHEEL_DELTA));
                return 0;
            }
            break;
        }
        case WM_LBUTTONDOWN:
            if (st != St::Open) return 0;
            // Transparent margin and transparent desktop gaps between islands act as clicking outside.
            if (x < 0 || y < 0 || x >= kW || y >= height || !HitIsland(x, y)) { Close(); return 0; }
            if (auto* it = HitAt(x, y); it && it->id != Id::Bright && it->id != Id::Vol && Enabled(*it)) {
                pressed = *it;
                PressFeedback(it);
            }
            Settle();
            if (kbFocus) { kbFocus = false; Render(); }
            if (auto* it = HitAt(x, y); it && (it->id == Id::Bright || it->id == Id::Vol)) {
                drag = it->id;
                SetCapture(hwnd);
                DragTo(x);
            }
            return 0;
        case WM_MOUSEMOVE: {
            if (st != St::Open) return 0;
            if (drag != Id::None) { DragTo(x); return 0; }
            if (!tracking) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
                tracking = TrackMouseEvent(&tme);
            }
            auto* it = HitAt(x, y);
            Item now = it ? *it : Item{};
            if (!Same(now, hover)) {
                hover = now;
                SetHover(it && Enabled(*it) ? it : nullptr);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            tracking = false;
            if (hover.id != Id::None) { hover = {}; SetHover(nullptr); }
            return 0;
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED:
            if (drag != Id::None) {
                const Id wasDrag = drag;
                if (wasDrag == Id::Bright && bright >= 0) svc::brightness::Set(bright);
                drag = Id::None;
                if (m == WM_LBUTTONUP) ReleaseCapture();
                const Id tileId = wasDrag == Id::Bright ? Id::DisplayTile : Id::SoundTile;
                auto tile = std::find_if(items.begin(), items.end(), [tileId](Item const& i) { return i.id == tileId; });
                if (st == St::Open && tile != items.end()) RepaintRegion(tile->r);
            } else if (pressed.id != Id::None) {
                Item p = std::exchange(pressed, Item{});
                auto* it = (m == WM_LBUTTONUP && st == St::Open) ? HitAt(x, y) : nullptr;
                PressFeedback(nullptr);
                if (it && Same(*it, p)) {
                    Item c = *it;
                    Click(c);
                }
            }
            return 0;
        case kMsgTestClick:
            if (st == St::Open && _wgetenv(L"HALO_TEST"))
                for (auto const& it : items)
                    if (static_cast<WPARAM>(it.id) == w) { Item c = it; Settle(); Click(c); Snapshot(); break; }
            return 0;
        case kMsgAudio:
            if (w == svc::AudioEndpoint::kDeviceChanged) speaker.OnMessage(w);
            if (drag == Id::Vol) return 0;
            SyncSpeaker(); Render(); return 0;
        case kMsgMic:
            if (w == svc::AudioEndpoint::kDeviceChanged) mic.OnMessage(w);
            SyncMic(); Render(); return 0;
        case kMsgRadios:
            SyncRadios();
            if (st == St::Open && btOn && !btAsked) { btAsked = true; svc::BtRefresh(hot, kMsgBt); }
            else if (!btOn) btAsked = false;
            Render();
            return 0;
        case kMsgBright:
            if (drag == Id::Bright) return 0;
            if (svc::brightness::Supported()) bright = svc::brightness::Level();
            Render();
            return 0;
        case kMsgBt:
            btDone = svc::BtInfo().hasData;
            btRows = svc::BtDevices();
            Render();
            return 0;
        case kMsgWifi:
            wifiRows = svc::WifiNets();
            ssid = wifiOn ? svc::CachedSsid() : std::wstring();
            Render();
            return 0;
        case kMsgOutputs:
            outs = svc::OutputDevicesCached();
            outsLoaded = svc::OutputsInfo().hasData;
            if (st == St::Open) Render();
            return 0;
        case kMsgLate: {
            std::unique_ptr<Late> r(reinterpret_cast<Late*>(l));
            if (st == St::Open && r) {
                hotspotAvail = r->hotspotAvail;
                hotspotOn = r->hotspotOn;
                Render();
            }
            return 0;
        }
        case WM_TIMER:
            if (w == kTimerClose) Park();
            else if (w == kTimerLeave) CheckPointer();
            else if (w == kTimerSettle) Settle();
            else if (w == kTimerClock && st == St::Open) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                if (t.wMinute != lastMin) Render();
            }
            return 0;
        case WM_NCDESTROY: hwnd = nullptr; break;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------------------------------------
// open / close

SIZE ControlCenter::Impl::WindowPx() const {
    int pad = static_cast<int>(std::lround(motion::kPad * s));
    return {static_cast<LONG>(std::ceil(kW * s)) + 2 * pad, static_cast<LONG>(MaxPx()) + 2 * pad};
}

void ControlCenter::Impl::Open(bool pointer) {
    if (st == St::Open) return;
    byPointer = pointer;
    entered = false;
    outSince = 0;
    if (st == St::Closing) Park();
    LARGE_INTEGER q0, qf;
    QueryPerformanceCounter(&q0);
    QueryPerformanceFrequency(&qf);

    HMONITOR hm = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(hm, &mi);
    mon = mi.rcWork;
    UINT dx = 96, dy = 96;
    GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy);
    s = dx / 96.0f;

    try {
        BuildFonts();
        if (!demoMediaOn && _wgetenv(L"HALO_TEST") && _wgetenv(L"HALO_TEST_CC_MEDIA")) {
            demoMediaOn = true;
            demoMedia.has = _wgetenv(L"HALO_TEST_CC_MEDIA")[0] == L'1';
            demoMedia.playing = demoMedia.canPrev = demoMedia.canNext = true;
            demoMedia.title = L"Nightcall";
            demoMedia.artist = L"Kavinsky";
            demoMedia.artSize = 48;
            for (int y = 0; y < 48; ++y)
                for (int x = 0; x < 48; ++x) {
                    const float t = (x + y) / 94.0f;
                    auto ch = [&](float a, float b) { return static_cast<uint32_t>(a + (b - a) * t); };
                    demoMedia.art.push_back(0xFF000000 | ch(0xC4, 0x40) << 16 | ch(0x55, 0x26) << 8 | ch(0x3A, 0x4F));
                }
        }
        if (hwnd && (builtScale != s || stale)) Teardown();
        stale = false;
        if (!hwnd) {
            hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kPanelClass,
                                   L"Halo Control Center", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, inst, this);
            if (!hwnd) return;
            BOOL on = TRUE;
            DwmSetWindowAttribute(hwnd, 17 /* DWMWA_USE_HOSTBACKDROPBRUSH */, &on, sizeof(on));
            builtScale = s;
        }
        needSync = synced;
        if (!synced) SyncAll();
        synced = true;
        outs = svc::OutputDevicesCached();
        outsLoaded = svc::OutputsInfo().hasData;
        wifiRows = svc::WifiNets();
        btRows = svc::BtDevices();
        if (wifiOn) ssid = svc::CachedSsid();
        Layout();
        LabelRows();
        const int pad = static_cast<int>(std::lround(motion::kPad * s)), mg = static_cast<int>(std::lround(kMargin * s));
        int wPx = static_cast<int>(std::ceil(kW * s)), hPx = static_cast<int>(std::ceil(height * s));
        rect = {mon.right - wPx - mg, mon.bottom - mg - hPx, 0, 0};
        rect.right = rect.left + wPx;
        rect.bottom = rect.top + hPx;
        SIZE wp = WindowPx();
        SetWindowPos(hwnd, HWND_TOPMOST, rect.left - pad, rect.bottom + pad - wp.cy, wp.cx, wp.cy, SWP_NOACTIVATE);
        shownPx = static_cast<float>(hPx);
        if (!pill) BuildVisuals();
        st = St::Open;
        if (btOn) { btAsked = true; svc::BtRefresh(hot, kMsgBt); }
        svc::OutputsRefresh(hwnd, kMsgOutputs);
        svc::SsidRefresh(hot, kMsgRadios);
        Render();
        motion::In(comp, pill, {pad * 1.0f, TopPx(), 0}, Travel(), cfg(), Corner());
        StaggerEntrance();
        ShowWindow(hwnd, pointer ? SW_SHOWNOACTIVATE : SW_SHOW);
        settling = true;
        SetTimer(hwnd, kTimerSettle, static_cast<UINT>(kSettleMs / settings::Speed(cfg())), nullptr);
        {
            LARGE_INTEGER q1;
            QueryPerformanceCounter(&q1);
            svc::Log(L"open latency Open()->ShowWindow: " + std::to_wstring((q1.QuadPart - q0.QuadPart) * 10000 / qf.QuadPart / 10.0) + L" ms");
        }
        if (!pointer) Focus();
        SetTimer(hwnd, kTimerClock, 15000, nullptr);
        SetTimer(hwnd, kTimerLeave, kLeaveTickMs, nullptr);
        svc::brightness::Probe(hwnd, kMsgBright);
        StartLate();
        if (api->onShown) api->onShown();
    } catch (winrt::hresult_error const& e) {
        svc::Log(L"open failed: " + std::wstring(e.message().c_str()));
        Teardown();
    }
}

void ControlCenter::Impl::Focus() {
    DWORD me = GetCurrentThreadId(), fg = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    bool attached = fg && fg != me && AttachThreadInput(me, fg, TRUE);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(me, fg, FALSE);
    svc::Log(GetForegroundWindow() == hwnd ? L"panel focused" : L"panel could NOT take focus");
}

void ControlCenter::Impl::Close() {
    if (st != St::Open) return;
    settling = held = needSync = false;
    st = St::Closing;
    KillTimer(hwnd, kTimerLeave);
    KillTimer(hwnd, kTimerSettle);
    KillTimer(hwnd, kTimerClock);
    svc::WifiStop();
    svc::BtStop();
    svc::OutputsStop();
    btAsked = false;
    SetHover(nullptr);
    hover = pressed = {};
    PressFeedback(nullptr);
    drag = Id::None;
    const float pad = motion::kPad * s;
    motion::Out(comp, pill, {pad, TopPx(), 0}, Travel(), cfg(), Corner());
    SetTimer(hwnd, kTimerClose, motion::OutMs(cfg()) + 10, nullptr);
    if (api->onHidden) api->onHidden();
}

void ControlCenter::Impl::Park() {
    bool wasOpen = st == St::Open;
    svc::WifiStop();
    svc::BtStop();
    svc::OutputsStop();
    drag = Id::None;
    outsOpen = false;
    powerOpen = false;
    expand = Expand::None;
    hover = pressed = {};
    tracking = false;
    if (hv) { hv.StopAnimation(L"Opacity"); hv.Opacity(0); }
    if (hvBrush) hvBrush.Color(Col(theme::P().fillHover));
    hvShown = false;
    focus = {};
    kbFocus = false;
    for (auto& [id, iv] : islands) {
        if (iv.outer) {
            iv.outer.StopAnimation(L"Opacity");
            iv.outer.StopAnimation(L"Offset");
            iv.outer.Opacity(1.0f);
        }
    }
    if (hwnd) {
        KillTimer(hwnd, kTimerClose);
        ShowWindow(hwnd, SW_HIDE);
    }
    st = St::Closed;
    rect = {};
    if (wasOpen && api->onHidden) api->onHidden();
}

void ControlCenter::Impl::Teardown() {
    bool wasOpen = st == St::Open;
    svc::WifiStop();
    svc::BtStop();
    svc::OutputsStop();
    drag = Id::None;
    outsOpen = false;
    powerOpen = false;
    expand = Expand::None;
    hover = pressed = {};
    tracking = false;
    hvShown = false;
    st = St::Closed;
    if (hwnd) { KillTimer(hwnd, kTimerClose); DestroyWindow(hwnd); }
    hwnd = nullptr;
    try {
        if (surf) surf.Close();
    } catch (winrt::hresult_error const&) {}
    shownPx = 0;
    islands.clear();
    liquidMat.Reset();
    sharedSurfBrush = nullptr;
    glassTintBrush = rimGradientBrush = edgeBrush = nullptr;
    surf = nullptr; islandsLayer = nullptr; hv = nullptr; hvGeo = nullptr;
    hvBrush = nullptr; pill = nullptr; fx = nullptr; root = nullptr; target = nullptr;
    items.clear();
    rect = {};
    if (wasOpen && api->onHidden) api->onHidden();
}

void ControlCenter::Impl::Pulse(Item const& it) {
    if (!fx || settings::Get().reduceMotion) return;
    fx.Children().RemoveAll();
    float rad = std::min(it.r.right - it.r.left, it.r.bottom - it.r.top) / 2 - ui::kFocusRing;
    if ((it.id >= Id::Airplane && it.id <= Id::Dnd) || it.id == Id::Snip || it.id == Id::Cast || it.id == Id::Mic) {
        rad = ui::kMiniOrb / 2;
    }
    auto geo = comp.CreateEllipseGeometry();
    geo.Radius({rad * s, rad * s});
    auto shape = comp.CreateSpriteShape(geo);
    shape.StrokeBrush(comp.CreateColorBrush(Col(theme::A(kAccent, 0.75f))));
    shape.StrokeThickness(ui::kFocusRing * s);
    auto v = comp.CreateShapeVisual();
    v.Size({1, 1});
    v.Offset({(it.r.left + it.r.right) / 2 * s, (it.r.top + it.r.bottom) / 2 * s, 0});
    v.Shapes().Append(shape);
    fx.Children().InsertAtTop(v);
    auto sc = comp.CreateVector3KeyFrameAnimation();
    sc.InsertKeyFrame(0.0f, {kPulseFrom, kPulseFrom, 1.0f});
    sc.InsertKeyFrame(1.0f, {kPulseTo, kPulseTo, 1.0f}, comp.CreateCubicBezierEasingFunction({0.2f, 0.8f}, {0.3f, 1.0f}));
    sc.Duration(Fast(ui::kPulseMs));
    v.StartAnimation(L"Scale", sc);
    auto op = comp.CreateScalarKeyFrameAnimation();
    op.InsertKeyFrame(0.0f, 1.0f);
    op.InsertKeyFrame(1.0f, 0.0f);
    op.Duration(Fast(ui::kPulseMs));
    v.StartAnimation(L"Opacity", op);
}

void ControlCenter::Impl::SetHover(Item const* it) {
    if (!hv || !hvGeo) return;
    bool show = it && it->id != Id::Bright && it->id != Id::Vol;
    if (!show) {
        if (hvShown) {
            hvShown = false;
            auto a = comp.CreateScalarKeyFrameAnimation();
            a.InsertKeyFrame(1.0f, 0.0f);
            a.Duration(Fast(ui::kHoverMs));
            hv.StartAnimation(L"Opacity", a);
        }
        return;
    }
    hvGeo.CornerRadius({it->rad * s, it->rad * s});
    wfn::float2 off{it->r.left * s, it->r.top * s}, sz{(it->r.right - it->r.left) * s, (it->r.bottom - it->r.top) * s};
    if (hvShown) {
        auto ease = comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f});
        auto o = comp.CreateVector2KeyFrameAnimation();
        o.InsertKeyFrame(1.0f, off, ease);
        o.Duration(Fast(ui::kHoverMs));
        hvGeo.StartAnimation(L"Offset", o);
        auto z = comp.CreateVector2KeyFrameAnimation();
        z.InsertKeyFrame(1.0f, sz, ease);
        z.Duration(Fast(ui::kHoverMs));
        hvGeo.StartAnimation(L"Size", z);
    } else {
        hvGeo.StopAnimation(L"Offset");
        hvGeo.StopAnimation(L"Size");
        hvGeo.Offset(off);
        hvGeo.Size(sz);
        hvShown = true;
    }
    auto a = comp.CreateScalarKeyFrameAnimation();
    a.InsertKeyFrame(1.0f, 1.0f);
    a.Duration(Fast(ui::kHoverMs));
    hv.StartAnimation(L"Opacity", a);
}

void ControlCenter::Impl::PressFeedback(Item const* it) {
    if (!hv || !hvBrush) return;
    const auto& p = theme::P();
    if (!it) { hvBrush.Color(Col(p.fillHover)); return; }
    hvBrush.Color(Col(p.fillPress));
    SetHover(it);
    hv.StopAnimation(L"Opacity");
    hv.Opacity(1);
}

bool ControlCenter::Impl::Enabled(Item const& it) const {
    switch (it.id) {
        case Id::Wifi: case Id::WifiText: return radios.HasWifi();
        case Id::Bluetooth: case Id::BtText: return radios.HasBluetooth();
        case Id::Airplane: return radios.HasWifi() || radios.HasBluetooth();
        case Id::Hotspot: return hotspotAvail;
        case Id::Mic: return mic.Available();
        case Id::Battery: return mode != svc::PowerMode::Unknown;
        case Id::Prev: return Playing().has && Playing().canPrev;
        case Id::Next: return Playing().has && Playing().canNext;
        case Id::PlayPause: return Playing().has;
        default: return true;
    }
}

void ControlCenter::Impl::FocusItem(Item const& it) {
    focus = it;
    kbFocus = true;
    Render();
    if (_wgetenv(L"HALO_TEST") && _wgetenv(L"HALO_CC_SNAPSHOT")) Snapshot();
}

void ControlCenter::Impl::MoveFocus(int step) {
    std::vector<Item const*> order;
    for (auto const& it : items)
        if (!Passive(it.id) && Enabled(it)) order.push_back(&it);
    if (order.empty()) return;
    const size_t n = order.size();
    size_t at = n;
    for (size_t i = 0; i < n; ++i)
        if (Same(*order[i], focus)) at = i;
    FocusItem(*order[at == n ? (step > 0 ? 0 : n - 1) : (at + n + step) % n]);
}

void ControlCenter::Impl::MoveFocusDir(int dy) {
    Item const* from = nullptr;
    for (auto const& it : items)
        if (Same(it, focus) && focus.id != Id::None) from = &it;
    if (!from) { MoveFocus(dy); return; }
    const float fx = (from->r.left + from->r.right) / 2, fy = (from->r.top + from->r.bottom) / 2;
    Item const* best = nullptr;
    float bestScore = 0;
    for (auto const& it : items) {
        if (Passive(it.id) || !Enabled(it)) continue;
        const float along = ((it.r.top + it.r.bottom) / 2 - fy) * dy;
        if (along < ui::kS2) continue;
        const float score = along + 2 * std::fabs((it.r.left + it.r.right) / 2 - fx);
        if (!best || score < bestScore) { best = &it; bestScore = score; }
    }
    if (best) FocusItem(*best);
}

void ControlCenter::Impl::NudgeSlider(int dir) {
    if (focus.id == Id::Vol) {
        if (!speaker.Available()) return;
        volume = std::clamp(volume + dir * kSliderStep, 0.0f, 1.0f);
        speaker.SetVolume(volume);
    } else if (focus.id == Id::Bright && bright >= 0) {
        bright = std::clamp(bright + dir * static_cast<int>(std::lround(kSliderStep * 100)), 0, 100);
        svc::brightness::Set(bright);
    } else {
        return;
    }
    Render();
}

void ControlCenter::Impl::CheckPointer() {
    if (st != St::Open || !cfg().closeOnLeave || drag != Id::None || (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) return;
    POINT p;
    if (!GetCursorPos(&p)) return;
    if (PtInRect(&rect, p)) entered = true;
    if (!byPointer && !entered) return;
    RECT r = rect;
    const int slack = static_cast<int>(kLeaveSlack * s);
    InflateRect(&r, slack, slack);
    bool in = PtInRect(&r, p);
    if (!in && api->siblingHwnd) {
        if (HWND sib = api->siblingHwnd(); sib && IsWindowVisible(sib)) {
            RECT sr;
            in = GetWindowRect(sib, &sr) && PtInRect(&sr, p);
        }
    }
    if (!in && !entered) {
        const long w = mon.right - mon.left;
        in = p.y >= mon.bottom - 1 - slack && p.x >= mon.right - w * cfg().cornerWidth / 100;
    }
    if (in) { outSince = 0; return; }
    const ULONGLONG now = GetTickCount64();
    if (!outSince) outSince = now;
    else if (now - outSince >= kLeaveMs) {
        svc::Log(L"pointer left, closing");
        Close();
    }
}

// ---------------------------------------------------------------------------------------------
// state

void ControlCenter::Impl::SyncSpeaker() {
    volume = speaker.Available() ? speaker.Volume() : 0;
    muted = speaker.Available() && speaker.Muted();
}
void ControlCenter::Impl::SyncMic() { micMuted = mic.Available() && mic.Muted(); }
void ControlCenter::Impl::SyncRadios() {
    wifiOn = radios.WifiOn();
    btOn = radios.BluetoothOn();
    ssid = wifiOn ? svc::CachedSsid() : std::wstring();
}

void ControlCenter::Impl::SyncAll() {
    speaker.Bind(eRender, hot, kMsgAudio);
    mic.Bind(eCapture, hot, kMsgMic);
    SyncSpeaker();
    SyncMic();
    battery = svc::ReadBattery();
    mode = svc::ReadPowerMode();
    dnd = svc::ReadDnd();
    dark = svc::ReadDarkMode();
    night = svc::ReadNightLight();
    bright = svc::brightness::Supported() ? svc::brightness::Level() : -1;
}

void ControlCenter::Impl::StartLate() {
    HWND h = hwnd;
    std::thread([h] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto* r = new Late;
        r->hotspotAvail = svc::HotspotAvailable();
        r->hotspotOn = r->hotspotAvail && svc::ReadHotspot();
        if (!PostMessageW(h, kMsgLate, 0, reinterpret_cast<LPARAM>(r))) delete r;
    }).detach();
}

void ControlCenter::Impl::SetHotspotAsync(bool on) {
    HWND h = hwnd;
    std::thread([h, on] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        svc::SetHotspot(on);
        if (svc::DryRun()) return;
        Sleep(1500);
        auto* r = new Late;
        r->hotspotAvail = svc::HotspotAvailable();
        r->hotspotOn = r->hotspotAvail && svc::ReadHotspot();
        if (!PostMessageW(h, kMsgLate, 0, reinterpret_cast<LPARAM>(r))) delete r;
    }).detach();
}

void ControlCenter::Impl::DeferChord(WORD key, bool shift) {
    chordKey = key;
    chordShift = shift;
    Close();
    if (hot) SetTimer(hot, kTimerChord, 280, nullptr);
    else svc::SendWinChord(key, shift);
}

void ControlCenter::Impl::LaunchAfterClose(wchar_t const* uri) {
    Close();
    std::wstring u = uri;
    std::thread([u] {
        Sleep(280);
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        svc::OpenSettings(u.c_str());
        CoUninitialize();
    }).detach();
}

void ControlCenter::Impl::RunPowerAfterClose(int item) {
    static wchar_t const* const names[] = {L"Sleep", L"Restart", L"Shut down"};
    wchar_t const* env = _wgetenv(L"HALO_TEST_POWER_DRYRUN");
    if (svc::DryRun() || _wgetenv(L"HALO_TEST") || (env && env[0] == L'1')) {
        svc::Log(std::wstring(L"power: DRY RUN, would run ") + names[item]);
        Close();
        return;
    }
    svc::Log(std::wstring(L"power: ") + names[item]);
    Close();
    std::thread([item] {
        Sleep(280);
        constexpr DWORD kReason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;
        if (item == 0) { SetSuspendState(FALSE, FALSE, FALSE); return; }
        HANDLE t = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) AdjustTokenPrivileges(t, FALSE, &tp, 0, nullptr, nullptr);
            CloseHandle(t);
        }
        ExitWindowsEx(item == 1 ? EWX_REBOOT : EWX_POWEROFF, kReason);
    }).detach();
}

void ControlCenter::Impl::Click(Item const& it) {
    if (svc::DryRun()) svc::Log(L"click id=" + std::to_wstring(static_cast<int>(it.id)) + L" arg=" + std::to_wstring(it.arg));
    switch (it.id) {
        case Id::Clock:
            if (api->onClock) api->onClock();
            break;
        case Id::Battery:
            if (mode == svc::PowerMode::Unknown) return;
            mode = svc::NextPowerMode(mode);
            svc::SetPowerMode(mode);
            break;
        case Id::Wifi:
            if (!radios.HasWifi()) return;
            wifiOn = !wifiOn;
            radios.SetWifi(wifiOn);
            Pulse(it);
            break;
        case Id::Bluetooth:
            if (!radios.HasBluetooth()) return;
            btOn = !btOn;
            radios.SetBluetooth(btOn);
            Pulse(it);
            break;
        case Id::Airplane:
            if (!radios.HasWifi() && !radios.HasBluetooth()) return;
            if (wifiOn || btOn) {
                savedWifi = wifiOn;
                savedBt = btOn;
                if (radios.HasWifi()) radios.SetWifi(false);
                if (radios.HasBluetooth()) radios.SetBluetooth(false);
                wifiOn = btOn = false;
            } else {
                wifiOn = savedWifi || !radios.HasBluetooth();
                btOn = savedBt;
                if (radios.HasWifi()) radios.SetWifi(wifiOn);
                if (radios.HasBluetooth()) radios.SetBluetooth(btOn);
            }
            Pulse(it);
            break;
        case Id::Hotspot:
            if (!hotspotAvail) return;
            hotspotOn = !hotspotOn;
            Pulse(it);
            Render();
            SetHotspotAsync(hotspotOn);
            break;
        case Id::WifiText:
            if (!radios.HasWifi()) return;
            outsOpen = powerOpen = false;
            listOffset = 0;
            expand = expand == Expand::Wifi ? Expand::None : Expand::Wifi;
            if (expand == Expand::Wifi) {
                wifiRows = svc::WifiNets();
                svc::WifiRefresh(hwnd, kMsgWifi);
            }
            break;
        case Id::BtText:
            if (!radios.HasBluetooth()) return;
            outsOpen = powerOpen = false;
            listOffset = 0;
            expand = expand == Expand::Bluetooth ? Expand::None : Expand::Bluetooth;
            if (expand == Expand::Bluetooth) {
                btRows = svc::BtDevices();
                btDone = svc::BtInfo().hasData;
                svc::BtRefresh(hwnd, kMsgBt);
            }
            break;
        case Id::WifiNet: {
            const int i = RowIndex(wifiRows, it);
            if (i < 0 || wifiRows[i].pending) return;
            svc::WifiNet net = wifiRows[i];
            svc::WifiConnect(net);
            wifiRows = svc::WifiNets();
            break;
        }
        case Id::BtDev: {
            const int i = RowIndex(btRows, it);
            if (i < 0 || btRows[i].pending) return;
            svc::BtDevice d = btRows[i];
            if (d.audio && !d.audioActive) {
                svc::ConnectBluetoothAudio(d.id, hwnd, kMsgBt);
                btRows = svc::BtDevices();
            } else if (d.audio && !d.audioDefault && !d.endpointId.empty()) {
                svc::SetDefaultAudioOutput(d.endpointId, hwnd, kMsgOutputs);
                for (auto& o : outs) o.isDefault = o.id == d.endpointId;
            } else if (!d.audio) {
                svc::OpenSettings(L"ms-settings:bluetooth");
            }
            break;
        }
        case Id::Dnd:
            dnd = !dnd;
            svc::SetDnd(dnd);
            Pulse(it);
            break;
        case Id::Dark:
            dark = !dark;
            svc::SetDarkMode(dark);
            if (!svc::DryRun()) dark = svc::ReadDarkMode();
            Pulse(it);
            break;
        case Id::Night:
            night = !night;
            svc::SetNightLight(night);
            if (!svc::DryRun()) night = svc::ReadNightLight();
            Pulse(it);
            break;
        case Id::Snip: LaunchAfterClose(L"ms-screenclip:"); return;
        case Id::Cast: LaunchAfterClose(L"ms-settings-connectabledevices:devicediscovery"); return;
        case Id::Settings: LaunchAfterClose(L"ms-settings:"); return;
        case Id::RadioSettings:
            LaunchAfterClose(expand == Expand::Wifi ? L"ms-settings:network-wifi" : L"ms-settings:bluetooth");
            return;
        case Id::Lock:
            if (svc::DryRun()) { svc::Log(L"DRYRUN lock workstation"); break; }
            Close();
            std::thread([] { Sleep(250); LockWorkStation(); }).detach();
            return;
        case Id::Power:
            expand = Expand::None;
            outsOpen = false;
            powerOpen = !powerOpen;
            break;
        case Id::PowSleep: RunPowerAfterClose(0); return;
        case Id::PowRestart: RunPowerAfterClose(1); return;
        case Id::PowShut: RunPowerAfterClose(2); return;
        case Id::Mic:
            if (!mic.Available()) return;
            micMuted = !micMuted;
            mic.SetMute(micMuted);
            Pulse(it);
            break;
        case Id::OutRow:
            expand = Expand::None;
            powerOpen = false;
            outsOpen = !outsOpen;
            outOffset = 0;
            break;
        case Id::Back:
            expand = Expand::None;
            outsOpen = false;
            listOffset = outOffset = 0;
            break;
        case Id::DiscoveryAction: {
            const bool wifi = expand == Expand::Wifi;
            const auto status = wifi ? svc::WifiStatus() : svc::BtStatus();
            if (status.phase == svc::DiscoveryPhase::Loading || status.phase == svc::DiscoveryPhase::Connecting) return;
            if (status.phase == svc::DiscoveryPhase::AccessDenied || status.phase == svc::DiscoveryPhase::Unavailable)
                LaunchAfterClose(wifi ? (status.phase == svc::DiscoveryPhase::AccessDenied ? L"ms-settings:privacy-location" : L"ms-settings:network-wifi") : L"ms-settings:bluetooth");
            else if (wifi)
                svc::WifiRefresh(hwnd, kMsgWifi);
            else
                svc::BtRefresh(hot, kMsgBt);
            break;
        }
        case Id::OutDev: {
            const int i = RowIndex(outs, it);
            if (i < 0) return;
            const std::wstring id = outs[i].id;
            svc::SetDefaultAudioOutput(id, hwnd, kMsgOutputs);
            for (auto& d : outs) d.isDefault = d.id == id;
            outsOpen = false;
            outOffset = 0;
            break;
        }
        case Id::Prev: media.Prev(); break;
        case Id::PlayPause: media.PlayPause(); break;
        case Id::Next: media.Next(); break;
        default: return;
    }
    Render();
}

void ControlCenter::Impl::ScrollDetails(int rows) {
    if (!outsOpen && expand == Expand::None) return;
    const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
    const size_t visible = outsOpen ? outVisible : listVisible;
    size_t& offset = outsOpen ? outOffset : listOffset;
    const size_t limit = total - std::min(total, visible);
    const size_t next = static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(offset) + rows, 0, limit));
    if (next == offset) return;
    offset = next;
    pressed = hover = {};
    Render();
}

void ControlCenter::Impl::DragTo(float x) {
    for (auto const& it : items) {
        if (it.id != drag) continue;
        const float h = ui::kSliderThumbH;
        float f = std::clamp((x - it.r.left - h / 2) / std::max(1.0f, it.r.right - it.r.left - h), 0.0f, 1.0f);
        if (drag == Id::Vol) {
            volume = f;
            speaker.SetVolume(f);
        } else {
            bright = static_cast<int>(std::lround(f * 100));
            ULONGLONG now = GetTickCount64();
            if (now - lastBrightSet >= 33) { lastBrightSet = now; svc::brightness::Set(bright); }
        }
        const Id tileId = drag == Id::Bright ? Id::DisplayTile : Id::SoundTile;
        auto tile = std::find_if(items.begin(), items.end(), [tileId](Item const& i) { return i.id == tileId; });
        if (st == St::Open && !settling && tile != items.end()) RepaintRegion(tile->r);
        else Render();
        return;
    }
}

// ---------------------------------------------------------------------------------------------
// layout + drawing

void ControlCenter::Impl::LabelRows() {
    for (auto& it : items) {
        const size_t i = static_cast<size_t>(it.arg);
        if (it.id == Id::OutDev && i < outs.size()) it.key = outs[i].id;
        else if (it.id == Id::WifiNet && i < wifiRows.size()) it.key = wifiRows[i].id;
        else if (it.id == Id::BtDev && i < btRows.size()) it.key = btRows[i].id;
    }
}

float ControlCenter::Impl::TextWidth(std::wstring const& t, IDWriteTextFormat* f) {
    winrt::com_ptr<IDWriteTextLayout> l;
    DWRITE_TEXT_METRICS tm{};
    if (SUCCEEDED(dw->CreateTextLayout(t.c_str(), static_cast<UINT32>(t.size()), f, 1000, 100, l.put()))) l->GetMetrics(&tm);
    return tm.widthIncludingTrailingWhitespace;
}

void ControlCenter::Impl::Layout() {
    using namespace ui;
    items.clear();
    const float kPowH = kRoundAction + kS2;
    const bool dense = Dense() || kHomeH + (powerOpen ? kPowH + kIslandGap : 0.0f) > MaxH();
    const float gap = dense ? kIslandGapDense : kIslandGap;
    const float clockH = dense ? kClockHDense : kClockH;
    const float pillH = dense ? kHeroPillHDense : kHeroPillH;
    const float heroH = 2 * pillH + gap;
    const float utilH = dense ? kUtilHDense : kUtilH;
    const float sliderH = dense ? kSliderIslandHDense : kSliderIslandH;
    const float footerH = dense ? kFooterHDense : kFooterH;
    const float powerH = dense ? kRoundAction : kPowH;
    const float x0 = 0, x1 = kW;
    float y = 0;
    auto add = [&](Id id, D2D1_RECT_F r, int arg = 0, float rad = kRadiusHover) { items.push_back({id, r, arg, rad}); };

    const bool accOpen = outsOpen || expand != Expand::None;
    const float slidersTotalH = cfg().showSliders ? ((bright >= 0 ? sliderH + gap : 0.0f) + sliderH + gap) : 0.0f;
    const float belowHeroH = utilH + gap + slidersTotalH + footerH + (powerOpen ? gap + powerH : 0.0f);
    const float accRowH = dense ? 30.0f : 34.0f;
    const float accHeaderH = 40.0f;
    const float accStatusH = outsOpen ? 0.0f : 20.0f;
    const float accPadB = 8.0f;
    const float minAccH = accHeaderH + accStatusH + 2 * accRowH + accPadB;

    // Clock + Date capsule island at top.
    add(Id::Clock, {x0, y, x1, y + clockH}, 0, clockH / 2);
    y += clockH + gap;

    // On short screens (768p @ 150%), fold non-active islands while an inline accordion is open so
    // the scrollable list always keeps multiple rows and every control remains inside [0, MaxH()].
    const bool fullInline = !accOpen || (y + heroH + gap + minAccH + gap + belowHeroH <= MaxH());
    const bool showHero = fullInline || !outsOpen;
    const bool showUtility = fullInline;
    const bool showDisplay = fullInline && cfg().showSliders && bright >= 0;
    const bool showSound = (fullInline || outsOpen) && cfg().showSliders;

    auto emitAccordion = [&](float budgetH) {
        const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
        const float maxBudget = std::max(accHeaderH + accStatusH + accRowH + accPadB, budgetH);
        const size_t maxCap = static_cast<size_t>(std::max(1.0f, std::floor((maxBudget - accHeaderH - accStatusH - accPadB) / accRowH)));
        const size_t wantRows = std::min<size_t>({std::max<size_t>(1, total), 5, maxCap, listCap});
        const float accH = std::min(maxBudget, accHeaderH + accStatusH + wantRows * accRowH + accPadB);
        add(Id::DeviceListTile, {x0, y, x1, y + accH}, 0, kIslandRadius);
        if (!outsOpen) {
            const float setW = 68.0f, actW = 78.0f;
            add(Id::Back, {x0 + 8, y + 6, x1 - setW - actW - 20, y + 36}, 0, kRadiusSmall);
            add(Id::DiscoveryAction, {x1 - setW - actW - 14, y + 7, x1 - setW - 14, y + 35}, 0, 14.0f);
            add(Id::RadioSettings, {x1 - setW - 8, y + 7, x1 - 8, y + 35}, 0, 14.0f);
        } else {
            add(Id::Back, {x0 + 8, y + 6, x1 - 8, y + 36}, 0, kRadiusSmall);
        }
        const float rowTop = y + accHeaderH + accStatusH;
        const size_t capacity = std::min<size_t>({maxCap, listCap, static_cast<size_t>(std::max(0.0f, std::floor((y + accH - accPadB - rowTop) / accRowH)))});
        size_t& offset = outsOpen ? outOffset : listOffset;
        size_t& visible = outsOpen ? outVisible : listVisible;
        visible = std::min(total, capacity);
        offset = std::min(offset, total - visible);
        for (size_t row = 0; row < visible; ++row) {
            const float top = rowTop + row * accRowH;
            add(outsOpen ? Id::OutDev : expand == Expand::Wifi ? Id::WifiNet : Id::BtDev,
                {x0 + 8, top, x1 - 14, top + accRowH}, static_cast<int>(offset + row), 10.0f);
        }
        y += accH + gap;
    };

    if (showHero) {
        const float col = cfg().showMedia ? (kW - gap) / 2 : kW;
        const float rx = col + gap;
        const float orb = dense ? kHeroOrbDense : kHeroOrb;
        const float ox = x0 + 12;
        auto radioCapsule = [&](float top, Id pillId, Id orbId, Id textId) {
            const float oy = top + (pillH - orb) / 2;
            add(pillId, {x0, top, col, top + pillH}, 0, pillH / 2);
            add(orbId, {ox, oy, ox + orb, oy + orb}, 0, orb / 2);
            add(textId, {ox + orb + 10, top + 6, col - 10, top + pillH - 6}, 0, kRadiusSmall);
        };
        radioCapsule(y, Id::WifiPill, Id::Wifi, Id::WifiText);
        radioCapsule(y + pillH + gap, Id::BtPill, Id::Bluetooth, Id::BtText);

        if (cfg().showMedia) {
            add(Id::MediaTile, {rx, y, x1, y + heroH}, 0, kMediaRadius);
            if (Playing().has) {
                const float btnW = dense ? 36.0f : 42.0f, btnH = dense ? 24.0f : 28.0f, btnGap = 6.0f;
                const float totalW = 3 * btnW + 2 * btnGap;
                const float bx = rx + (x1 - rx - totalW) / 2, by = y + heroH - btnH - (dense ? 8.0f : 10.0f);
                add(Id::Prev, {bx, by, bx + btnW, by + btnH}, 0, btnH / 2);
                add(Id::PlayPause, {bx + btnW + btnGap, by, bx + 2 * btnW + btnGap, by + btnH}, 0, btnH / 2);
                add(Id::Next, {bx + 2 * (btnW + btnGap), by, bx + totalW, by + btnH}, 0, btnH / 2);
            }
        }
        y += heroH + gap;

        if (expand != Expand::None) {
            const float afterAcc = (showUtility ? utilH + gap : 0.0f) +
                                   (showDisplay ? sliderH + gap : 0.0f) +
                                   (showSound ? sliderH + gap : 0.0f) +
                                   footerH + (fullInline && powerOpen ? gap + powerH : 0.0f);
            emitAccordion(MaxH() - y - gap - afterAcc);
        }
    }

    if (showUtility) {
        add(Id::UtilityTile, {x0, y, x1, y + utilH}, 0, kIslandRadius);
        const Id ids[2][4] = {{Id::Dnd, Id::Night, Id::Dark, Id::Mic}, {Id::Hotspot, Id::Airplane, Id::Snip, Id::Cast}};
        const float padX = 8.0f, padY = dense ? 4.0f : 6.0f, cgx = 6.0f, cgy = dense ? 2.0f : 4.0f;
        const float cw = (kW - 2 * padX - 3 * cgx) / 4;
        const float ch = (utilH - 2 * padY - cgy) / 2;
        for (int row = 0; row < 2; ++row) {
            for (int c = 0; c < 4; ++c) {
                const float left = x0 + padX + c * (cw + cgx);
                const float top = y + padY + row * (ch + cgy);
                add(ids[row][c], {left, top, left + cw, top + ch}, 0, dense ? 12.0f : 14.0f);
            }
        }
        y += utilH + gap;
    }

    if (showDisplay) {
        add(Id::DisplayTile, {x0, y, x1, y + sliderH}, 0, kIslandRadius);
        add(Id::Bright, {x0 + 34, y + (dense ? 22.0f : 26.0f), x1 - 34, y + sliderH - 4.0f}, 0, 12.0f);
        y += sliderH + gap;
    }

    if (showSound) {
        add(Id::SoundTile, {x0, y, x1, y + sliderH}, 0, kIslandRadius);
        const float outD = dense ? 24.0f : 28.0f;
        const float sTop = y + (dense ? 22.0f : 26.0f), sBot = y + sliderH - 4.0f;
        const float sCy = (sTop + sBot) / 2;
        const float outLeft = x1 - 12.0f - outD;
        add(Id::OutRow, {outLeft, sCy - outD / 2, x1 - 12.0f, sCy + outD / 2}, 0, outD / 2);
        add(Id::Vol, {x0 + 34, sTop, outLeft - 32.0f, sBot}, 0, 12.0f);
        y += sliderH + gap;

        if (outsOpen) {
            const float afterAcc = footerH + (fullInline && powerOpen ? gap + powerH : 0.0f);
            emitAccordion(MaxH() - y - gap - afterAcc);
        }
    }

    // Bottom floating islands: Battery capsule + 3 floating circular buttons (Lock, Settings, Power).
    {
        const float btnGap = 8.0f, b = footerH;
        add(Id::Battery, {x0, y, x1 - 3 * b - 3 * btnGap, y + footerH}, 0, footerH / 2);
        Id ids[] = {Id::Lock, Id::Settings, Id::Power};
        for (int i = 0; i < 3; ++i) {
            const float left = x1 - (3 - i) * b - (2 - i) * btnGap;
            add(ids[i], {left, y, left + b, y + b}, 0, b / 2);
        }
        y += footerH;
    }

    if (powerOpen && y + gap + powerH <= MaxH()) {
        y += gap;
        add(Id::PowerTile, {x0, y, x1, y + powerH}, 0, kIslandRadius);
        Id ids[] = {Id::PowSleep, Id::PowRestart, Id::PowShut};
        const float w3 = (kW - 16.0f - 2 * 6.0f) / 3;
        const float pRad = std::min((powerH - 12.0f) / 2, kIslandRadius - 6.0f);
        for (int i = 0; i < 3; i++) {
            const float l = x0 + 8.0f + i * (w3 + 6.0f);
            add(ids[i], {l, y + 6.0f, l + w3, y + powerH - 6.0f}, 0, pRad);
        }
        y += powerH;
    }
    height = std::min(y, MaxH());
}

// The panel follows `height`: each island visual moves smoothly to its new offset and height changes anchor at the bottom edge.
void ControlCenter::Impl::ApplySize() {
    const float oldPx = shownPx;
    const float hPx = std::ceil(height * s);
    const bool sizeChanged = (hPx != oldPx);
    if (sizeChanged) {
        rect.top = rect.bottom - static_cast<LONG>(hPx);
        shownPx = hPx;
    }
    SyncIslands(st == St::Open && !settling, oldPx);
    if (sizeChanged && st == St::Open) {
        POINT p;
        if (GetCursorPos(&p) && pressed.id == Id::None && drag == Id::None) {
            auto* it = HitAt((p.x - rect.left) / s, (p.y - rect.top) / s);
            hover = it ? *it : Item{};
            SetHover(it && Enabled(*it) ? it : nullptr);
        }
        if (api->onResized) api->onResized();
    }
}

void ControlCenter::Impl::BuildIslandVisual(IslandVis& iv, float xPx, float yPx, float wPx, float hPx, float radPx) {
    iv.outer = comp.CreateContainerVisual();
    iv.outer.Size({wPx, hPx});
    iv.outer.Offset({xPx, yPx, 0});

    if (auto sh = MakeBakedShadow(comp, gdev, wPx, hPx, radPx, kIslandShadowBlur * s, kIslandShadowY * s, theme::P().shadow)) {
        iv.shadow = sh;
        iv.outer.Children().InsertAtTop(sh);
    }

    iv.inner = comp.CreateContainerVisual();
    iv.inner.Size({wPx, hPx});
    iv.clipGeo = comp.CreateRoundedRectangleGeometry();
    iv.clipGeo.Size({wPx, hPx});
    iv.clipGeo.CornerRadius({radPx, radPx});
    iv.inner.Clip(comp.CreateGeometricClip(iv.clipGeo));
    iv.outer.Children().InsertAtTop(iv.inner);

    iv.glass = comp.CreateSpriteVisual();
    iv.glass.RelativeSizeAdjustment({1, 1});
    iv.glass.Brush(liquidMat.backdrop);
    iv.inner.Children().InsertAtTop(iv.glass);

    iv.tint = comp.CreateSpriteVisual();
    iv.tint.RelativeSizeAdjustment({1, 1});
    iv.tint.Brush(glassTintBrush);
    iv.inner.Children().InsertAtTop(iv.tint);

    if (theme::P().noise > 0 && noiseBrush) {
        iv.noise = comp.CreateSpriteVisual();
        iv.noise.RelativeSizeAdjustment({1, 1});
        iv.noise.Opacity(theme::P().noise);
        iv.noise.Brush(noiseBrush);
        iv.inner.Children().InsertAtTop(iv.noise);
    }

    if (auto lq = liquidMat.MakeLayer(comp, gdev, wPx, hPx, radPx)) {
        iv.lq = lq;
        iv.inner.Children().InsertAtTop(lq);
    }

    iv.contentSlice = comp.CreateSpriteVisual();
    iv.contentSlice.Size({std::ceil(kW * s), MaxPx()});
    iv.contentSlice.Offset({-xPx, -yPx, 0});
    iv.contentSlice.Brush(sharedSurfBrush);
    iv.inner.Children().InsertAtTop(iv.contentSlice);

    if (!liquid::On()) {
        const float t = ui::kHair * s;
        iv.rimGeo = comp.CreateRoundedRectangleGeometry();
        iv.rimGeo.Offset({t / 2, t / 2});
        iv.rimGeo.CornerRadius({std::max(0.0f, radPx - t / 2), std::max(0.0f, radPx - t / 2)});
        iv.rimGeo.Size({std::max(1.0f, wPx - t), std::max(1.0f, hPx - t)});
        iv.rimVis = comp.CreateShapeVisual();
        iv.rimVis.RelativeSizeAdjustment({1, 1});
        auto sp = comp.CreateSpriteShape(iv.rimGeo);
        sp.StrokeBrush(rimGradientBrush);
        sp.StrokeThickness(t);
        iv.rimVis.Shapes().Append(sp);
        if (edgeBrush) {
            auto edge = comp.CreateSpriteShape(iv.rimGeo);
            edge.StrokeBrush(edgeBrush);
            edge.StrokeThickness(t);
            iv.rimVis.Shapes().Append(edge);
        }
        iv.inner.Children().InsertAtTop(iv.rimVis);
    }

    iv.x = xPx;
    iv.y = yPx;
    iv.w = wPx;
    iv.h = hPx;
    iv.rad = radPx;
}

void ControlCenter::Impl::SyncIslands(bool animate, float oldPx) {
    if (!islandsLayer || !pill) return;
    const float wPx = std::ceil(kW * s);
    const float newPx = shownPx;
    const float pad = static_cast<float>(std::lround(motion::kPad * s));
    const bool reduce = settings::Get().reduceMotion || cfg().effect == settings::Effect::None;
    const float deltaTop = (oldPx > 0) ? (newPx - oldPx) : 0.0f;

    if (animate) {
        pill.StopAnimation(L"Offset");
        pill.StopAnimation(L"Size");
    }
    pill.Size({wPx, newPx});
    pill.Offset({pad, TopPx(), 0});

    std::map<Id, Item const*> active;
    for (auto const& it : items)
        if (IsIsland(it.id)) active[it.id] = &it;

    // Remove retired islands.
    for (auto it = islands.begin(); it != islands.end();) {
        if (active.count(it->first)) { ++it; continue; }
        IslandVis old = std::move(it->second);
        it = islands.erase(it);
        if (old.outer) {
            if (animate && !reduce) {
                auto batch = comp.CreateScopedBatch(wuc::CompositionBatchTypes::Animation);
                auto fade = comp.CreateScalarKeyFrameAnimation();
                fade.InsertKeyFrame(1.0f, 0.0f, comp.CreateCubicBezierEasingFunction({0.4f, 0.0f}, {1.0f, 1.0f}));
                fade.Duration(Fast(110));
                old.outer.StartAnimation(L"Opacity", fade);
                batch.End();
                batch.Completed([kids = islandsLayer.Children(), v = old.outer](auto&&, auto&&) {
                    try { kids.Remove(v); } catch (...) {}
                });
            } else {
                try { islandsLayer.Children().Remove(old.outer); } catch (...) {}
            }
        }
    }

    // Create or update active islands.
    for (auto const& [id, item] : active) {
        const float ix = std::round(item->r.left * s);
        const float iy = std::round(item->r.top * s);
        const float iw = std::max(4.0f, std::round(item->r.right * s) - ix);
        const float ih = std::max(4.0f, std::round(item->r.bottom * s) - iy);
        const float irad = std::min(item->rad * s, std::min(iw, ih) * 0.5f);

        auto found = islands.find(id);
        if (found == islands.end()) {
            IslandVis iv;
            BuildIslandVisual(iv, ix, iy, iw, ih, irad);
            islandsLayer.Children().InsertAtTop(iv.outer);
            if (animate && !reduce) {
                iv.outer.Opacity(0.0f);
                iv.outer.Offset({ix, iy - 6.0f * s, 0});
                auto op = comp.CreateScalarKeyFrameAnimation();
                op.InsertKeyFrame(0.0f, 0.0f);
                op.InsertKeyFrame(1.0f, 1.0f, comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f}));
                op.Duration(Fast(140));
                iv.outer.StartAnimation(L"Opacity", op);
                auto sp = comp.CreateSpringVector3Animation();
                sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy - 6.0f * s, 0}));
                sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy, 0}));
                sp.DampingRatio(0.84f);
                sp.Period(Fast(44));
                iv.outer.StartAnimation(L"Offset", sp);
            }
            islands.emplace(id, std::move(iv));
        } else {
            IslandVis& iv = found->second;
            const float prevY = iv.y;
            const float prevX = iv.x;
            const bool sizeDiff = std::abs(iw - iv.w) > 0.5f || std::abs(ih - iv.h) > 0.5f || std::abs(irad - iv.rad) > 0.5f;
            if (sizeDiff) {
                if (iv.outer) try { islandsLayer.Children().Remove(iv.outer); } catch (...) {}
                iv = IslandVis{};
                BuildIslandVisual(iv, ix, iy, iw, ih, irad);
                islandsLayer.Children().InsertAtTop(iv.outer);
            } else {
                iv.contentSlice.Offset({-ix, -iy, 0});
            }

            const float startY = prevY + deltaTop;
            if (animate && !reduce && (std::abs(startY - iy) > 0.5f || std::abs(prevX - ix) > 0.5f)) {
                iv.outer.StopAnimation(L"Offset");
                iv.outer.Offset({prevX, startY, 0});
                auto sp = comp.CreateSpringVector3Animation();
                sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({prevX, startY, 0}));
                sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy, 0}));
                sp.DampingRatio(0.84f);
                sp.Period(Fast(44));
                iv.outer.StartAnimation(L"Offset", sp);
            } else {
                iv.outer.StopAnimation(L"Offset");
                iv.outer.Offset({ix, iy, 0});
            }
            iv.x = ix;
            iv.y = iy;
        }
    }
}

void ControlCenter::Impl::StaggerEntrance() {
    if (settings::Get().reduceMotion || cfg().effect == settings::Effect::None || islands.empty()) return;
    std::vector<IslandVis*> order;
    order.reserve(islands.size());
    for (auto& [id, iv] : islands)
        if (iv.outer) order.push_back(&iv);
    std::sort(order.begin(), order.end(), [](IslandVis const* a, IslandVis const* b) {
        if (std::abs(a->y - b->y) > 2.0f) return a->y > b->y;
        return a->x > b->x;
    });
    for (size_t i = 0; i < order.size(); ++i) {
        IslandVis* iv = order[i];
        const auto delay = std::chrono::milliseconds(static_cast<int>(i) * 12);
        const wfn::float3 from{iv->x, iv->y + 7.0f * s, 0};
        const wfn::float3 rest{iv->x, iv->y, 0};
        iv->outer.StopAnimation(L"Opacity");
        iv->outer.StopAnimation(L"Offset");
        iv->outer.Opacity(0.0f);
        iv->outer.Offset(from);

        auto op = comp.CreateScalarKeyFrameAnimation();
        op.InsertKeyFrame(0.0f, 0.0f);
        op.InsertKeyFrame(1.0f, 1.0f, comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f}));
        op.Duration(Fast(110));
        op.DelayTime(delay);
        iv->outer.StartAnimation(L"Opacity", op);

        auto sp = comp.CreateSpringVector3Animation();
        sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>(from));
        sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>(rest));
        sp.DampingRatio(0.80f);
        sp.Period(Fast(40));
        sp.DelayTime(delay);
        iv->outer.StartAnimation(L"Offset", sp);
    }
}

void ControlCenter::Impl::Settle() {
    if (!settling) return;
    settling = false;
    if (hwnd) KillTimer(hwnd, kTimerSettle);
    if (std::exchange(needSync, false)) { SyncAll(); held = true; }
    if (std::exchange(held, false)) Render();
    Snapshot();
}

void ControlCenter::Impl::Render() {
    if (!surf || st != St::Open) return;
    if (settling) { held = true; return; }
    Layout();
    LabelRows();
    ApplySize();
    auto interop = surf.as<ICompositionDrawingSurfaceInterop>();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    POINT off{};
    if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off))) return;
    try {
        Paint(dc.get(), static_cast<float>(off.x), static_cast<float>(off.y), nullptr, nullptr);
    } catch (...) {}
    interop->EndDraw();
}

void ControlCenter::Impl::EnsureMediaWash(svc::MediaState const& ms) {
    if (!ms.has || ms.artSize <= 0 || ms.art.size() != static_cast<size_t>(ms.artSize) * ms.artSize) {
        washSize = 0;
        washPx.clear();
        washSource.clear();
        washTitle.clear();
        washArtist.clear();
        return;
    }
    if (washSize == 32 && washSource == ms.source && washTitle == ms.title && washArtist == ms.artist && !washPx.empty()) return;
    washSource = ms.source;
    washTitle = ms.title;
    washArtist = ms.artist;
    constexpr int W = 32;
    washSize = W;
    std::vector<float> r(W * W), g(W * W), b(W * W);
    for (int y = 0; y < W; ++y) {
        const int sy = std::min(ms.artSize - 1, (y * ms.artSize) / W);
        for (int x = 0; x < W; ++x) {
            const int sx = std::min(ms.artSize - 1, (x * ms.artSize) / W);
            const uint32_t p = ms.art[static_cast<size_t>(sy) * ms.artSize + sx];
            const size_t idx = static_cast<size_t>(y) * W + x;
            r[idx] = ((p >> 16) & 0xFF) / 255.0f;
            g[idx] = ((p >> 8) & 0xFF) / 255.0f;
            b[idx] = (p & 0xFF) / 255.0f;
        }
    }
    // 3-pass separable box blur (radius 4) approximates a lush Gaussian ambient wash.
    std::vector<float> tr(W * W), tg(W * W), tb(W * W);
    for (int pass = 0; pass < 3; ++pass) {
        for (int y = 0; y < W; ++y) {
            for (int x = 0; x < W; ++x) {
                float sr = 0, sg = 0, sb = 0;
                for (int k = -4; k <= 4; ++k) {
                    const int xx = std::clamp(x + k, 0, W - 1);
                    const size_t i = static_cast<size_t>(y) * W + xx;
                    sr += r[i]; sg += g[i]; sb += b[i];
                }
                const size_t o = static_cast<size_t>(y) * W + x;
                tr[o] = sr / 9.0f; tg[o] = sg / 9.0f; tb[o] = sb / 9.0f;
            }
        }
        for (int y = 0; y < W; ++y) {
            for (int x = 0; x < W; ++x) {
                float sr = 0, sg = 0, sb = 0;
                for (int k = -4; k <= 4; ++k) {
                    const int yy = std::clamp(y + k, 0, W - 1);
                    const size_t i = static_cast<size_t>(yy) * W + x;
                    sr += tr[i]; sg += tg[i]; sb += tb[i];
                }
                const size_t o = static_cast<size_t>(y) * W + x;
                r[o] = sr / 9.0f; g[o] = sg / 9.0f; b[o] = sb / 9.0f;
            }
        }
    }
    washPx.resize(W * W);
    for (int i = 0; i < W * W; ++i) {
        const float luma = 0.2126f * r[i] + 0.7152f * g[i] + 0.0722f * b[i];
        constexpr float sat = 1.75f;
        const uint32_t R = static_cast<uint32_t>(std::lround(std::clamp(luma + (r[i] - luma) * sat, 0.0f, 1.0f) * 255));
        const uint32_t G = static_cast<uint32_t>(std::lround(std::clamp(luma + (g[i] - luma) * sat, 0.0f, 1.0f) * 255));
        const uint32_t B = static_cast<uint32_t>(std::lround(std::clamp(luma + (b[i] - luma) * sat, 0.0f, 1.0f) * 255));
        washPx[i] = 0xFF000000u | (R << 16) | (G << 8) | B;
    }
}

void ControlCenter::Impl::Paint(ID2D1DeviceContext* dc, float tx, float ty, Item const* only, Item const* skip, D2D1_RECT_F const* region) {
    using namespace ui;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(tx, ty));
    if (region) dc->PushAxisAlignedClip(*region, D2D1_ANTIALIAS_MODE_ALIASED);
    dc->Clear(ColorF(0, 0.0f));
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    winrt::com_ptr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(kText, br.put());
    const auto& pal = theme::P();
    const bool isDark = theme::Dark();
    const float hair = 1.0f / s;
    constexpr float kMarkStroke = kHair + kHair / 2;

    auto box = [&](D2D1_RECT_F r, float rad, D2D1_COLOR_F c) {
        br->SetColor(c);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br.get());
    };
    auto stroke = [&](D2D1_RECT_F r, float rad, D2D1_COLOR_F c, float w = 0) {
        const float sw = w > 0 ? w : hair;
        const float h = sw / 2;
        br->SetColor(c);
        dc->DrawRoundedRectangle(D2D1::RoundedRect({r.left + h, r.top + h, r.right - h, r.bottom - h},
                                                   std::max(0.0f, rad - h), std::max(0.0f, rad - h)),
                                 br.get(), sw);
    };
    auto txt = [&](std::wstring const& t, IDWriteTextFormat* f, D2D1_RECT_F r, D2D1_COLOR_F c) {
        br->SetColor(c);
        dc->DrawText(t.c_str(), static_cast<UINT32>(t.size()), f, r, br.get());
    };
    auto glyph = [&](wchar_t g, IDWriteTextFormat* f, D2D1_RECT_F r, D2D1_COLOR_F c) { txt(std::wstring(1, g), f, r, c); };

    // Luminous Tahoe orb language: ON = crisp white disc with accent glyph (or dark half-disc for Dark Mode);
    // OFF = quiet translucent kOff disc with text ink.
    auto drawOrb = [&](D2D1_RECT_F r, bool on, bool avail, wchar_t g, bool darkMark, bool smallGlyph) {
        const float a = avail ? 1.0f : 0.40f;
        const float rad = std::min(r.right - r.left, r.bottom - r.top) / 2;
        const D2D1_COLOR_F fill = on ? ColorF(1, 1, 1, 0.98f) : kOff;
        box(r, rad, theme::A(fill, a));
        if (on && !isDark) stroke(r, rad, ColorF(0, 0, 0, 0.08f * a));
        else if (!on && avail) theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
        const D2D1_COLOR_F ink = theme::A(on ? (darkMark ? ColorF(0.08f, 0.09f, 0.11f, 0.94f) : kAccent) : kText, a);
        if (darkMark) {
            const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            const float k = rad * 0.44f;
            br->SetColor(ink);
            dc->DrawEllipse(D2D1::Ellipse({cx, cy}, k, k), br.get(), kMarkStroke);
            winrt::com_ptr<ID2D1Factory> fac;
            dc->GetFactory(fac.put());
            winrt::com_ptr<ID2D1PathGeometry> pg;
            winrt::com_ptr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(fac->CreatePathGeometry(pg.put())) && SUCCEEDED(pg->Open(sink.put()))) {
                sink->BeginFigure({cx, cy - k}, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddArc(D2D1::ArcSegment({cx, cy + k}, {k, k}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                dc->FillGeometry(pg.get(), br.get());
            }
        } else {
            glyph(g, smallGlyph ? fIconS.get() : fIcon.get(), r, ink);
        }
    };

    auto twoLines = [&](std::wstring const& title, std::wstring const& sub, D2D1_RECT_F r, float a) {
        const float cy = (r.top + r.bottom) / 2;
        txt(title, fTitle.get(), {r.left, cy - kTitleLine + 1, r.right, cy + 1}, theme::A(kText, a));
        txt(sub, fSub.get(), {r.left, cy + 1, r.right, cy + kCaptionLine + 1}, theme::A(kDim, a));
    };

    for (auto const& it : items) {
        if (only && !Same(it, *only)) continue;
        if (skip && Same(it, *skip)) continue;
        if (region && (it.r.right <= region->left || it.r.left >= region->right || it.r.bottom <= region->top || it.r.top >= region->bottom)) continue;
        auto const& r = it.r;
        const float cy = (r.top + r.bottom) / 2;
        const float on1 = Enabled(it) ? 1.0f : 0.40f;

        switch (it.id) {
            case Id::Clock: {
                wchar_t tb[32] = L"", db[64] = L"";
                SYSTEMTIME now;
                GetLocalTime(&now);
                lastMin = now.wMinute;
                GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS | TIME_NOTIMEMARKER, &now, nullptr, tb, 32);
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &now, L"ddd, d MMM", db, 64, nullptr);
                txt(tb, fTime.get(), {r.left + kS4, r.top, r.right, r.bottom}, kText);
                txt(db, fSubR.get(), {r.left, r.top, r.right - kS4, r.bottom}, kDim);
                break;
            }
            case Id::WifiPill: {
                if (wifiOn && radios.HasWifi()) box(r, it.rad, theme::A(kAccent, isDark ? 0.14f : 0.09f));
                break;
            }
            case Id::BtPill: {
                if (btOn && radios.HasBluetooth()) box(r, it.rad, theme::A(kAccent, isDark ? 0.14f : 0.09f));
                break;
            }
            case Id::Wifi: drawOrb(r, wifiOn, radios.HasWifi(), 0xE701, false, false); break;
            case Id::Bluetooth: drawOrb(r, btOn, radios.HasBluetooth(), 0xE702, false, false); break;
            case Id::WifiText: case Id::BtText: {
                const bool wifi = it.id == Id::WifiText;
                const bool avail = wifi ? radios.HasWifi() : radios.HasBluetooth();
                const bool on = wifi ? wifiOn : btOn;
                const bool open = expand == (wifi ? Expand::Wifi : Expand::Bluetooth);
                std::wstring sub;
                const wchar_t* missing = radios.Loading() ? L"Checking…" : radios.Failed() ? L"Settings" : L"Unavailable";
                if (wifi) sub = !avail ? missing : !on ? L"Off" : ssid.empty() ? L"On" : ssid;
                else {
                    sub = !avail ? missing : on ? L"On" : L"Off";
                    if (on) for (auto const& d : btRows) if (d.connected) { sub = d.name; break; }
                }
                if (avail && (wifi ? radios.WifiPending() : radios.BluetoothPending()))
                    sub = on ? L"Turning on…" : L"Turning off…";
                twoLines(wifi ? L"Wi-Fi" : L"Bluetooth", sub, {r.left, r.top, r.right - 14.0f, r.bottom}, avail ? 1.0f : 0.45f);
                if (avail) glyph(open ? 0xE70E : 0xE76C, fIconS.get(), {r.right - 14.0f, cy - 8.0f, r.right, cy + 8.0f}, open ? kAccent : kDim);
                break;
            }
            case Id::MediaTile: {
                auto const& ms = Playing();
                EnsureMediaWash(ms);
                if (ms.has && !washPx.empty()) {
                    winrt::com_ptr<ID2D1Bitmap> wbmp;
                    auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    winrt::com_ptr<ID2D1BitmapBrush> wbb;
                    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(washSize, washSize), washPx.data(), washSize * 4, &props, wbmp.put())) &&
                        SUCCEEDED(dc->CreateBitmapBrush(wbmp.get(), wbb.put()))) {
                        const float sx = (r.right - r.left) / washSize, sy = (r.bottom - r.top) / washSize;
                        wbb->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(r.left, r.top));
                        wbb->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        wbb->SetOpacity(isDark ? 0.40f : 0.22f);
                        dc->FillRoundedRectangle(D2D1::RoundedRect(r, kMediaRadius, kMediaRadius), wbb.get());
                    }
                    // Subtle legibility scrim from top to bottom so track text & buttons always clear 4.5:1.
                    winrt::com_ptr<ID2D1GradientStopCollection> stops;
                    D2D1_GRADIENT_STOP gs[2] = {
                        {0.0f, isDark ? ColorF(0.03f, 0.04f, 0.06f, 0.08f) : ColorF(1, 1, 1, 0.06f)},
                        {1.0f, isDark ? ColorF(0.03f, 0.04f, 0.06f, 0.44f) : ColorF(0.95f, 0.96f, 0.98f, 0.34f)}
                    };
                    if (SUCCEEDED(dc->CreateGradientStopCollection(gs, 2, stops.put()))) {
                        winrt::com_ptr<ID2D1LinearGradientBrush> lg;
                        if (SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({r.left, r.top}, {r.left, r.bottom}), stops.get(), lg.put()))) {
                            dc->FillRoundedRectangle(D2D1::RoundedRect(r, kMediaRadius, kMediaRadius), lg.get());
                        }
                    }
                }
                const bool compact = (r.bottom - r.top) < 126.0f;
                const float pad = 12.0f;
                const float artSz = compact ? 36.0f : 46.0f;
                const D2D1_RECT_F ar{r.left + pad, r.top + (compact ? 8.0f : 10.0f), r.left + pad + artSz, r.top + (compact ? 8.0f : 10.0f) + artSz};
                if (ms.has && ms.artSize > 0 && ms.art.size() == static_cast<size_t>(ms.artSize) * ms.artSize) {
                    winrt::com_ptr<ID2D1Bitmap> bmp;
                    auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    winrt::com_ptr<ID2D1BitmapBrush> bb;
                    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(ms.artSize, ms.artSize), ms.art.data(), ms.artSize * 4, &props, bmp.put())) &&
                        SUCCEEDED(dc->CreateBitmapBrush(bmp.get(), bb.put()))) {
                        const float k = artSz / ms.artSize;
                        bb->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(ar.left, ar.top));
                        bb->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 10.0f, 10.0f), bb.get());
                    }
                    stroke(ar, 10.0f, ColorF(1, 1, 1, isDark ? 0.22f : 0.45f));
                } else {
                    box(ar, 10.0f, theme::A(kOff, ms.has ? 1.0f : 0.65f));
                    glyph(0xE8D6, fIcon.get(), ar, theme::A(kDim, ms.has ? 1.0f : 0.75f));
                }

                // Live / Paused status badge top-right inside card.
                if (ms.has) {
                    const D2D1_RECT_F badge{r.right - pad - 54.0f, ar.top + 2.0f, r.right - pad, ar.top + 22.0f};
                    box(badge, 10.0f, ms.playing ? theme::A(kAccent, isDark ? 0.22f : 0.16f) : kOff);
                    const float bx = badge.left + 8.0f, by = badge.bottom - 5.0f;
                    const float bh[3] = {ms.playing ? 5.0f : 3.0f, ms.playing ? 10.0f : 3.0f, ms.playing ? 7.0f : 3.0f};
                    for (int i = 0; i < 3; ++i)
                        box({bx + i * 3.5f, by - bh[i], bx + i * 3.5f + 2.0f, by}, 1.0f, ms.playing ? kAccent : kDim);
                    txt(ms.playing ? L"Live" : L"Idle", fMicro.get(), {bx + 12.0f, badge.top, badge.right - 4.0f, badge.bottom}, ms.playing ? kAccent : kDim);
                }

                const float metaTop = ar.bottom + (compact ? 4.0f : 6.0f);
                const float titleH = compact ? 16.0f : 19.0f;
                const D2D1_RECT_F tr{r.left + pad, metaTop, r.right - pad, metaTop + titleH};
                const D2D1_RECT_F sr{r.left + pad, metaTop + titleH, r.right - pad, metaTop + titleH + 15.0f};
                if (ms.has) {
                    txt(ms.title.empty() ? L"Now Playing" : ms.title, fMediaTitle.get(), tr, kText);
                    if (!ms.artist.empty()) txt(ms.artist, fSub.get(), sr, kDim);
                } else {
                    txt(L"Nothing playing", fMediaTitle.get(), tr, theme::A(kText, 0.80f));
                    txt(L"Play audio in any app", fSub.get(), sr, theme::A(kDim, 0.72f));
                }
                break;
            }
            case Id::Prev: case Id::PlayPause: case Id::Next: {
                auto const& ms = Playing();
                if (!ms.has) break;
                const wchar_t g = it.id == Id::Prev ? 0xE892 : it.id == Id::Next ? 0xE893 : (ms.playing ? 0xE769 : 0xE768);
                glyph(g, it.id == Id::PlayPause ? fIconL.get() : fIcon.get(), r, theme::A(kText, on1 < 1 ? 0.35f : 1.0f));
                break;
            }
            case Id::Dnd: case Id::Night: case Id::Dark: case Id::Mic:
            case Id::Hotspot: case Id::Airplane: case Id::Snip: case Id::Cast: {
                bool on = false;
                wchar_t g = 0;
                bool darkMark = false;
                wchar_t const* label = L"";
                switch (it.id) {
                    case Id::Dnd: on = dnd; g = 0xE708; label = L"DND"; break;
                    case Id::Night: on = night; g = 0xF08C; label = L"Night"; break;
                    case Id::Dark: on = dark; darkMark = true; label = L"Dark"; break;
                    case Id::Mic: on = micMuted; g = micMuted ? 0xEC54 : 0xE720; label = micMuted ? L"Muted" : L"Mic"; break;
                    case Id::Hotspot: on = hotspotOn; g = 0xE704; label = L"Hotspot"; break;
                    case Id::Airplane: on = (radios.HasWifi() || radios.HasBluetooth()) && !wifiOn && !btOn; g = 0xE709; label = L"Plane"; break;
                    case Id::Snip: on = false; g = 0xE8C6; label = L"Snip"; break;
                    case Id::Cast: on = false; g = 0xE7F4; label = L"Cast"; break;
                    default: break;
                }
                const float cellH = r.bottom - r.top;
                const float orbD = cellH < 40.0f ? kMiniOrbDense : kMiniOrb;
                const float cx = (r.left + r.right) / 2;
                const float orbTop = r.top + (cellH < 40.0f ? 1.0f : 2.0f);
                drawOrb({cx - orbD / 2, orbTop, cx + orbD / 2, orbTop + orbD}, on, Enabled(it), g, darkMark, true);
                txt(label, fMicro.get(), {r.left, orbTop + orbD + 1.0f, r.right, r.bottom}, theme::A(on ? kText : kDim, on1));
                break;
            }
            case Id::DisplayTile:
                txt(L"Display", fLabel.get(), {r.left + 14.0f, r.top + 6.0f, r.right - 64.0f, r.top + 23.0f}, kText);
                if (bright >= 0)
                    txt(std::to_wstring(bright) + L"%", fSubR.get(), {r.right - 64.0f, r.top + 6.0f, r.right - 14.0f, r.top + 23.0f}, kDim);
                break;
            case Id::SoundTile:
                txt(L"Sound", fLabel.get(), {r.left + 14.0f, r.top + 6.0f, r.right - 88.0f, r.top + 23.0f}, kText);
                if (speaker.Available()) {
                    std::wstring volStr = muted ? L"Muted" : std::to_wstring(static_cast<int>(std::lround(volume * 100))) + L"%";
                    txt(volStr, fSubR.get(), {r.right - 84.0f, r.top + 6.0f, r.right - 14.0f, r.top + 23.0f}, kDim);
                }
                break;
            case Id::Bright: case Id::Vol: {
                const bool isVol = it.id == Id::Vol;
                const float f = isVol ? volume : std::clamp(bright / 100.0f, 0.0f, 1.0f);
                const bool avail = !isVol || speaker.Available();
                const float th = kSliderTrackH;
                const D2D1_RECT_F tr{r.left, cy - th / 2, r.right, cy + th / 2};
                // Flanking icons outside the track.
                const wchar_t leftG = isVol ? ((muted || volume <= 0.001f) ? 0xE74F : 0xE993) : 0xE706;
                const wchar_t rightG = isVol ? 0xE995 : 0xE706;
                glyph(leftG, fIconS.get(), {r.left - 24.0f, cy - 9.0f, r.left - 4.0f, cy + 9.0f}, theme::A(pal.textSoft, avail ? 0.85f : 0.40f));
                glyph(rightG, isVol ? fIconS.get() : fIcon.get(), {r.right + 4.0f, cy - 9.0f, r.right + 22.0f, cy + 9.0f}, theme::A(pal.textSoft, avail ? 0.95f : 0.40f));
                if (!avail) { box(tr, th / 2, theme::A(kOff, 0.5f)); break; }

                box(tr, th / 2, kOff);
                const float span = std::max(0.0f, (tr.right - tr.left) - kSliderThumbW);
                const float thumbCx = tr.left + kSliderThumbW / 2 + f * span;
                const D2D1_COLOR_F fillCol = isDark ? ColorF(1, 1, 1, 0.96f) : kAccent;
                box({tr.left, tr.top, std::max(tr.left + th, thumbCx), tr.bottom}, th / 2, fillCol);

                const bool dragging = drag == it.id;
                const float tw = dragging ? kSliderThumbDragW : kSliderThumbW;
                const float kh = dragging ? kSliderThumbDragH : kSliderThumbH;
                const D2D1_RECT_F pillR{thumbCx - tw / 2, cy - kh / 2, thumbCx + tw / 2, cy + kh / 2};
                if (dragging) {
                    box(pillR, kh / 2, ColorF(1, 1, 1, isDark ? 0.34f : 0.62f));
                    stroke(pillR, kh / 2, ColorF(1, 1, 1, 0.92f), 1.5f);
                } else {
                    box(pillR, kh / 2, ColorF(1, 1, 1, 0.98f));
                    if (!isDark) stroke(pillR, kh / 2, ColorF(0, 0, 0, 0.24f));
                }
                break;
            }
            case Id::OutRow: {
                const float rad = (r.right - r.left) / 2;
                box(r, rad, outsOpen ? ColorF(1, 1, 1, 0.98f) : kOff);
                if (!outsOpen) theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
                else if (!isDark) stroke(r, rad, ColorF(0, 0, 0, 0.08f));
                glyph(0xE7F5, fIconS.get(), r, theme::A(outsOpen ? kAccent : kText, on1));
                break;
            }
            case Id::Back: {
                glyph(0xE72B, fIconS.get(), {r.left + kS1, r.top, r.left + kS1 + kS6, r.bottom}, kText);
                const wchar_t* title = outsOpen ? L"Audio Output" : expand == Expand::Wifi ? L"Wi-Fi" : L"Bluetooth";
                txt(title, fTitle.get(), {r.left + kS1 + kS6 + kS1, r.top, r.right - 4.0f, r.bottom}, kText);
                const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
                const size_t offset = outsOpen ? outOffset : listOffset, visible = outsOpen ? outVisible : listVisible;
                if (outsOpen && visible && total > visible) {
                    const auto range = std::to_wstring(offset + 1) + L"–" + std::to_wstring(offset + visible) + L" / " + std::to_wstring(total);
                    txt(range, fSubR.get(), {r.right - 64.0f, r.top, r.right - kS2, r.bottom}, kDim);
                }
                break;
            }
            case Id::DiscoveryAction: {
                const bool wifi = expand == Expand::Wifi;
                auto status = wifi ? svc::WifiStatus() : svc::BtStatus();
                const bool loading = status.phase == svc::DiscoveryPhase::Loading || status.phase == svc::DiscoveryPhase::Connecting;
                const wchar_t* label = status.phase == svc::DiscoveryPhase::Connecting ? L"Connecting"
                    : loading ? L"Scanning"
                    : (status.phase == svc::DiscoveryPhase::AccessDenied || status.phase == svc::DiscoveryPhase::Unavailable) ? L"Settings"
                    : status.phase == svc::DiscoveryPhase::Failed ? L"Retry" : L"Refresh";
                box(r, it.rad, kOff);
                txt(label, fCap.get(), r, theme::A(kText, loading ? 0.45f : 1.0f));
                break;
            }
            case Id::RadioSettings:
                box(r, it.rad, kOff);
                txt(L"Settings", fCap.get(), r, kText);
                break;
            case Id::DeviceListTile: {
                const float sepY = r.top + (outsOpen ? 39.0f : 58.0f);
                box({r.left + 12.0f, sepY, r.right - 12.0f, sepY + hair}, 0, pal.line);
                const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
                const size_t offset = outsOpen ? outOffset : listOffset, visible = outsOpen ? outVisible : listVisible;
                if (visible && total > visible) {
                    const float top = r.top + 40.0f + (outsOpen ? 0.0f : 20.0f);
                    const float trackH = std::max(12.0f, r.bottom - 16.0f - top);
                    const float thumbH = std::max(kThumbMin, trackH * visible / total);
                    const float thumbY = top + (trackH - thumbH) * offset / (total - visible);
                    box({r.right - 8.0f, thumbY, r.right - 8.0f + kThumbW, thumbY + thumbH}, kThumbW / 2, kDim);
                }
                if (!outsOpen) {
                    const bool wifi = expand == Expand::Wifi;
                    auto status = wifi ? svc::WifiStatus() : svc::BtStatus();
                    const wchar_t* message = wifi ? L"New networks open Windows Settings" : L"Select earphones to connect or switch";
                    switch (status.phase) {
                        case svc::DiscoveryPhase::Idle: message = L"Refresh to find devices"; break;
                        case svc::DiscoveryPhase::Loading:
                            message = total ? L"Updating…" : wifi ? L"Looking for nearby networks…" : L"Looking for paired devices…";
                            break;
                        case svc::DiscoveryPhase::Connecting: message = L"Connecting…"; break;
                        case svc::DiscoveryPhase::Ready:
                            if (!total) message = wifi ? L"No networks found" : L"No paired devices";
                            if (wifi && status.error != ERROR_SUCCESS) message = L"Some adapters unavailable; others shown";
                            break;
                        case svc::DiscoveryPhase::AccessDenied: message = wifi ? L"Allow location access to scan for Wi-Fi" : L"Bluetooth access is blocked"; break;
                        case svc::DiscoveryPhase::Unavailable: message = wifi ? L"Wi-Fi unavailable. Check Settings." : L"Bluetooth unavailable. Check Settings."; break;
                        case svc::DiscoveryPhase::Failed: message = L"Couldn't refresh. Try again."; break;
                    }
                    txt(message, fSub.get(), {r.left + 12.0f, r.top + 38.0f, r.right - 12.0f, r.top + 58.0f}, kDim);
                } else if (!total) {
                    txt(outsLoaded ? L"No audio outputs available" : L"Looking for audio outputs…",
                        fSub.get(), {r.left + 12.0f, r.top + 42.0f, r.right - 12.0f, r.top + 64.0f}, kDim);
                }
                break;
            }
            case Id::OutDev: case Id::WifiNet: case Id::BtDev: {
                std::wstring name, sub;
                bool mark = false;
                const size_t have = it.id == Id::OutDev ? outs.size() : it.id == Id::WifiNet ? wifiRows.size() : btRows.size();
                if (static_cast<size_t>(it.arg) >= have) break;
                if (it.id == Id::OutDev) { name = outs[it.arg].name; mark = outs[it.arg].isDefault; }
                else if (it.id == Id::WifiNet) {
                    auto const& n = wifiRows[it.arg];
                    name = n.ssid; mark = n.connected;
                    sub = n.pending ? L"Connecting…" : n.connected ? L"Connected" : n.profileName.empty() ? L"Set up" : n.secure ? L"Secured" : L"Open";
                    for (int bar = 0; bar < 4; ++bar) {
                        const float left = r.left + 8.0f + bar * 3.5f;
                        box({left, cy + 6.0f - (bar + 1) * 3.0f, left + 2.0f, cy + 6.0f}, 0,
                            bar < n.bars ? kText : theme::A(kDim, 0.30f));
                    }
                } else {
                    auto const& d = btRows[it.arg];
                    name = d.name; mark = d.connected;
                    sub = d.pending ? L"Connecting…" : d.connected ? (d.audio && !d.audioDefault ? L"Switch to" : L"Connected") : d.audio ? L"Connect" : L"Paired";
                }
                const float markL = r.right - 26.0f;
                txt(name, fSub.get(), {r.left + (it.id == Id::WifiNet ? 26.0f : 8.0f), r.top, sub.empty() ? markL : markL - 82.0f, r.bottom}, mark ? kText : kDim);
                if (!sub.empty()) txt(sub, fSubR.get(), {markL - 80.0f, r.top, markL - 4.0f, r.bottom}, kDim);
                if (mark) glyph(0xE73E, fIconS.get(), {markL, r.top, r.right - 4.0f, r.bottom}, kAccent);
                break;
            }
            case Id::Battery: {
                wchar_t g = 0xE83E;
                if (battery.hasBattery) g = static_cast<wchar_t>((battery.ac ? 0xEBAB : 0xEBA0) + std::min(10, battery.percent / 10));
                glyph(g, fIcon.get(), {r.left + 12.0f, r.top, r.left + 32.0f, r.bottom}, theme::A(kText, on1));
                std::wstring cap = battery.ac ? L"Plugged in" : L"Battery";
                switch (mode) {
                    case svc::PowerMode::Efficiency: cap = L"Efficiency"; break;
                    case svc::PowerMode::Balanced: cap = L"Balanced"; break;
                    case svc::PowerMode::Performance: case svc::PowerMode::Max: cap = L"Performance"; break;
                    default: break;
                }
                const std::wstring line = battery.hasBattery ? (std::to_wstring(battery.percent) + L"% · " + cap) : cap;
                txt(line, fLabel.get(), {r.left + 36.0f, r.top, r.right - 10.0f, r.bottom}, kText);
                break;
            }
            case Id::Settings: glyph(0xE713, fIcon.get(), r, kText); break;
            case Id::Lock: glyph(0xE72E, fIcon.get(), r, kText); break;
            case Id::Power: {
                if (powerOpen) {
                    const float rad = (r.right - r.left) / 2;
                    box(r, rad, ColorF(1, 1, 1, 0.98f));
                }
                glyph(0xE7E8, fIcon.get(), r, powerOpen ? kAccent : kText);
                break;
            }
            case Id::PowSleep: case Id::PowRestart: case Id::PowShut:
                box(r, it.rad, kOff);
                txt(it.id == Id::PowSleep ? L"Sleep" : it.id == Id::PowRestart ? L"Restart" : L"Shut down", fBtn.get(), r, kText);
                break;
            default: break;
        }
    }

    if (kbFocus && !only && focus.id != Id::None) {
        for (auto const& it : items) {
            if (!Same(it, focus)) continue;
            D2D1_RECT_F fr = it.r;
            float rad = it.rad;
            if (it.id == Id::Bright || it.id == Id::Vol) {
                const float fcy = (fr.top + fr.bottom) / 2;
                fr = {fr.left, fcy - kSliderThumbH / 2 - 2.0f, fr.right, fcy + kSliderThumbH / 2 + 2.0f};
                rad = (fr.bottom - fr.top) / 2;
            }
            const float o = kFocusGap + kFocusRing / 2;
            br->SetColor(kAccent);
            dc->DrawRoundedRectangle(D2D1::RoundedRect({fr.left - o, fr.top - o, fr.right + o, fr.bottom + o}, rad + o, rad + o), br.get(), kFocusRing);
        }
    }
    if (region) dc->PopAxisAlignedClip();
}

void ControlCenter::Impl::RepaintRegion(D2D1_RECT_F r) {
    if (!surf || st != St::Open) return;
    const RECT px{static_cast<LONG>(std::floor(r.left * s)), static_cast<LONG>(std::floor(r.top * s)),
                  static_cast<LONG>(std::ceil(r.right * s)), static_cast<LONG>(std::ceil(r.bottom * s))};
    auto interop = surf.as<ICompositionDrawingSurfaceInterop>();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    POINT off{};
    if (FAILED(interop->BeginDraw(&px, __uuidof(ID2D1DeviceContext), dc.put_void(), &off))) return;
    try {
        const D2D1_RECT_F region{px.left / s, px.top / s, px.right / s, px.bottom / s};
        Paint(dc.get(), static_cast<float>(off.x - px.left), static_cast<float>(off.y - px.top), nullptr, nullptr, &region);
    } catch (...) {}
    interop->EndDraw();
}

// HALO_CC_SNAPSHOT=<file.png>: writes a PNG with stand-in glass rendered independently per floating island.
void ControlCenter::Impl::Snapshot() {
    wchar_t path[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"HALO_CC_SNAPSHOT", path, MAX_PATH)) return;
    const UINT w = static_cast<UINT>(std::ceil(kW * s)), h = static_cast<UINT>(std::ceil(height * s));
    winrt::com_ptr<IWICImagingFactory> wic;
    winrt::com_ptr<IWICBitmap> bmp;
    winrt::com_ptr<ID2D1Factory> fac;
    winrt::com_ptr<ID2D1RenderTarget> rt;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), wic.put_void())) ||
        FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bmp.put())) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, fac.put())) ||
        FAILED(fac->CreateWicBitmapRenderTarget(bmp.get(), D2D1::RenderTargetProperties(), rt.put())))
        return;
    auto dc = rt.try_as<ID2D1DeviceContext>();
    if (!dc) return;
    const auto t = theme::Glass(cfg()).tint;
    const float k = t.a / 255.0f, back = theme::Dark() ? 0.22f : 0.75f;
    auto mix = [&](uint8_t c) { return c / 255.0f * k + back * (1 - k); };
    dc->BeginDraw();
    dc->Clear(ColorF(0, 0.0f));
    winrt::com_ptr<ID2D1SolidColorBrush> glass, rim;
    dc->CreateSolidColorBrush(ColorF(mix(t.r), mix(t.g), mix(t.b), 1), glass.put());
    dc->CreateSolidColorBrush(ColorF(1, 1, 1, theme::Dark() ? 0.22f : 0.65f), rim.put());
    for (auto const& it : items) {
        if (!IsIsland(it.id)) continue;
        const float rad = std::min(it.rad, std::min(it.r.right - it.r.left, it.r.bottom - it.r.top) * 0.5f);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect({it.r.left * s, it.r.top * s, it.r.right * s, it.r.bottom * s}, rad * s, rad * s);
        dc->FillRoundedRectangle(rr, glass.get());
        dc->DrawRoundedRectangle(rr, rim.get(), 1.0f);
    }
    winrt::com_ptr<ID2D1BitmapRenderTarget> layerRt;
    if (SUCCEEDED(dc->CreateCompatibleRenderTarget(D2D1::SizeF(static_cast<float>(w), static_cast<float>(h)), layerRt.put()))) {
        if (auto ldc = layerRt.try_as<ID2D1DeviceContext>()) {
            ldc->BeginDraw();
            try { Paint(ldc.get(), 0, 0, nullptr, nullptr); } catch (...) {}
            ldc->EndDraw();
            winrt::com_ptr<ID2D1Bitmap> painted;
            layerRt->GetBitmap(painted.put());
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->DrawBitmap(painted.get());
        }
    }
    dc->EndDraw();
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> enc;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(stream.put())) || FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.put())) ||
        FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(frame.put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)))
        return;
    frame->WriteSource(bmp.get(), nullptr);
    frame->Commit();
    enc->Commit();
    svc::Log(std::wstring(L"snapshot -> ") + path);
}

// ---------------------------------------------------------------------------------------------
// building blocks

void ControlCenter::Impl::BuildFonts() {
    if (dw) return;
    winrt::check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.put())));
    auto mk = [&](winrt::com_ptr<IDWriteTextFormat>& out, wchar_t const* family, DWRITE_FONT_WEIGHT w, float size,
                  DWRITE_TEXT_ALIGNMENT al, DWRITE_PARAGRAPH_ALIGNMENT pa) {
        winrt::check_hresult(dw->CreateTextFormat(family, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out.put()));
        out->SetTextAlignment(al);
        out->SetParagraphAlignment(pa);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        winrt::com_ptr<IDWriteInlineObject> sign;
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.get(), sign.put()))) out->SetTrimming(&trim, sign.get());
    };
    const auto L = DWRITE_TEXT_ALIGNMENT_LEADING, C = DWRITE_TEXT_ALIGNMENT_CENTER, T = DWRITE_TEXT_ALIGNMENT_TRAILING;
    const auto N = DWRITE_PARAGRAPH_ALIGNMENT_NEAR, M = DWRITE_PARAGRAPH_ALIGNMENT_CENTER;
    const auto SB = DWRITE_FONT_WEIGHT_SEMI_BOLD, R = DWRITE_FONT_WEIGHT_NORMAL;
    mk(fTitle, ui::kFontText, SB, ui::kBody, L, M);
    mk(fSub, ui::kFontText, R, ui::kCaption, L, M);
    mk(fSubR, ui::kFontText, R, ui::kCaption, T, M);
    mk(fBatt, ui::kFontText, SB, ui::kBody, L, M);
    mk(fIcon, ui::kFontIcons, R, ui::kIcon, C, M);
    mk(fIconS, ui::kFontIcons, R, ui::kIconSmall, C, M);
    mk(fIconL, ui::kFontIcons, R, 18.0f, C, M);
    mk(fCap, ui::kFontText, R, ui::kCaption, C, M);
    mk(fTime, ui::kFontDisplay, SB, ui::kHeading, L, M);
    mk(fDate, ui::kFontText, R, ui::kCaption, L, N);
    mk(fBtn, ui::kFontText, SB, ui::kBody, C, M);
    mk(fLabel, ui::kFontText, SB, 12.5f, L, M);
    mk(fMicro, ui::kFontText, SB, 10.5f, C, M);
    mk(fMediaTitle, ui::kFontText, SB, 13.0f, L, M);
}

wuc::CompositionBrush ControlCenter::Impl::NoiseBrush(int w, int h) {
    auto surface = gdev.CreateDrawingSurface({static_cast<float>(w), static_cast<float>(h)},
                                             winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                             winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
    auto interop = surface.as<ICompositionDrawingSurfaceInterop>();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    POINT off{};
    winrt::check_hresult(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off));
    try {
        std::vector<uint32_t> px(static_cast<size_t>(w) * h);
        uint32_t seed = 0x2545F491;
        for (auto& p : px) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            uint32_t g = seed & 0xFF;
            p = 0xFF000000 | g << 16 | g << 8 | g;
        }
        winrt::com_ptr<ID2D1Bitmap> bmp;
        auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::check_hresult(dc->CreateBitmap(D2D1::SizeU(w, h), px.data(), w * 4, &props, bmp.put()));
        D2D1_RECT_F dest = D2D1::RectF(static_cast<float>(off.x), static_cast<float>(off.y), static_cast<float>(off.x + w), static_cast<float>(off.y + h));
        dc->DrawBitmap(bmp.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
    } catch (...) {
        interop->EndDraw();
        throw;
    }
    winrt::check_hresult(interop->EndDraw());
    auto brush = comp.CreateSurfaceBrush(surface);
    brush.Stretch(wuc::CompositionStretch::None);
    return brush;
}

void ControlCenter::Impl::BuildVisuals() {
    const float wPx = std::ceil(kW * s), hPx = std::ceil(height * s), pad = static_cast<float>(std::lround(motion::kPad * s));
    winrt::check_hresult(comp.as<ICompositorDesktopInterop>()->CreateDesktopWindowTarget(hwnd, TRUE, winrt::put_abi(target)));
    root = comp.CreateContainerVisual();
    root.RelativeSizeAdjustment({1, 1});
    target.Root(root);

    pill = comp.CreateContainerVisual();
    pill.Size({wPx, hPx});
    pill.Offset({pad, TopPx(), 0});
    root.Children().InsertAtTop(pill);

    islandsLayer = comp.CreateContainerVisual();
    islandsLayer.RelativeSizeAdjustment({1, 1});
    pill.Children().InsertAtTop(islandsLayer);

    liquidMat.Init(comp, s);

    const auto glassTint = theme::Glass(cfg()).tint;
    glassTintBrush = comp.CreateColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(glassTint.a, glassTint.r, glassTint.g, glassTint.b));

    try {
        if (theme::P().noise > 0 && (!noiseBrush || noiseW != static_cast<int>(wPx))) {
            noiseBrush = NoiseBrush(static_cast<int>(wPx), static_cast<int>(std::ceil(kMaxH * s)));
            noiseW = static_cast<int>(wPx);
        }
    } catch (...) {}

    if (!liquid::On()) {
        auto gradient = comp.CreateLinearGradientBrush();
        gradient.MappingMode(wuc::CompositionMappingMode::Relative);
        gradient.StartPoint({0, 0});
        gradient.EndPoint({0, 1});
        auto stop = [&](float at, theme::Argb c) { gradient.ColorStops().Append(comp.CreateColorGradientStop(at, theme::C(c))); };
        stop(0.0f, theme::P().rimTop); stop(0.35f, theme::P().rimMid); stop(0.7f, theme::P().rimLow); stop(1.0f, theme::P().rimBottom);
        rimGradientBrush = gradient;
        if (theme::P().edge.a) edgeBrush = comp.CreateColorBrush(theme::C(theme::P().edge));
    }

    surf = gdev.CreateDrawingSurface({wPx, MaxPx()}, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                     winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
    sharedSurfBrush = comp.CreateSurfaceBrush(surf);
    sharedSurfBrush.Stretch(wuc::CompositionStretch::None);
    sharedSurfBrush.HorizontalAlignmentRatio(0);
    sharedSurfBrush.VerticalAlignmentRatio(0);

    hv = comp.CreateShapeVisual();
    hv.RelativeSizeAdjustment({1, 1});
    hv.Opacity(0);
    hvGeo = comp.CreateRoundedRectangleGeometry();
    auto hs = comp.CreateSpriteShape(hvGeo);
    hvBrush = comp.CreateColorBrush(Col(theme::P().fillHover));
    hs.FillBrush(hvBrush);
    hv.Shapes().Append(hs);
    pill.Children().InsertAtTop(hv);
    hvShown = false;

    fx = comp.CreateContainerVisual();
    fx.RelativeSizeAdjustment({1, 1});
    pill.Children().InsertAtTop(fx);
}

// ---------------------------------------------------------------------------------------------
// public

ControlCenter::ControlCenter(HINSTANCE inst, HWND owner, wuc::Compositor comp, wuc::CompositionGraphicsDevice gdev)
    : m(std::make_unique<Impl>(this, inst, owner, std::move(comp), std::move(gdev))) {
    m->RegisterClasses();
    svc::brightness::Probe(m->hot, 0);
    m->media.Start(m->hot, kMsgMedia, [p = m.get()] { if (p->st == Impl::St::Open) p->Render(); });
    m->radios.Start(m->hot, kMsgRadios);
    m->speaker.Bind(eRender, m->hot, kMsgAudio);
    m->mic.Bind(eCapture, m->hot, kMsgMic);
    m->SyncSpeaker();
    m->SyncMic();
}

ControlCenter::~ControlCenter() {
    m->media.Stop();
    m->radios.Stop();
    m->speaker.Unbind();
    m->mic.Unbind();
    try { m->Teardown(); } catch (...) {}
    if (m->hot) DestroyWindow(m->hot);
}

void ControlCenter::OnSettingsChanged() {
    m->stale = true;
    if (m->st == Impl::St::Open) m->Close();
    else if (m->st == Impl::St::Closed && m->hwnd) m->Teardown();
}
void ControlCenter::Toggle() { IsOpen() ? Close() : Open(); }
void ControlCenter::Open(bool byPointer) { m->Open(byPointer); }
void ControlCenter::Close() { m->Close(); }
bool ControlCenter::IsOpen() const { return m->st == Impl::St::Open; }
RECT ControlCenter::PanelRectScreen() const { return m->st == Impl::St::Closed ? RECT{} : m->rect; }
HWND ControlCenter::Hwnd() const { return m->st == Impl::St::Closed ? nullptr : m->hwnd; }

}  // namespace halo
