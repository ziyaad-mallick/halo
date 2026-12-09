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

// Geometry, all from tokens.h: 380 x 550 px 2-half / 4-cell Tahoe module grid (1:1.45 ratio, 12 px gaps).
// The window keeps motion::kPad of empty margin on every side so shadows and springs never clip;
// everything below is in panel coordinates (logical px).
constexpr float kW = ui::kCcW;
constexpr float kTitleLine = 17.5f, kCaptionLine = 15.0f;
constexpr float kMaxH = 900, kMargin = ui::kS2;
constexpr float kHomeH = ui::kCcTopH + ui::kCcGap + (2 * ui::kCcRow + ui::kCcGap) + ui::kCcGap + (3 * ui::kCcRow + 2 * ui::kCcGap) + ui::kCcGap + 2 * ui::kCcSliderH + ui::kCcGap;

constexpr UINT kMsgAudio = WM_APP + 1, kMsgMic = WM_APP + 2, kMsgRadios = WM_APP + 3, kMsgBright = WM_APP + 4,
               kMsgMedia = WM_APP + 5, kMsgWifi = WM_APP + 6, kMsgBt = WM_APP + 7, kMsgLate = WM_APP + 8,
               kMsgOutputs = WM_APP + 10, kMsgTestClick = WM_APP + 30;
constexpr UINT_PTR kTimerClose = 1, kTimerChord = 2, kTimerClock = 3, kTimerLeave = 4, kTimerSettle = 5;
constexpr UINT kSettleMs = 240;
constexpr UINT kLeaveTickMs = 50, kLeaveMs = 200;
constexpr float kLeaveSlack = 18, kSliderStep = 0.05f;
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
        case Id::DisplayTile:
        case Id::SoundTile:
        case Id::DeviceListTile:
        case Id::PowerTile:
        case Id::Lock:
        case Id::Settings:
        case Id::Power:
        case Id::Battery:
        case Id::Dark:
        case Id::Night:
        case Id::Dnd:
        case Id::Mic:
        case Id::Hotspot:
        case Id::Airplane:
        case Id::Snip:
        case Id::Cast:
            return true;
        default:
            return false;
    }
}

// Passive items hold an island surface or container; pointer and keyboard focus skip them.
bool Passive(Id id) {
    return id == Id::WifiPill || id == Id::BtPill || id == Id::DisplayTile || id == Id::SoundTile ||
           id == Id::MediaTile || id == Id::PowerTile || id == Id::DeviceListTile;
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
    wuc::ContainerVisual root{nullptr}, pill{nullptr}, islandsLayer{nullptr};
    wuc::ShapeVisual hv{nullptr};
    wuc::CompositionDrawingSurface surf{nullptr};
    wuc::CompositionSurfaceBrush sharedSurfBrush{nullptr};
    wuc::CompositionBrush glassTintBrush{nullptr}, rimGradientBrush{nullptr}, edgeBrush{nullptr};
    wuc::CompositionRoundedRectangleGeometry hvGeo{nullptr};
    wuc::CompositionColorBrush hvBrush{nullptr};
    bool hvShown = false;
    float shownPx = 0;
    liquid::Material liquidMat;
    Id pressedIsland = Id::None;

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
    winrt::com_ptr<IDWriteTextFormat> fTime, fDate, fTitle, fSub, fSubR, fIcon, fIconS, fIconOrb, fIconL, fCap, fBtn, fLabel, fRow, fMenuTitle;
    wuc::CompositionBrush noiseBrush{nullptr};
    int noiseW = 0;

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
    ULONGLONG outSince = 0, resizeGraceUntil = 0;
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
    Id IslandFor(Id id) const;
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
            demoMedia.artSize = 192;
            constexpr int N = 192;
            demoMedia.art.reserve(N * N);
            for (int y = 0; y < N; ++y)
                for (int x = 0; x < N; ++x) {
                    const float u = x / 191.0f, v = y / 191.0f;
                    const float d = std::clamp(0.65f * u + 0.35f * (1.0f - v), 0.0f, 1.0f);
                    const float dx = u - 0.56f, dy = v - 0.44f, rad = std::sqrt(dx * dx + dy * dy);
                    const float glow = std::exp(-rad * rad * 9.0f);
                    const float ring = (rad > 0.19f && rad < 0.22f) ? 0.25f : 0.0f;
                    const float r = std::clamp(0.18f + 0.68f * d + 0.30f * glow + ring, 0.0f, 1.0f);
                    const float g = std::clamp(0.12f + 0.22f * d + 0.42f * glow + ring * 0.6f, 0.0f, 1.0f);
                    const float b = std::clamp(0.38f + 0.12f * (1.0f - d) + 0.28f * glow, 0.0f, 1.0f);
                    auto ch = [](float c) { return static_cast<uint32_t>(std::lround(c * 255.0f)); };
                    demoMedia.art.push_back(0xFF000000u | (ch(r) << 16) | (ch(g) << 8) | ch(b));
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
    pressedIsland = Id::None;
    outSince = 0;
    resizeGraceUntil = 0;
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
            iv.outer.StopAnimation(L"Scale");
            iv.outer.Scale({1.0f, 1.0f, 1.0f});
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
    pressedIsland = Id::None;
    outSince = 0;
    resizeGraceUntil = 0;
    sharedSurfBrush = nullptr;
    glassTintBrush = rimGradientBrush = edgeBrush = nullptr;
    surf = nullptr; islandsLayer = nullptr; hv = nullptr; hvGeo = nullptr;
    hvBrush = nullptr; pill = nullptr; root = nullptr; target = nullptr;
    items.clear();
    rect = {};
    if (wasOpen && api->onHidden) api->onHidden();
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

Id ControlCenter::Impl::IslandFor(Id id) const {
    if (expand == Expand::None) {
        if (id == Id::Wifi || id == Id::WifiText) return Id::WifiPill;
        if (id == Id::Bluetooth || id == Id::BtText) return Id::BtPill;
    }
    switch (id) {
        case Id::Clock: case Id::Lock: case Id::Settings: case Id::Power:
        case Id::Battery: case Id::Dark: case Id::Night: case Id::Dnd:
        case Id::Mic: case Id::Hotspot: case Id::Airplane: case Id::Snip: case Id::Cast:
            return id;
        default:
            return Id::None;
    }
}

void ControlCenter::Impl::PressFeedback(Item const* it) {
    if (!hv || !hvBrush) return;
    const auto& p = theme::P();
    if (!it) {
        hvBrush.Color(Col(p.fillHover));
        if (pressedIsland != Id::None) {
            const Id relId = std::exchange(pressedIsland, Id::None);
            if (auto found = islands.find(relId); found != islands.end() && found->second.outer) {
                auto& iv = found->second;
                if (settings::Get().reduceMotion || cfg().effect == settings::Effect::None) {
                    iv.outer.StopAnimation(L"Scale");
                    iv.outer.Scale({1.0f, 1.0f, 1.0f});
                } else {
                    iv.outer.CenterPoint({iv.w / 2, iv.h / 2, 0});
                    auto sp = comp.CreateSpringVector3Animation();
                    sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({1.0f, 1.0f, 1.0f}));
                    sp.DampingRatio(0.55f);
                    sp.Period(Fast(50));
                    iv.outer.StartAnimation(L"Scale", sp);
                }
            }
        }
        return;
    }
    if (const Id isId = IslandFor(it->id); isId != Id::None) {
        SetHover(nullptr);
        if (auto found = islands.find(isId); found != islands.end() && found->second.outer) {
            pressedIsland = isId;
            auto& iv = found->second;
            if (!settings::Get().reduceMotion && cfg().effect != settings::Effect::None) {
                iv.outer.CenterPoint({iv.w / 2, iv.h / 2, 0});
                auto sc = comp.CreateVector3KeyFrameAnimation();
                sc.InsertKeyFrame(1.0f, {0.95f, 0.95f, 1.0f}, comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f}));
                sc.Duration(Fast(80));
                iv.outer.StartAnimation(L"Scale", sc);
            }
        }
        return;
    }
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
    if (PtInRect(&rect, p)) { entered = true; resizeGraceUntil = 0; }
    if (GetTickCount64() < resizeGraceUntil) { outSince = 0; return; }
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
            break;
        case Id::Bluetooth:
            if (!radios.HasBluetooth()) return;
            btOn = !btOn;
            radios.SetBluetooth(btOn);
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
            break;
        case Id::Hotspot:
            if (!hotspotAvail) return;
            hotspotOn = !hotspotOn;
            Render();
            SetHotspotAsync(hotspotOn);
            break;
        case Id::WifiText:
            if (!radios.HasWifi()) return;
            outsOpen = powerOpen = false;
            listOffset = 0;
            expand = expand == Expand::Wifi ? Expand::None : Expand::Wifi;
            resizeGraceUntil = GetTickCount64() + 1500;
            outSince = 0;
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
            resizeGraceUntil = GetTickCount64() + 1500;
            outSince = 0;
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
            break;
        case Id::Dark:
            dark = !dark;
            svc::SetDarkMode(dark);
            if (!svc::DryRun()) dark = svc::ReadDarkMode();
            break;
        case Id::Night:
            night = !night;
            svc::SetNightLight(night);
            if (!svc::DryRun()) night = svc::ReadNightLight();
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
            resizeGraceUntil = GetTickCount64() + 1500;
            outSince = 0;
            break;
        case Id::PowSleep: RunPowerAfterClose(0); return;
        case Id::PowRestart: RunPowerAfterClose(1); return;
        case Id::PowShut: RunPowerAfterClose(2); return;
        case Id::Mic:
            if (!mic.Available()) return;
            micMuted = !micMuted;
            mic.SetMute(micMuted);
            break;
        case Id::OutRow:
            expand = Expand::None;
            powerOpen = false;
            outsOpen = !outsOpen;
            resizeGraceUntil = GetTickCount64() + 1500;
            outSince = 0;
            outOffset = 0;
            break;
        case Id::Back:
            expand = Expand::None;
            outsOpen = false;
            resizeGraceUntil = GetTickCount64() + 1500;
            outSince = 0;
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
        const float f = std::clamp((x - it.r.left) / std::max(1.0f, it.r.right - it.r.left), 0.0f, 1.0f);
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
    const bool dense = Dense() || kHomeH > MaxH();
    const float g = dense ? kCcGapDense : kCcGap;
    const float row = dense ? kCcRowDense : kCcRow;
    const float orb = dense ? kCcOrbDense : kCcOrb;
    const float rad = dense ? kCcTileRadiusDense : kCcTileRadius;
    const float sliderH = dense ? kCcSliderHDense : kCcSliderH;
    const float topH = dense ? kCcTopHDense : kCcTopH;
    const float headH = dense ? kCcMenuHeadHDense : kCcMenuHeadH;
    const float menuRowH = dense ? kCcMenuRowHDense : kCcMenuRowH;
    const float powerH = dense ? kCcPowerHDense : kCcPowerH;
    const float x0 = 0, x1 = kW;
    auto add = [&](Id id, D2D1_RECT_F r, int arg = 0, float cr = kRadiusHover) { items.push_back({id, r, arg, cr}); };

    // Dedicated full menu page for Wi-Fi or Bluetooth (preserves Home height so cursor stays inside).
    if (expand != Expand::None) {
        const float statusH = 20.0f, padB = 8.0f;
        const size_t total = expand == Expand::Wifi ? wifiRows.size() : btRows.size();
        const size_t maxCap = static_cast<size_t>(std::max(1.0f, std::floor((MaxH() - headH - statusH - padB) / menuRowH)));
        const size_t cap = std::min(maxCap, listCap);
        listVisible = std::min(total, cap);
        listOffset = std::min(listOffset, total - listVisible);
        const size_t shownRows = std::max<size_t>(1, listVisible);
        const float denseHomeH = kCcTopHDense + kCcGapDense + (2 * kCcRowDense + kCcGapDense) + kCcGapDense + (3 * kCcRowDense + 2 * kCcGapDense) + kCcGapDense + 2 * kCcSliderHDense + kCcGapDense;
        const float targetH = std::min(MaxH(), dense ? denseHomeH : kHomeH);
        const float tileH = std::min(MaxH(), std::max(targetH, headH + statusH + shownRows * menuRowH + padB));
        add(Id::DeviceListTile, {x0, 0, x1, tileH}, 0, rad);
        add(Id::Back, {x0 + 8.0f, 8.0f, 168.0f, headH - 8.0f}, 0, (headH - 16.0f) / 2);
        const float swW = 42.0f, swH = 24.0f, actD = 30.0f;
        const float swRight = x1 - 16.0f, swLeft = swRight - swW;
        const float cyH = headH / 2;
        add(expand == Expand::Wifi ? Id::Wifi : Id::Bluetooth, {swLeft, cyH - swH / 2, swRight, cyH + swH / 2}, 0, swH / 2);
        const float setRight = swLeft - 10.0f, setLeft = setRight - actD;
        add(Id::RadioSettings, {setLeft, cyH - actD / 2, setRight, cyH + actD / 2}, 0, actD / 2);
        const float refRight = setLeft - 6.0f, refLeft = refRight - actD;
        add(Id::DiscoveryAction, {refLeft, cyH - actD / 2, refRight, cyH + actD / 2}, 0, actD / 2);
        const float rowTop = headH + statusH;
        for (size_t rIdx = 0; rIdx < listVisible; ++rIdx) {
            const float top = rowTop + rIdx * menuRowH;
            add(expand == Expand::Wifi ? Id::WifiNet : Id::BtDev, {x0 + 8.0f, top, x1 - 8.0f, top + menuRowH}, static_cast<int>(listOffset + rIdx), 12.0f);
        }
        height = std::min(tileH, MaxH());
        return;
    }

    // Home mode: top Clock + system action circles row.
    float y = 0;
    add(Id::Clock, {x0, y, x1 - 3 * topH - 3 * kCcSysGap, y + topH}, 0, topH / 2);
    {
        Id sysIds[] = {Id::Lock, Id::Settings, Id::Power};
        for (int i = 0; i < 3; ++i) {
            const float left = x1 - (3 - i) * topH - (2 - i) * kCcSysGap;
            add(sysIds[i], {left, y, left + topH, y + topH}, 0, topH / 2);
        }
    }
    y += topH + g;

    if (powerOpen && y + powerH <= MaxH()) {
        add(Id::PowerTile, {x0, y, x1, y + powerH}, 0, powerH / 2);
        Id pIds[] = {Id::PowSleep, Id::PowRestart, Id::PowShut};
        const float w3 = (kW - 12.0f - 2 * 6.0f) / 3;
        const float pRad = (powerH - 12.0f) / 2;
        for (int i = 0; i < 3; ++i) {
            const float left = x0 + 6.0f + i * (w3 + 6.0f);
            add(pIds[i], {left, y + 6.0f, left + w3, y + powerH - 6.0f}, 0, pRad);
        }
        y += powerH + g;
    }

    const float heroH = 2 * row + g;
    const float togglesH = 3 * row + 2 * g;
    const float outHeaderH = 44.0f, outRowH = dense ? 30.0f : 36.0f, outPadB = 8.0f;
    const float minOutsH = outsOpen ? (outHeaderH + 2 * outRowH + outPadB) : 0.0f;

    bool showHero = true;
    bool showToggles = true;
    bool showDisplay = cfg().showSliders && bright >= 0;
    bool showSound = cfg().showSliders;

    auto neededFromY = [&]() {
        float h = y;
        bool any = false;
        auto pushBlock = [&](float bh) {
            if (any) h += g;
            h += bh;
            any = true;
        };
        if (showHero) pushBlock(heroH);
        if (showToggles) pushBlock(togglesH);
        if (showDisplay) pushBlock(sliderH);
        if (showSound) pushBlock(sliderH);
        if (outsOpen) pushBlock(minOutsH);
        return h;
    };
    if (neededFromY() > MaxH()) showToggles = false;
    if (neededFromY() > MaxH()) showDisplay = false;
    if (outsOpen && neededFromY() > MaxH()) showHero = false;

    bool anySection = false;
    auto advanceGap = [&]() {
        if (anySection) y += g;
        anySection = true;
    };

    if (showHero) {
        advanceGap();
        const float half = (kW - g) / 2;
        const float colW = cfg().showMedia ? half : kW;
        const float orbInY = (row - orb) / 2, orbInX = 12.0f;
        auto heroPill = [&](float top, Id pillId, Id orbId, Id textId) {
            add(pillId, {x0, top, colW, top + row}, 0, row / 2);
            add(orbId, {x0 + orbInX, top + orbInY, x0 + orbInX + orb, top + orbInY + orb}, 0, orb / 2);
            add(textId, {x0 + orbInX + orb + 4.0f, top + 6.0f, colW - 8.0f, top + row - 6.0f}, 0, (row - 12.0f) / 2);
        };
        heroPill(y, Id::WifiPill, Id::Wifi, Id::WifiText);
        heroPill(y + row + g, Id::BtPill, Id::Bluetooth, Id::BtText);

        if (cfg().showMedia) {
            const float mx = half + g;
            add(Id::MediaTile, {mx, y, x1, y + heroH}, 0, rad);
            if (Playing().has) {
                const float btnW = dense ? 34.0f : 42.0f, btnH = dense ? 24.0f : 28.0f, btnGap = 6.0f;
                const float totalW = 3 * btnW + 2 * btnGap;
                const float bx = mx + (x1 - mx - totalW) / 2;
                const float by = y + heroH - (dense ? 7.0f : 10.0f) - btnH;
                add(Id::Prev, {bx, by, bx + btnW, by + btnH}, 0, btnH / 2);
                add(Id::PlayPause, {bx + btnW + btnGap, by, bx + 2 * btnW + btnGap, by + btnH}, 0, btnH / 2);
                add(Id::Next, {bx + 2 * (btnW + btnGap), by, bx + totalW, by + btnH}, 0, btnH / 2);
            }
        }
        y += heroH;
    }

    if (showToggles) {
        advanceGap();
        const float half = (kW - g) / 2;
        const float cellW = (half - g) / 2;
        add(Id::Dark, {x0, y, x0 + half, y + row}, 0, row / 2);
        add(Id::Dnd, {half + g, y, half + g + cellW, y + row}, 0, row / 2);
        add(Id::Mic, {x1 - cellW, y, x1, y + row}, 0, row / 2);
        const float r4 = y + row + g;
        add(Id::Hotspot, {x0, r4, x0 + cellW, r4 + row}, 0, row / 2);
        add(Id::Airplane, {cellW + g, r4, half, r4 + row}, 0, row / 2);
        add(Id::Night, {half + g, r4, x1, r4 + row}, 0, row / 2);
        const float r5 = y + 2 * (row + g);
        add(Id::Battery, {x0, r5, x0 + half, r5 + row}, 0, row / 2);
        add(Id::Snip, {half + g, r5, half + g + cellW, r5 + row}, 0, row / 2);
        add(Id::Cast, {x1 - cellW, r5, x1, r5 + row}, 0, row / 2);
        y += togglesH;
    }

    if (showDisplay) {
        advanceGap();
        add(Id::DisplayTile, {x0, y, x1, y + sliderH}, 0, rad);
        const float cy = y + std::round(sliderH * 0.66f);
        add(Id::Bright, {x0 + 42.0f, cy - 11.0f, x1 - 42.0f, cy + 11.0f}, 0, 11.0f);
        y += sliderH;
    }

    if (showSound) {
        advanceGap();
        add(Id::SoundTile, {x0, y, x1, y + sliderH}, 0, rad);
        const float cy = y + std::round(sliderH * 0.66f);
        const float outD = dense ? 24.0f : 28.0f;
        const float outLeft = x1 - 14.0f - outD;
        add(Id::OutRow, {outLeft, cy - outD / 2, x1 - 14.0f, cy + outD / 2}, 0, outD / 2);
        add(Id::Vol, {x0 + 42.0f, cy - 11.0f, outLeft - 38.0f, cy + 11.0f}, 0, 11.0f);
        y += sliderH;

        if (outsOpen) {
            advanceGap();
            const float budgetH = std::max(outHeaderH + outRowH + outPadB, MaxH() - y);
            const size_t total = outs.size();
            const size_t maxCap = static_cast<size_t>(std::max(1.0f, std::floor((budgetH - outHeaderH - outPadB) / outRowH)));
            const size_t wantRows = std::min<size_t>({std::max<size_t>(1, total), 5, maxCap, listCap});
            const float accH = std::min(budgetH, outHeaderH + wantRows * outRowH + outPadB);
            add(Id::DeviceListTile, {x0, y, x1, y + accH}, 0, rad);
            add(Id::Back, {x0 + 8.0f, y + 6.0f, x1 - 8.0f, y + 38.0f}, 0, 16.0f);
            const float rowTop = y + outHeaderH;
            const size_t cap = std::min<size_t>({maxCap, listCap, static_cast<size_t>(std::max(0.0f, std::floor((y + accH - outPadB - rowTop) / outRowH)))});
            outVisible = std::min(total, cap);
            outOffset = std::min(outOffset, total - outVisible);
            for (size_t rowIdx = 0; rowIdx < outVisible; ++rowIdx) {
                const float top = rowTop + rowIdx * outRowH;
                add(Id::OutDev, {x0 + 8.0f, top, x1 - 14.0f, top + outRowH}, static_cast<int>(outOffset + rowIdx), 10.0f);
            }
            y += accH;
        }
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
    if (pressedIsland != Id::None && !active.count(pressedIsland)) pressedIsland = Id::None;
    for (auto it = islands.begin(); it != islands.end();) {
        if (active.count(it->first)) { ++it; continue; }
        IslandVis old = std::move(it->second);
        it = islands.erase(it);
        if (old.contentSlice && old.inner) {
            try { old.inner.Children().Remove(old.contentSlice); } catch (...) {}
        }
        if (old.outer) {
            if (animate && !reduce) {
                old.outer.CenterPoint({old.w / 2, old.h / 2, 0});
                auto batch = comp.CreateScopedBatch(wuc::CompositionBatchTypes::Animation);
                auto easeIn = comp.CreateCubicBezierEasingFunction({0.4f, 0.0f}, {1.0f, 1.0f});
                auto fade = comp.CreateScalarKeyFrameAnimation();
                fade.InsertKeyFrame(1.0f, 0.0f, easeIn);
                fade.Duration(Fast(120));
                old.outer.StartAnimation(L"Opacity", fade);
                auto sc = comp.CreateVector3KeyFrameAnimation();
                sc.InsertKeyFrame(1.0f, {0.97f, 0.97f, 1.0f}, easeIn);
                sc.Duration(Fast(120));
                old.outer.StartAnimation(L"Scale", sc);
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
            iv.outer.CenterPoint({iw / 2, ih / 2, 0});
            islandsLayer.Children().InsertAtTop(iv.outer);
            if (animate && !reduce) {
                iv.outer.Opacity(0.0f);
                iv.outer.Offset({ix, iy - 6.0f * s, 0});
                iv.outer.Scale({0.96f, 0.96f, 1.0f});
                auto op = comp.CreateScalarKeyFrameAnimation();
                op.InsertKeyFrame(0.0f, 0.0f);
                op.InsertKeyFrame(1.0f, 1.0f, comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f}));
                op.Duration(Fast(160));
                iv.outer.StartAnimation(L"Opacity", op);
                auto sp = comp.CreateSpringVector3Animation();
                sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy - 6.0f * s, 0}));
                sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy, 0}));
                sp.DampingRatio(0.84f);
                sp.Period(Fast(44));
                iv.outer.StartAnimation(L"Offset", sp);
                auto scSp = comp.CreateSpringVector3Animation();
                scSp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({0.96f, 0.96f, 1.0f}));
                scSp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({1.0f, 1.0f, 1.0f}));
                scSp.DampingRatio(0.80f);
                scSp.Period(Fast(50));
                iv.outer.StartAnimation(L"Scale", scSp);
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
            iv.outer.CenterPoint({iw / 2, ih / 2, 0});

            const float startY = prevY + deltaTop;
            if (animate && !reduce && (std::abs(startY - iy) > 0.5f || std::abs(prevX - ix) > 0.5f)) {
                iv.outer.StopAnimation(L"Offset");
                iv.outer.Offset({prevX, startY, 0});
                auto sp = comp.CreateSpringVector3Animation();
                sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({prevX, startY, 0}));
                sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({ix, iy, 0}));
                sp.DampingRatio(0.86f);
                sp.Period(Fast(48));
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
        const long ra = std::lround(a->y / 12.0f), rb = std::lround(b->y / 12.0f);
        if (ra != rb) return ra > rb;
        return a->x > b->x;
    });
    int rowIdx = -1;
    long prevRow = LONG_MIN;
    for (IslandVis* iv : order) {
        const long rk = std::lround(iv->y / 12.0f);
        if (rk != prevRow) { prevRow = rk; ++rowIdx; }
        const auto delay = std::chrono::milliseconds(rowIdx * 16);
        const wfn::float3 from{iv->x, iv->y + 8.0f * s, 0};
        const wfn::float3 rest{iv->x, iv->y, 0};
        iv->outer.StopAnimation(L"Opacity");
        iv->outer.StopAnimation(L"Offset");
        iv->outer.StopAnimation(L"Scale");
        iv->outer.CenterPoint({iv->w / 2, iv->h / 2, 0});
        iv->outer.Opacity(0.0f);
        iv->outer.Offset(from);
        iv->outer.Scale({0.97f, 0.97f, 1.0f});

        auto op = comp.CreateScalarKeyFrameAnimation();
        op.InsertKeyFrame(0.0f, 0.0f);
        op.InsertKeyFrame(1.0f, 1.0f, comp.CreateCubicBezierEasingFunction({0.2f, 0.0f}, {0.0f, 1.0f}));
        op.Duration(Fast(140));
        op.DelayTime(delay);
        iv->outer.StartAnimation(L"Opacity", op);

        auto sp = comp.CreateSpringVector3Animation();
        sp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>(from));
        sp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>(rest));
        sp.DampingRatio(0.78f);
        sp.Period(Fast(48));
        sp.DelayTime(delay);
        iv->outer.StartAnimation(L"Offset", sp);

        auto scSp = comp.CreateSpringVector3Animation();
        scSp.InitialValue(winrt::Windows::Foundation::IReference<wfn::float3>({0.97f, 0.97f, 1.0f}));
        scSp.FinalValue(winrt::Windows::Foundation::IReference<wfn::float3>({1.0f, 1.0f, 1.0f}));
        scSp.DampingRatio(0.78f);
        scSp.Period(Fast(48));
        scSp.DelayTime(delay);
        iv->outer.StartAnimation(L"Scale", scSp);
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

void ControlCenter::Impl::Paint(ID2D1DeviceContext* dc, float tx, float ty, Item const* only, Item const* skip, D2D1_RECT_F const* region) {
    using namespace ui;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(tx, ty));
    if (region) dc->PushAxisAlignedClip(*region, D2D1_ANTIALIAS_MODE_ALIASED);
    dc->Clear(ColorF(0, 0.0f));
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    winrt::com_ptr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(kText, br.put());
    winrt::com_ptr<ID2D1Factory> fac;
    dc->GetFactory(fac.put());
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

    auto drawHalfDisc = [&](D2D1_RECT_F r, D2D1_COLOR_F ink) {
        const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        const float k = std::min(r.right - r.left, r.bottom - r.top) * 0.22f;
        br->SetColor(ink);
        dc->DrawEllipse(D2D1::Ellipse({cx, cy}, k, k), br.get(), kMarkStroke);
        winrt::com_ptr<ID2D1PathGeometry> pg;
        winrt::com_ptr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(fac->CreatePathGeometry(pg.put())) && SUCCEEDED(pg->Open(sink.put()))) {
            sink->BeginFigure({cx, cy - k}, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddArc(D2D1::ArcSegment({cx, cy + k}, {k, k}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            dc->FillGeometry(pg.get(), br.get());
        }
    };

    // Luminous Tahoe pill orbs: ON = pure white disc + kAccent glyph; OFF = kOff disc + hairline + kText glyph.
    auto drawPillOrb = [&](D2D1_RECT_F r, bool on, bool avail, wchar_t g) {
        const float a = avail ? 1.0f : 0.40f;
        const float rad = std::min(r.right - r.left, r.bottom - r.top) / 2;
        const D2D1_COLOR_F fill = on ? ColorF(1, 1, 1, 0.98f) : kOff;
        box(r, rad, theme::A(fill, a));
        if (on && !isDark) stroke(r, rad, ColorF(0, 0, 0, 0.08f * a));
        else if (!on && avail) theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
        glyph(g, fIconOrb.get(), r, theme::A(on ? kAccent : kText, a));
    };

    // Standalone circle/capsule toggle island: ON = whole island accent + kOnAccent; OFF = bare glyph on glass.
    auto drawCircleIsland = [&](D2D1_RECT_F r, bool on, bool avail, wchar_t g) {
        const float rad = std::min(r.right - r.left, r.bottom - r.top) / 2;
        const bool denseCircle = (r.bottom - r.top) < 58.0f;
        if (on) box(r, rad, avail ? kAccent : theme::A(kAccent, 0.35f));
        const D2D1_COLOR_F ink = on ? (avail ? kOnAccent : theme::A(kOnAccent, 0.65f))
                                    : (avail ? kText : theme::A(kText, 0.35f));
        glyph(g, denseCircle ? fIcon.get() : fIconL.get(), r, ink);
    };

    auto twoLines = [&](std::wstring const& title, std::wstring const& sub, D2D1_RECT_F r, D2D1_COLOR_F tc, D2D1_COLOR_F sc) {
        const float cy = (r.top + r.bottom) / 2;
        txt(title, fTitle.get(), {r.left, cy - kTitleLine + 1, r.right, cy + 1}, tc);
        txt(sub, fSub.get(), {r.left, cy + 1, r.right, cy + kCaptionLine + 1}, sc);
    };

    auto fillTriangle = [&](D2D1_POINT_2F p0, D2D1_POINT_2F p1, D2D1_POINT_2F p2, D2D1_COLOR_F c) {
        winrt::com_ptr<ID2D1PathGeometry> pg;
        winrt::com_ptr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(fac->CreatePathGeometry(pg.put())) && SUCCEEDED(pg->Open(sink.put()))) {
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(p1);
            sink->AddLine(p2);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            br->SetColor(c);
            dc->FillGeometry(pg.get(), br.get());
        }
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
                txt(tb, fTime.get(), {r.left + 14.0f, r.top, r.right, r.bottom}, kText);
                txt(db, fSubR.get(), {r.left, r.top, r.right - 14.0f, r.bottom}, kDim);
                break;
            }
            case Id::WifiPill: case Id::BtPill:
                break;
            case Id::Wifi: case Id::Bluetooth: {
                const bool wifi = it.id == Id::Wifi;
                const bool on = wifi ? wifiOn : btOn;
                const bool avail = wifi ? radios.HasWifi() : radios.HasBluetooth();
                if (expand != Expand::None) {
                    const float tr = (r.bottom - r.top) / 2;
                    box(r, tr, theme::A(on ? kAccent : kOff, avail ? 1.0f : 0.40f));
                    if (!on && avail) theme::TileEdge(dc, D2D1::RoundedRect(r, tr, tr), hair);
                    const float kd = 20.0f, pad = 2.0f;
                    const float kx = on ? (r.right - pad - kd) : (r.left + pad);
                    const D2D1_RECT_F kr{kx, cy - kd / 2, kx + kd, cy + kd / 2};
                    box(kr, kd / 2, ColorF(1, 1, 1, avail ? 0.98f : 0.65f));
                    if (!isDark) stroke(kr, kd / 2, ColorF(0, 0, 0, 0.14f));
                } else {
                    drawPillOrb(r, on, avail, wifi ? 0xE701 : 0xE702);
                }
                break;
            }
            case Id::WifiText: case Id::BtText: {
                const bool wifi = it.id == Id::WifiText;
                const bool avail = wifi ? radios.HasWifi() : radios.HasBluetooth();
                const bool on = wifi ? wifiOn : btOn;
                std::wstring sub;
                const wchar_t* missing = radios.Loading() ? L"Checking…" : radios.Failed() ? L"Settings" : L"Unavailable";
                if (wifi) sub = !avail ? missing : !on ? L"Off" : ssid.empty() ? L"On" : ssid;
                else {
                    sub = !avail ? missing : on ? L"On" : L"Off";
                    if (on) for (auto const& d : btRows) if (d.connected) { sub = d.name; break; }
                }
                if (avail && (wifi ? radios.WifiPending() : radios.BluetoothPending()))
                    sub = on ? L"Turning on…" : L"Turning off…";
                const float a = avail ? 1.0f : 0.45f;
                twoLines(wifi ? L"Wi-Fi" : L"Bluetooth", sub, {r.left + 6.0f, r.top, r.right - 4.0f, r.bottom}, theme::A(kText, a), theme::A(kDim, a));
                break;
            }
            case Id::MediaTile: {
                auto const& ms = Playing();
                const float w = r.right - r.left, h = r.bottom - r.top;
                const bool compact = h < 120.0f;
                const float padX = 14.0f;
                const float btnH = compact ? 24.0f : 28.0f, btnBot = compact ? 7.0f : 10.0f;
                const bool hasArt = ms.has && ms.artSize > 0 && ms.art.size() == static_cast<size_t>(ms.artSize) * ms.artSize;

                if (hasArt) {
                    winrt::com_ptr<ID2D1Bitmap> bmp;
                    auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    winrt::com_ptr<ID2D1RoundedRectangleGeometry> rrGeo;
                    winrt::com_ptr<ID2D1GradientStopCollection> opStops;
                    winrt::com_ptr<ID2D1LinearGradientBrush> opBrush;
                    D2D1_GRADIENT_STOP ogs[5] = {
                        {0.00f, ColorF(1, 1, 1, 1.00f)},
                        {0.30f, ColorF(1, 1, 1, 0.85f)},
                        {0.62f, ColorF(1, 1, 1, 0.35f)},
                        {0.88f, ColorF(1, 1, 1, 0.04f)},
                        {1.00f, ColorF(1, 1, 1, 0.00f)},
                    };
                    if (SUCCEEDED(fac->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, it.rad, it.rad), rrGeo.put())) &&
                        SUCCEEDED(dc->CreateGradientStopCollection(ogs, 5, opStops.put())) &&
                        SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({r.right, r.top}, {r.left, r.bottom}), opStops.get(), opBrush.put())) &&
                        SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(ms.artSize, ms.artSize), ms.art.data(), ms.artSize * 4, &props, bmp.put()))) {
                        dc->PushLayer(D2D1::LayerParameters1(r, rrGeo.get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 1.0f, opBrush.get()), nullptr);
                        const float side = std::max(w, h);
                        const D2D1_RECT_F dest{r.right - side, r.top, r.right, r.top + side};
                        dc->DrawBitmap(bmp.get(), &dest, isDark ? 0.95f : 0.85f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
                        dc->PopLayer();
                    }
                    winrt::com_ptr<ID2D1GradientStopCollection> scrimStops;
                    winrt::com_ptr<ID2D1LinearGradientBrush> scrimLg;
                    D2D1_GRADIENT_STOP sgs[2] = {
                        {0.0f, isDark ? ColorF(0, 0, 0, 0.0f) : ColorF(1, 1, 1, 0.0f)},
                        {1.0f, isDark ? ColorF(0, 0, 0, 0.30f) : ColorF(1, 1, 1, 0.30f)},
                    };
                    if (SUCCEEDED(dc->CreateGradientStopCollection(sgs, 2, scrimStops.put())) &&
                        SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({r.left, r.top + h * 0.50f}, {r.left, r.bottom}), scrimStops.get(), scrimLg.put()))) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(r, it.rad, it.rad), scrimLg.get());
                    }
                }
                if (ms.has) {
                    if (!hasArt) {
                        const float orbD = 34.0f;
                        const D2D1_RECT_F orbR{r.left + padX, r.top + padX, r.left + padX + orbD, r.top + padX + orbD};
                        box(orbR, orbD / 2, kOff);
                        glyph(0xE8D6, fIcon.get(), orbR, kDim);
                    }
                    const float metaBot = r.bottom - btnBot - btnH - 4.0f;
                    const float subH = 15.0f, titH = 18.0f;
                    if (!ms.artist.empty()) txt(ms.artist, fSub.get(), {r.left + padX, metaBot - subH, r.right - padX, metaBot}, kDim);
                    txt(ms.title.empty() ? L"Now Playing" : ms.title, fTitle.get(), {r.left + padX, metaBot - subH - titH, r.right - padX, metaBot - subH}, kText);
                } else {
                    const float orbD = 34.0f;
                    const D2D1_RECT_F orbR{r.left + padX, r.top + padX, r.left + padX + orbD, r.top + padX + orbD};
                    box(orbR, orbD / 2, kOff);
                    glyph(0xE8D6, fIcon.get(), orbR, kDim);
                    const float metaBot = r.bottom - padX;
                    const float subH = 15.0f, titH = 18.0f;
                    txt(L"Play audio in any app", fSub.get(), {r.left + padX, metaBot - subH, r.right - padX, metaBot}, theme::A(kDim, 0.72f));
                    txt(L"Not Playing", fTitle.get(), {r.left + padX, metaBot - subH - titH, r.right - padX, metaBot - subH}, theme::A(kText, 0.85f));
                }
                break;
            }
            case Id::Prev: case Id::PlayPause: case Id::Next: {
                auto const& ms = Playing();
                if (!ms.has) break;
                const float cx = (r.left + r.right) / 2;
                const D2D1_COLOR_F ink = theme::A(kText, on1 < 1 ? 0.35f : 1.0f);
                if (it.id == Id::Prev) {
                    fillTriangle({cx, cy - 4.5f}, {cx, cy + 4.5f}, {cx - 7.0f, cy}, ink);
                    fillTriangle({cx + 7.0f, cy - 4.5f}, {cx + 7.0f, cy + 4.5f}, {cx, cy}, ink);
                } else if (it.id == Id::Next) {
                    fillTriangle({cx - 7.0f, cy - 4.5f}, {cx - 7.0f, cy + 4.5f}, {cx, cy}, ink);
                    fillTriangle({cx, cy - 4.5f}, {cx, cy + 4.5f}, {cx + 7.0f, cy}, ink);
                } else if (ms.playing) {
                    box({cx - 5.75f, cy - 6.5f, cx - 1.75f, cy + 6.5f}, 1.4f, ink);
                    box({cx + 1.75f, cy - 6.5f, cx + 5.75f, cy + 6.5f}, 1.4f, ink);
                } else {
                    fillTriangle({cx - 4.5f, cy - 6.5f}, {cx - 4.5f, cy + 6.5f}, {cx + 6.5f, cy}, ink);
                }
                break;
            }
            case Id::Dark: {
                const float h = r.bottom - r.top;
                const float orbD = h < 58.0f ? kCcOrbDense : kCcOrb;
                const float padY = (h - orbD) / 2, padX = 12.0f;
                const D2D1_RECT_F orbR{r.left + padX, r.top + padY, r.left + padX + orbD, r.top + padY + orbD};
                if (dark) {
                    box(r, it.rad, ColorF(1, 1, 1, 0.96f));
                    box(orbR, orbD / 2, ColorF(0, 0, 0, 0.08f));
                    const D2D1_COLOR_F darkInk = ColorF(0.08f, 0.09f, 0.11f, 0.95f);
                    drawHalfDisc(orbR, darkInk);
                    twoLines(L"Dark Mode", L"On", {orbR.right + 10.0f, r.top, r.right - 10.0f, r.bottom}, darkInk, ColorF(0.08f, 0.09f, 0.11f, 0.65f));
                } else {
                    box(orbR, orbD / 2, kOff);
                    theme::TileEdge(dc, D2D1::RoundedRect(orbR, orbD / 2, orbD / 2), hair);
                    drawHalfDisc(orbR, kText);
                    twoLines(L"Dark Mode", L"Off", {orbR.right + 10.0f, r.top, r.right - 10.0f, r.bottom}, kText, kDim);
                }
                break;
            }
            case Id::Night: case Id::Battery: {
                const float h = r.bottom - r.top;
                const float orbD = h < 58.0f ? kCcOrbDense : kCcOrb;
                const float padY = (h - orbD) / 2, padX = 12.0f;
                const D2D1_RECT_F orbR{r.left + padX, r.top + padY, r.left + padX + orbD, r.top + padY + orbD};
                if (it.id == Id::Night) {
                    drawPillOrb(orbR, night, true, 0xF08C);
                    twoLines(L"Night Light", night ? L"On" : L"Off", {orbR.right + 10.0f, r.top, r.right - 10.0f, r.bottom}, kText, kDim);
                } else {
                    wchar_t g = 0xE83E;
                    if (battery.hasBattery) g = static_cast<wchar_t>((battery.ac ? 0xEBAB : 0xEBA0) + std::min(10, battery.percent / 10));
                    const bool avail = Enabled(it);
                    drawPillOrb(orbR, battery.hasBattery && battery.ac, avail, g);
                    const std::wstring tit = battery.hasBattery ? (std::to_wstring(battery.percent) + L"%") : L"Power";
                    std::wstring cap = battery.ac ? L"Plugged in" : L"Battery";
                    switch (mode) {
                        case svc::PowerMode::Efficiency: cap = L"Efficiency"; break;
                        case svc::PowerMode::Balanced: cap = L"Balanced"; break;
                        case svc::PowerMode::Performance: case svc::PowerMode::Max: cap = L"Performance"; break;
                        default: break;
                    }
                    twoLines(tit, cap, {orbR.right + 10.0f, r.top, r.right - 10.0f, r.bottom}, theme::A(kText, on1), theme::A(kDim, on1));
                }
                break;
            }
            case Id::Dnd:
                drawCircleIsland(r, dnd, Enabled(it), 0xE708);
                break;
            case Id::Mic:
                drawCircleIsland(r, micMuted, Enabled(it), micMuted ? 0xEC54 : 0xE720);
                break;
            case Id::Hotspot:
                drawCircleIsland(r, hotspotOn, Enabled(it), 0xE704);
                break;
            case Id::Airplane: {
                const bool apOn = (radios.HasWifi() || radios.HasBluetooth()) && !wifiOn && !btOn;
                drawCircleIsland(r, apOn, Enabled(it), 0xE709);
                break;
            }
            case Id::Snip:
                drawCircleIsland(r, false, Enabled(it), 0xE8C6);
                break;
            case Id::Cast:
                drawCircleIsland(r, false, Enabled(it), 0xE7F4);
                break;
            case Id::DisplayTile: case Id::SoundTile: {
                const bool isSound = it.id == Id::SoundTile;
                const bool denseTile = (r.bottom - r.top) < 50.0f;
                const D2D1_RECT_F lr = denseTile
                    ? D2D1::RectF(r.left + 14.0f, r.top + 6.0f, r.right - 14.0f, r.top + 19.0f)
                    : D2D1::RectF(r.left + 16.0f, r.top + 8.0f, r.right - 16.0f, r.top + 22.0f);
                txt(isSound ? L"Sound" : L"Display", denseTile ? fSub.get() : fLabel.get(), lr, kText);
                if (!isSound && drag == Id::Bright && bright >= 0) {
                    txt(std::to_wstring(bright) + L"%", fSubR.get(), lr, kDim);
                } else if (isSound && drag == Id::Vol && speaker.Available()) {
                    const std::wstring volStr = muted ? L"Muted" : std::to_wstring(static_cast<int>(std::lround(volume * 100))) + L"%";
                    txt(volStr, fSubR.get(), lr, kDim);
                }
                break;
            }
            case Id::Bright: case Id::Vol: {
                const bool isVol = it.id == Id::Vol;
                const float f = isVol ? volume : std::clamp(bright / 100.0f, 0.0f, 1.0f);
                const bool avail = !isVol || speaker.Available();
                const bool dragging = drag == it.id;
                const float th = dragging ? kCcTrackDragH : kCcTrackH;
                const D2D1_RECT_F tr{r.left, cy - th / 2, r.right, cy + th / 2};
                const wchar_t leftG = isVol ? ((muted || volume <= 0.001f) ? 0xE74F : 0xE993) : 0xE706;
                const wchar_t rightG = isVol ? 0xE995 : 0xE706;
                glyph(leftG, fIconS.get(), {r.left - 25.0f, cy - 9.0f, r.left - 6.0f, cy + 9.0f}, theme::A(pal.textSoft, avail ? 0.80f : 0.35f));
                glyph(rightG, fIcon.get(), {r.right + 6.0f, cy - 9.0f, r.right + 24.0f, cy + 9.0f}, theme::A(pal.textSoft, avail ? 0.95f : 0.35f));
                if (!avail) { box(tr, th / 2, theme::A(kOff, 0.5f)); break; }

                box(tr, th / 2, isDark ? kOff : ColorF(0, 0, 0, 0.12f));
                const float wTrack = std::max(0.0f, tr.right - tr.left);
                const float fillEnd = tr.left + std::max(th, f * wTrack);
                const D2D1_RECT_F fillR{tr.left, tr.top, fillEnd, tr.bottom};
                box(fillR, th / 2, ColorF(1, 1, 1, 0.96f));
                if (!isDark) stroke(fillR, th / 2, ColorF(0, 0, 0, 0.10f));

                if (dragging) {
                    const float tw = kSliderThumbDragW, kh = kSliderThumbDragH;
                    const float kx = std::clamp(fillEnd, tr.left + tw / 2, tr.right - tw / 2);
                    const D2D1_RECT_F pillR{kx - tw / 2, cy - kh / 2, kx + tw / 2, cy + kh / 2};
                    box(pillR, kh / 2, ColorF(1, 1, 1, isDark ? 0.34f : 0.62f));
                    stroke(pillR, kh / 2, ColorF(1, 1, 1, 0.92f), 1.5f);
                }
                break;
            }
            case Id::OutRow: {
                const float rad = (r.right - r.left) / 2;
                box(r, rad, outsOpen ? kAccent : kOff);
                if (!outsOpen) theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
                glyph(0xE7F5, fIconS.get(), r, theme::A(outsOpen ? kOnAccent : kText, on1));
                break;
            }
            case Id::Back: {
                glyph(0xE76B, fIconS.get(), {r.left + 8.0f, r.top, r.left + 24.0f, r.bottom}, kText);
                const wchar_t* title = outsOpen ? L"Audio Output" : expand == Expand::Wifi ? L"Wi-Fi" : L"Bluetooth";
                txt(title, outsOpen ? fTitle.get() : fMenuTitle.get(), {r.left + 26.0f, r.top, r.right - 4.0f, r.bottom}, kText);
                const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
                const size_t offset = outsOpen ? outOffset : listOffset, visible = outsOpen ? outVisible : listVisible;
                if (outsOpen && visible && total > visible) {
                    const auto range = std::to_wstring(offset + 1) + L"–" + std::to_wstring(offset + visible) + L" / " + std::to_wstring(total);
                    txt(range, fSubR.get(), {r.right - 64.0f, r.top, r.right - 8.0f, r.bottom}, kDim);
                }
                break;
            }
            case Id::DiscoveryAction: {
                const bool wifi = expand == Expand::Wifi;
                auto status = wifi ? svc::WifiStatus() : svc::BtStatus();
                const bool loading = status.phase == svc::DiscoveryPhase::Loading || status.phase == svc::DiscoveryPhase::Connecting;
                const float rad = (r.right - r.left) / 2;
                box(r, rad, kOff);
                theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
                glyph(0xE72C, fIconS.get(), r, theme::A(kText, loading ? 0.45f : 1.0f));
                break;
            }
            case Id::RadioSettings: {
                const float rad = (r.right - r.left) / 2;
                box(r, rad, kOff);
                theme::TileEdge(dc, D2D1::RoundedRect(r, rad, rad), hair);
                glyph(0xE713, fIconS.get(), r, kText);
                break;
            }
            case Id::DeviceListTile: {
                const bool denseMenu = Dense() || kHomeH > MaxH();
                const float headH = denseMenu ? kCcMenuHeadHDense : kCcMenuHeadH;
                const float sepY = r.top + (outsOpen ? 44.0f : headH);
                box({r.left + 14.0f, sepY - hair, r.right - 14.0f, sepY}, 0, pal.line);
                const size_t total = outsOpen ? outs.size() : expand == Expand::Wifi ? wifiRows.size() : btRows.size();
                const size_t offset = outsOpen ? outOffset : listOffset, visible = outsOpen ? outVisible : listVisible;
                if (visible && total > visible) {
                    const float top = sepY + (outsOpen ? 4.0f : 22.0f);
                    const float trackH = std::max(12.0f, r.bottom - 12.0f - top);
                    const float thumbH = std::max(kThumbMin, trackH * visible / total);
                    const float thumbY = top + (trackH - thumbH) * offset / (total - visible);
                    box({r.right - 7.0f, thumbY, r.right - 7.0f + kThumbW, thumbY + thumbH}, kThumbW / 2, kDim);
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
                    txt(message, fSub.get(), {r.left + 14.0f, r.top + headH, r.right - 14.0f, r.top + headH + 20.0f}, kDim);
                } else if (!total) {
                    txt(outsLoaded ? L"No audio outputs available" : L"Looking for audio outputs…",
                        fSub.get(), {r.left + 14.0f, r.top + 46.0f, r.right - 14.0f, r.top + 66.0f}, kDim);
                }
                break;
            }
            case Id::OutDev: case Id::WifiNet: case Id::BtDev: {
                const size_t have = it.id == Id::OutDev ? outs.size() : it.id == Id::WifiNet ? wifiRows.size() : btRows.size();
                if (static_cast<size_t>(it.arg) >= have) break;
                if (it.id == Id::OutDev) {
                    const bool mark = outs[it.arg].isDefault;
                    const float markL = r.right - 24.0f;
                    txt(outs[it.arg].name, mark ? fLabel.get() : fRow.get(), {r.left + 8.0f, r.top, markL - 6.0f, r.bottom}, mark ? kText : kDim);
                    if (mark) glyph(0xE73E, fIconS.get(), {markL, r.top, r.right - 4.0f, r.bottom}, kAccent);
                } else if (it.id == Id::WifiNet) {
                    auto const& n = wifiRows[it.arg];
                    const float cD = 26.0f;
                    const D2D1_RECT_F cR{r.left + 6.0f, cy - cD / 2, r.left + 6.0f + cD, cy + cD / 2};
                    box(cR, cD / 2, n.connected ? kAccent : kOff);
                    const wchar_t sg = n.bars <= 1 ? 0xE872 : n.bars == 2 ? 0xE873 : n.bars == 3 ? 0xE874 : 0xE701;
                    glyph(sg, fIconS.get(), cR, n.connected ? kOnAccent : kText);
                    const float rightPad = n.pending ? 82.0f : (!n.connected && n.secure) ? 28.0f : 10.0f;
                    txt(n.ssid, n.connected ? fLabel.get() : fRow.get(), {cR.right + 10.0f, r.top, r.right - rightPad, r.bottom}, n.connected ? kText : kDim);
                    if (n.pending) txt(L"Connecting…", fSubR.get(), {r.right - 80.0f, r.top, r.right - 10.0f, r.bottom}, kDim);
                    else if (!n.connected && n.secure) glyph(0xE72E, fIconS.get(), {r.right - 26.0f, r.top, r.right - 6.0f, r.bottom}, kDim);
                } else {
                    auto const& d = btRows[it.arg];
                    const float cD = 26.0f;
                    const D2D1_RECT_F cR{r.left + 6.0f, cy - cD / 2, r.left + 6.0f + cD, cy + cD / 2};
                    box(cR, cD / 2, d.connected ? kAccent : kOff);
                    glyph(d.audio ? 0xE7F6 : 0xE702, fIconS.get(), cR, d.connected ? kOnAccent : kText);
                    const wchar_t* stStr = d.pending ? L"Connecting…" : d.connected ? (d.audio && !d.audioDefault ? L"Switch to" : L"Connected") : L"";
                    txt(d.name, d.connected ? fLabel.get() : fRow.get(), {cR.right + 10.0f, r.top, stStr[0] ? r.right - 84.0f : r.right - 10.0f, r.bottom}, d.connected ? kText : kDim);
                    if (stStr[0]) txt(stStr, fSubR.get(), {r.right - 82.0f, r.top, r.right - 10.0f, r.bottom}, kDim);
                }
                break;
            }
            case Id::Settings: glyph(0xE713, fIcon.get(), r, kText); break;
            case Id::Lock: glyph(0xE72E, fIcon.get(), r, kText); break;
            case Id::Power: {
                if (powerOpen) {
                    const float rad = (r.right - r.left) / 2;
                    box(r, rad, kAccent);
                }
                glyph(0xE7E8, fIcon.get(), r, powerOpen ? kOnAccent : kText);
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
                const float halfH = ((drag == it.id) ? kCcTrackDragH : kCcTrackH) / 2 + 2.0f;
                fr = {fr.left, fcy - halfH, fr.right, fcy + halfH};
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
    mk(fTitle, ui::kFontText, SB, 13.5f, L, M);
    mk(fSub, ui::kFontText, R, 11.5f, L, M);
    mk(fSubR, ui::kFontText, R, 11.5f, T, M);
    mk(fIcon, ui::kFontIcons, R, 15.5f, C, M);
    mk(fIconS, ui::kFontIcons, R, 13.0f, C, M);
    mk(fIconOrb, ui::kFontIcons, R, 17.0f, C, M);
    mk(fIconL, ui::kFontIcons, R, 19.0f, C, M);
    mk(fCap, ui::kFontText, R, 11.5f, C, M);
    mk(fTime, ui::kFontDisplay, SB, 16.0f, L, M);
    mk(fDate, ui::kFontText, R, ui::kCaption, L, N);
    mk(fBtn, ui::kFontText, SB, 13.0f, C, M);
    mk(fLabel, ui::kFontText, SB, 12.5f, L, M);
    mk(fRow, ui::kFontText, R, 13.0f, L, M);
    mk(fMenuTitle, ui::kFontText, SB, 14.5f, L, M);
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
