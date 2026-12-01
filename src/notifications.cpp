#include "notifications.h"

#include <d2d1_1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.UI.Notifications.Management.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/Windows.UI.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <set>
#include <thread>
#include <vector>

#include "effects.h"
#include "icons.h"
#include "motion.h"
#include "services.h"
#include "theme.h"
#include "tokens.h"
#include "liquid.h"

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
struct ICompositorDesktopInterop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateDesktopWindowTarget(HWND hwnd, BOOL isTopmost, void** target) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnsureOnThread(DWORD threadId) = 0;
};
__CRT_UUID_DECL(ICompositorDesktopInterop, 0x29E691FA, 0x4567, 0x4DCA, 0xB3, 0x19, 0xD0, 0xF2, 0x07, 0xEB, 0x68, 0x07)

namespace wuc = winrt::Windows::UI::Composition;
namespace wun = winrt::Windows::UI::Notifications;
using namespace std::chrono_literals;
using D2D1::ColorF;
using winrt::Windows::Foundation::Numerics::float2;
using winrt::Windows::Foundation::Numerics::float3;

namespace halo {
namespace {

// Logical px; everything is scaled by the monitor DPI. One glass panel (radius ui::kPanelRadius, padding kPanelPad)
// holds every row; a card is a tile on it (radius kRadius, padding kPadX / kPadY): the calendar, then the heading
// with its Clear all, then the notifications.
constexpr float kWStd = ui::kNotificationWidth;          // panel width when standalone (attached, it follows the Control Center)
constexpr float kEdge = ui::kNotificationEdge;           // gap to the screen edge (right and top)
constexpr float kPanelPad = ui::kNotificationPanelPad, kPadX = ui::kS4, kPadY = ui::kS3;
constexpr float kIcon = ui::kS6 + ui::kS1, kIconRadius = ui::kRadiusSmall / 2, kTextX = kPanelPad + kPadX + kIcon + ui::kS3;
constexpr float kRadius = ui::kNotificationRadius, kGap = ui::kNotificationGap;
constexpr float kHeadLine = ui::kS4 + ui::kS1, kLine = ui::kS4 + ui::kS1;  // a title line, a body line
constexpr float kMinH = 2 * kPadY + kIcon, kCollapseH = ui::kButton - ui::kS2, kHeadH = ui::kButton, kMoreH = kCollapseH;
constexpr float kEmptyH = ui::kRowH + ui::kS4, kClearW = 3 * ui::kS6;
constexpr float kNavStep = ui::kS6 + ui::kS1;  // between the month arrows
constexpr float kCalNav = ui::kS6 + ui::kS1 / 2, kCalDow = ui::kS4 + ui::kS1 / 2, kNavGap = ui::kS1, kDowGap = ui::kS1 / 2;
constexpr float kCalHeadStd = 74, kCalRowStd = 26;  // standalone only: the big weekday and date above the month, and its roomier rows
constexpr float kCalHStd = kCalHeadStd + kCalNav + kNavGap + kCalDow + kDowGap + 6 * kCalRowStd + kPadY;
constexpr int kMaxCards = 6, kMaxCardsAttached = 3;
constexpr float kAttachGap = ui::kS2, kAttachMargin = ui::kS2;  // above the Control Center; to the screen top
constexpr UINT kMsgData = WM_APP + 1;
constexpr UINT_PTR kTimerGone = 1, kTimerClose = 2, kTimerLeave = 3;
constexpr wchar_t kClass[] = L"HaloNotifications", kMsgClass[] = L"HaloNotificationsMsg";

// Refers into the live palette: a theme or accent change shows at the next paint.
const D2D1_COLOR_F &kText = theme::detail::Cur().text, &kDim = theme::detail::Cur().muted;

// A soft drop shadow that follows a rounded-rect mask. Lives under the clipped glass, so it
// must be a sibling of the clipped container, not a child.
wuc::SpriteVisual MakeShadow(wuc::Compositor const& comp, wuc::CompositionGraphicsDevice const& gdev, float wPx, float hPx,
                                  float radPx, float blur, float dy, theme::Argb col) {
    if (col.a == 0 || blur <= 0) return nullptr;
    try {
        constexpr float q = 0.25f;
        const float m = std::ceil(blur + dy), fw = wPx + 2 * m, fh = hPx + 2 * m;  // the panel plus room for the blur on every side
        auto surface = gdev.CreateDrawingSurface({std::ceil(fw * q), std::ceil(fh * q)},
                                                 winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                                 winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
        auto interop = surface.as<ICompositionDrawingSurfaceInterop>();
        winrt::com_ptr<ID2D1DeviceContext> dc;
        POINT off{};
        if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off))) return nullptr;
        dc->Clear(D2D1::ColorF(0, 0.0f));
        winrt::com_ptr<ID2D1SolidColorBrush> b;
        dc->CreateSolidColorBrush(D2D1::ColorF(col.r / 255.0f, col.g / 255.0f, col.b / 255.0f, 1), b.put());
        constexpr int layers = 16;
        const float a = col.a / 255.0f, each = 1 - std::pow(1 - a, 1.0f / layers);  // the layers add up to `a` in the middle
        b->SetOpacity(each);
        for (int i = 0; i < layers; i++) {
            const float e = blur * 0.85f * (1 - static_cast<float>(i) / layers);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(off.x + (m - e) * q, off.y + (m + dy - e) * q,
                                                                   off.x + (m + wPx + e) * q, off.y + (m + dy + hPx + e) * q),
                                                       (radPx + e) * q, (radPx + e) * q), b.get());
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




struct IconPx {
    UINT w = 0, h = 0;
    std::vector<uint32_t> px;  // premultiplied BGRA
};

struct Notif {
    UINT id = 0;
    std::wstring appKey, aumid, app, title, body;
    LONGLONG ft = 0;  // FILETIME of creation
};
struct Snapshot {
    std::vector<Notif> items;
    std::map<std::wstring, IconPx> icons;  // appKey -> icon, first sight only
    bool ok = false;
    std::wstring error;
};

enum class K { Header, Notif, Group, Collapse, More, Empty, Calendar };

// What one card shows.
struct Row {
    std::wstring key;
    K kind = K::Notif;
    int count = 1;  // Group: notifications in it. More: how many are not shown.
    std::wstring groupKey;
    std::vector<UINT> ids;  // what the x removes
    Notif n;
    float h = 0;
    float y = 0;
};

std::wstring Clean(std::wstring s) {
    if (s.rfind(L"ms-resource:", 0) == 0) return L"";
    return s;
}

std::wstring Rel(LONGLONG ft) {
    FILETIME n;
    GetSystemTimeAsFileTime(&n);
    LONGLONG now = (static_cast<LONGLONG>(n.dwHighDateTime) << 32) | n.dwLowDateTime;
    LONGLONG sec = std::max<LONGLONG>(0, (now - ft) / 10000000);
    if (sec < 60) return L"now";
    if (sec < 3600) return std::to_wstring(sec / 60) + L"m";
    if (sec < 86400) return std::to_wstring(sec / 3600) + L"h";
    return std::to_wstring(sec / 86400) + L"d";
}

// Decodes an encoded image to premultiplied BGRA.
bool Decode(std::vector<uint8_t> const& png, UINT& w, UINT& h, std::vector<uint32_t>& px) {
    winrt::com_ptr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(f.put())))) return false;
    winrt::com_ptr<IWICStream> st;
    if (FAILED(f->CreateStream(st.put())) || FAILED(st->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size())))) return false;
    winrt::com_ptr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromStream(st.get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.put()))) return false;
    winrt::com_ptr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, fr.put()))) return false;
    winrt::com_ptr<IWICFormatConverter> cv;
    if (FAILED(f->CreateFormatConverter(cv.put())) ||
        FAILED(cv->Initialize(fr.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    if (FAILED(cv->GetSize(&w, &h)) || !w || !h || w > 1024 || h > 1024) return false;
    px.resize(static_cast<size_t>(w) * h);
    return SUCCEEDED(cv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size() * 4), reinterpret_cast<BYTE*>(px.data())));
}

// Box-filters an icon down to at most 64 px so the card draws it without aliasing.
void Shrink(IconPx& ic) {
    if (ic.w <= 64 && ic.h <= 64) return;
    const UINT nw = std::min<UINT>(ic.w, 64), nh = std::min<UINT>(ic.h, 64);
    std::vector<uint32_t> out(static_cast<size_t>(nw) * nh);
    for (UINT y = 0; y < nh; ++y)
        for (UINT x = 0; x < nw; ++x) {
            UINT x0 = x * ic.w / nw, x1 = std::max(x0 + 1, (x + 1) * ic.w / nw);
            UINT y0 = y * ic.h / nh, y1 = std::max(y0 + 1, (y + 1) * ic.h / nh);
            uint64_t a = 0, r = 0, g = 0, b = 0, n = 0;
            for (UINT yy = y0; yy < y1; ++yy)
                for (UINT xx = x0; xx < x1; ++xx) {
                    uint32_t p = ic.px[static_cast<size_t>(yy) * ic.w + xx];
                    a += p >> 24; r += (p >> 16) & 0xFF; g += (p >> 8) & 0xFF; b += p & 0xFF; ++n;
                }
            out[static_cast<size_t>(y) * nw + x] = static_cast<uint32_t>(a / n) << 24 | static_cast<uint32_t>(r / n) << 16 |
                                                  static_cast<uint32_t>(g / n) << 8 | static_cast<uint32_t>(b / n);
        }
    ic.w = nw; ic.h = nh; ic.px = std::move(out);
}

// (2) The shell's own AppsFolder item for the AUMID: what Start and the taskbar show.
bool ShellIcon(std::wstring const& aumid, IconPx& out) {
    winrt::com_ptr<IShellItem> item;
    if (FAILED(SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, aumid.c_str(), IID_PPV_ARGS(item.put())))) return false;
    auto factory = item.try_as<IShellItemImageFactory>();
    if (!factory) return false;
    HBITMAP hb = nullptr;
    if (FAILED(factory->GetImage(SIZE{64, 64}, SIIGBF_ICONONLY, &hb)) || !hb) return false;
    BITMAP bm{};
    bool ok = false;
    if (GetObjectW(hb, sizeof bm, &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
        const int w = bm.bmWidth, h = bm.bmHeight;
        HDC dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
        if (dc && GetDIBits(dc, hb, 0, static_cast<UINT>(h), px.data(), &bmi, DIB_RGB_COLORS)) {
            bool hasAlpha = false, straight = false;
            for (size_t i = 0; i + 3 < px.size(); i += 4) {
                if (px[i + 3]) hasAlpha = true;
                if (px[i] > px[i + 3] || px[i + 1] > px[i + 3] || px[i + 2] > px[i + 3]) straight = true;
            }
            for (size_t i = 0; i + 3 < px.size(); i += 4) {
                if (!hasAlpha) px[i + 3] = 255;  // an opaque bitmap
                else if (straight)
                    for (int c = 0; c < 3; ++c) px[i + c] = static_cast<uint8_t>((px[i + c] * px[i + 3] + 127) / 255);
            }
            out.w = w; out.h = h;
            out.px.resize(static_cast<size_t>(w) * h);
            memcpy(out.px.data(), px.data(), px.size());
            ok = true;
        }
        if (dc) DeleteDC(dc);
    }
    DeleteObject(hb);
    return ok;
}

// (3) icons.cpp: the unplated logo from the app's package, else the shell's jumbo icon.
bool PackagedIcon(std::wstring const& aumid, IconPx& out) {
    IconImage im;
    if (!LoadJumboIcon(L"shell:AppsFolder\\" + aumid, im, true) || im.width <= 0 || im.height <= 0) return false;
    out.w = im.width; out.h = im.height;
    out.px.resize(static_cast<size_t>(im.width) * im.height);
    memcpy(out.px.data(), im.bgra.data(), out.px.size() * 4);
    Shrink(out);
    return true;
}

// A few system toasts use a pseudo AUMID that has no AppsFolder entry; map them to the app that owns them.
std::wstring Alias(std::wstring const& aumid) {
    if (aumid == L"Windows.Defender.SecurityCenter") return L"Microsoft.SecHealthUI_8wekyb3d8bbwe!SecHealthUI";
    return aumid;
}

int DaysIn(int y, int m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : d[m - 1];
}

}  // namespace

struct NotificationCenter::Impl {
    NotificationCenter* api;
    HINSTANCE inst;
    wuc::Compositor comp;
    wuc::CompositionGraphicsDevice gdev;
    bool dry = false;  // HALO_TEST / HALO_NOTIF_DRYRUN: log removals and launches instead of doing them

    // ---- data (UI thread) ----
    std::vector<Notif> all;
    std::map<std::wstring, IconPx> icons;
    std::set<std::wstring> expanded;
    std::set<UINT> hidden;  // dismissed locally and not (yet) gone from Windows
    bool haveData = false;

    // ---- worker ----
    HWND msgWnd{};
    std::thread worker;
    HANDLE evStop{}, evReq{};
    std::atomic<bool> visible{false};

    // ---- window + cards (exist only while open) ----
    struct Card {
        Row row;
        std::wstring sig;
        wuc::ContainerVisual outer{nullptr}, vis{nullptr};
        wuc::SpriteVisual content{nullptr};
        wuc::CompositionDrawingSurface surf{nullptr};
        wuc::CompositionRoundedRectangleGeometry clip{nullptr}, rim{nullptr};
        wuc::SpriteVisual shadow{nullptr};  // the panel's: it is resized with it
        float shadowM = 0;                  // the room around the panel that shadow's drawing leaves
        bool gone = false;
    };
    enum class St { Closed, Open, Closing } st = St::Closed;
    HWND hwnd{};
    float s = 1;
    RECT work{};
    int monitorBottom = 0;
    float availH = 800;  // logical px a column of content may use
    // Geometry. Standalone these are the constants; attached to the Control Center the width is the CC's
    // and the calendar drops its big date (the CC header has it) and may use shorter rows.
    float kW = kWStd, kCalHead = kCalHeadStd, kCalRow = kCalRowStd, kCalH = kCalHStd;
    bool attached = false;
    RECT anchorRc{};  // the Control Center panel on screen (physical px)
    wuc::Desktop::DesktopWindowTarget target{nullptr};
    wuc::ContainerVisual root{nullptr}, motionVis{nullptr}, panelVis{nullptr};  // motionVis rises and fades in; panelVis holds the rows
    wuc::CompositionBrush noise{nullptr};
    std::vector<Card> cards;
    std::vector<Card> dying;
    Card frame;  // the one glass panel behind the calendar, the heading and the cards
    float totalH = 0, winH = 0;
    float shift = 0;  // logical px the rows sit above the window's bottom edge (the window can be taller than the panel)
    int hoverCard = -1, hoverPart = 0;
    std::wstring pressKey;  // the row under a pressed button, and which part of it
    int pressPart = -1;
    bool tracking = false;
    bool byPointer = false, entered = false;
    ULONGLONG outSince = 0;

    // calendar
    SYSTEMTIME today{};
    int calYear = 0, calMonth = 0;
    const D2D1_COLOR_F& accent = theme::detail::Cur().accent;  // live, see kText

    winrt::com_ptr<IDWriteFactory> dw;
    winrt::com_ptr<IDWriteTextFormat> fTime, fTitle, fBody, fPill, fCapC, fBodyC, fBig, fCalDow, fNav, fDay, fDayB, fDow;

    Impl(NotificationCenter* a, HINSTANCE i, wuc::Compositor c, wuc::CompositionGraphicsDevice g) : api(a), inst(i), comp(std::move(c)), gdev(std::move(g)) {}

    void Start();
    void Stop();
    void Worker();
    Snapshot Query(std::set<std::wstring>& iconDone);
    void OnSnapshot(Snapshot& snap);

    void Open();
    void Close();
    void Teardown();
    void Focus();
    void CheckPointer();
    settings::Surface MotionConfig() const {
        settings::Surface cfg = settings::Get().halo2 ? static_cast<settings::Surface>(settings::Get().taskbar) : static_cast<settings::Surface>(settings::Get().cc);
        if (settings::Get().reduceMotion) cfg.effect = settings::Effect::None;
        return cfg;
    }
    float DockClearance() const {
        if (!settings::Get().halo2) return 0;
        const auto& cfg = settings::Get();
        const float icon = 28.0f * cfg.taskbar.iconSize / 48.0f;
        const float magnification = cfg.reduceMotion ? 1.0f : 1.0f + (cfg.taskbar.magnification - 100) / 100.0f * 1.14f;
        // Same resting pill and peak icon geometry as Halo::ComputeMetrics, plus the dock's 6 px bottom margin.
        const float dockHeight = std::max(icon + 22.0f, 11.0f + icon * magnification) + 6.0f;
        // rcWork may already exclude space at the bottom; count only the portion still inside it.
        return std::max(0.0f, dockHeight + (work.bottom - monitorBottom) / s);
    }
    void BuildFonts();
    std::vector<Row> BuildRows();
    void Update(bool firstShow);
    void CreateCard(Card& c, bool backgroundOnly = false);
    void ResizeFrame(bool animate);
    void ApplyShift(bool instant);
    wuc::CubicBezierEasingFunction Ease() const { return comp.CreateCubicBezierEasingFunction({0.2f, 0.8f}, {0.2f, 1.0f}); }
    float TextW() const { return kW - kTextX - kPanelPad - kPadX; }  // a card's text column
    void Draw(Card& c, bool hover, int part);
    void DrawNotif(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, Row const& r, bool hover, bool closeHover);
    void DrawHeader(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, Row const& r, int part);
    void DrawCalendar(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, int part);
    void Place();
    void ApplyGeometry();
    void Dismissed() { if (api->onDismiss) api->onDismiss(); else Close(); }
    // A short rise as it fades in (attached, out of the Control Center below it); standalone, in from the right.
    float2 Travel() const { return attached || settings::Get().halo2 ? float2{0, ui::kEnterTravel * s} : float2{ui::kEnterTravel * 2 * s, 0}; }
    void AnimateIn(Card& c);
    void AnimateOut(Card& c);
    int CardAt(float x, float y, int* part);
    int Visible() const;
    void Dismiss(Row const& r);
    void Activate(Row const& r);
    void ClearAll();
    void ShiftMonth(int d);
    float MeasureBody(std::wstring& body, float width, int* lines);
    wuc::CompositionBrush NoiseBrush(int w, int h);

    LRESULT Proc(HWND h, UINT m, WPARAM w, LPARAM l);
    static LRESULT CALLBACK Thunk(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK MsgThunk(HWND, UINT, WPARAM, LPARAM);
};

// ---------------------------------------------------------------------------------------------
// worker: listener queries, woken by a change notification on the notification database folder

Snapshot NotificationCenter::Impl::Query(std::set<std::wstring>& iconDone) {
    Snapshot snap;
#ifdef HALO_NOTIF_TEST
    snap.ok = true;
    FILETIME testTime; GetSystemTimeAsFileTime(&testTime);
    const LONGLONG now = (static_cast<LONGLONG>(testTime.dwHighDateTime) << 32) | testTime.dwLowDateTime;
    snap.items = {
        {1, L"calendar", L"", L"Calendar", L"Design review", L"Your review starts in ten minutes.", now},
        {2, L"messages", L"", L"Messages", L"Alex", L"The updated designs are ready to review.", now - 600000000LL},
        {3, L"messages", L"", L"Messages", L"Alex", L"Sent the final version.", now - 1200000000LL},
        {4, L"files", L"", L"Files", L"Download complete", L"Quarterly report.pdf is ready.", now - 1800000000LL}};
    if (auto const* count = _wgetenv(L"HALO_NOTIF_TEST_COUNT"))  // 0 shows the empty state
        snap.items.resize(std::min<size_t>(snap.items.size(), static_cast<size_t>(std::max(0, _wtoi(count)))));
    return snap;
#endif
    try {
        auto l = wun::Management::UserNotificationListener::Current();
        if (l.GetAccessStatus() != wun::Management::UserNotificationListenerAccessStatus::Allowed) {
            auto a = l.RequestAccessAsync().get();
            if (a != wun::Management::UserNotificationListenerAccessStatus::Allowed) {
                snap.error = L"access status " + std::to_wstring(static_cast<int>(a));
                return snap;
            }
        }
        auto list = l.GetNotificationsAsync(wun::NotificationKinds::Toast).get();
        for (auto const& un : list) {
            Notif n;
            n.id = un.Id();
            // A toast whose app was uninstalled can have no AppInfo; one such toast must not blank the whole list.
            winrt::Windows::ApplicationModel::AppInfo info{nullptr};
            try {
                info = un.AppInfo();
                n.aumid = info.AppUserModelId().c_str();
                n.app = info.DisplayInfo().DisplayName().c_str();
            } catch (...) { info = nullptr; }
            n.appKey = n.aumid.empty() ? n.app : n.aumid;
            try {
                FILETIME f = winrt::clock::to_file_time(un.CreationTime());
                n.ft = (static_cast<LONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
            } catch (...) {}
            std::vector<std::wstring> texts;
            try {
                auto vis = un.Notification().Visual();
                auto b = vis.GetBinding(L"ToastGeneric");
                if (!b && vis.Bindings().Size()) b = vis.Bindings().GetAt(0);
                if (b)
                    for (auto const& t : b.GetTextElements()) {
                        std::wstring x = Clean(t.Text().c_str());
                        if (!x.empty()) texts.push_back(x);
                    }
            } catch (...) {}
            if (!texts.empty()) n.title = texts[0];
            for (size_t i = 1; i < texts.size(); ++i) n.body += (i > 1 ? L"\n" : L"") + texts[i];
            snap.items.push_back(std::move(n));
            auto const& cur = snap.items.back();
            if (iconDone.count(cur.appKey)) continue;
            iconDone.insert(cur.appKey);

            // Icon sources, in order: (1) AppInfo logo, (2) the shell's AppsFolder item, (3) the package's
            // own logo; only then does the card draw a letter tile. Cached per app key.
            IconPx ic;
            const wchar_t* src = nullptr;
            try {
                auto ref = info ? info.DisplayInfo().GetLogo({72, 72}) : nullptr;  // null for some apps (Windows Security)
                if (ref) {
                    auto stream = ref.OpenReadAsync().get();
                    winrt::Windows::Storage::Streams::DataReader rd(stream);
                    auto size = static_cast<uint32_t>(stream.Size());
                    if (size && size < (4u << 20)) {
                        rd.LoadAsync(size).get();
                        std::vector<uint8_t> bytes(size);
                        rd.ReadBytes(bytes);
                        if (Decode(bytes, ic.w, ic.h, ic.px)) src = L"AppInfo.GetLogo";
                    }
                }
            } catch (...) {}
            if (!src && !cur.aumid.empty()) {
                ic = {};
                if (ShellIcon(Alias(cur.aumid), ic)) src = L"shell AppsFolder GetImage";
            }
            if (!src && !cur.aumid.empty()) {
                ic = {};
                if (PackagedIcon(Alias(cur.aumid), ic)) src = L"packaged logo (icons.cpp)";
            }
            svc::Log(L"notifications: icon key=" + cur.appKey + L" app=" + cur.app + L" source=" + (src ? src : L"NONE (letter tile)"));
            if (src) snap.icons[cur.appKey] = std::move(ic);
        }
        snap.ok = true;
    } catch (winrt::hresult_error const& e) {
        snap.error = L"0x" + std::to_wstring(static_cast<unsigned>(e.code().value)) + L" " + e.message().c_str();
    }
    return snap;
}

// The thread sleeps on the folder watch; a change while the panel is closed is re-armed and ignored.
void NotificationCenter::Impl::Worker() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::wstring dir = std::wstring(local) + L"\\Microsoft\\Windows\\Notifications";
    HANDLE watch = FindFirstChangeNotificationW(dir.c_str(), FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
    if (watch == INVALID_HANDLE_VALUE) { svc::Log(L"notifications: cannot watch " + dir); watch = nullptr; }
    std::set<std::wstring> iconDone;
    HANDLE h[3] = {evStop, evReq, watch};
    for (;;) {
        DWORD r = WaitForMultipleObjects(watch ? 3 : 2, h, FALSE, INFINITE);
        if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;  // a failed wait (a dead handle) would otherwise spin this loop at full speed
        if (r == WAIT_OBJECT_0 + 2) {
            FindNextChangeNotification(watch);
            if (!visible) continue;  // the next Open asks for a fresh read anyway
            // The database writes in bursts; settle first (and let a quit through: Stop() joins this thread).
            const HANDLE burst[2] = {watch, evStop};
            for (int i = 0; i < 10 && WaitForMultipleObjects(2, burst, FALSE, 250) == WAIT_OBJECT_0; ++i) FindNextChangeNotification(watch);
            if (WaitForSingleObject(evStop, 0) == WAIT_OBJECT_0) break;
            svc::Log(L"notifications: database changed");
        }
        if (!visible) continue;
        auto* snap = new Snapshot(Query(iconDone));
        if (!msgWnd || !PostMessageW(msgWnd, kMsgData, 0, reinterpret_cast<LPARAM>(snap))) delete snap;
    }
    if (watch) FindCloseChangeNotification(watch);
}

void NotificationCenter::Impl::Start() {
    dry = _wgetenv(L"HALO_TEST") || _wgetenv(L"HALO_NOTIF_DRYRUN");
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = inst;
    wc.lpfnWndProc = MsgThunk;
    wc.lpszClassName = kMsgClass;
    RegisterClassExW(&wc);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = Thunk;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    msgWnd = CreateWindowExW(0, kMsgClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, this);
    evStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    evReq = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    worker = std::thread([this] { Worker(); });
}

void NotificationCenter::Impl::Stop() {
    Teardown();
    SetEvent(evStop);
    if (worker.joinable()) worker.join();
    HWND mw = msgWnd;
    msgWnd = nullptr;
    if (mw) DestroyWindow(mw);
    CloseHandle(evStop);
    CloseHandle(evReq);
}

LRESULT CALLBACK NotificationCenter::Impl::MsgThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == kMsgData) {
        std::unique_ptr<Snapshot> snap(reinterpret_cast<Snapshot*>(l));
        try {
            if (self) self->OnSnapshot(*snap);
        } catch (winrt::hresult_error const& e) {
            svc::Log(L"notifications: update failed: " + std::wstring(e.message().c_str()));
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void NotificationCenter::Impl::OnSnapshot(Snapshot& snap) {
    if (!snap.ok) {  // access denied or the listener failed: show the empty state rather than a bare header and calendar
        svc::Log(L"notifications: read failed: " + snap.error);
        if (!haveData) { haveData = true; if (st == St::Open) Update(false); }
        return;
    }
    for (auto& [k, ic] : snap.icons) icons[k] = std::move(ic);
    std::sort(snap.items.begin(), snap.items.end(), [](Notif const& a, Notif const& b) { return a.ft > b.ft; });
    all = std::move(snap.items);
    std::set<UINT> present;
    for (auto& n : all) present.insert(n.id);
    for (auto it = hidden.begin(); it != hidden.end();) it = present.count(*it) ? std::next(it) : hidden.erase(it);
    haveData = true;
    svc::Log(L"notifications: " + std::to_wstring(all.size()) + L" in Action Center");
    if (st == St::Open) Update(false);
}

// ---------------------------------------------------------------------------------------------
// view model

int NotificationCenter::Impl::Visible() const {
    int n = 0;
    for (auto const& x : all) n += hidden.count(x.id) ? 0 : 1;
    return n;
}

// Notification rows only (header, "more" and calendar are added by Update).
std::vector<Row> NotificationCenter::Impl::BuildRows() {
    // Groups ordered by their newest notification.
    std::vector<std::wstring> order;
    std::map<std::wstring, std::vector<Notif const*>> groups;
    for (auto const& n : all) {
        if (hidden.count(n.id)) continue;
        if (!groups.count(n.appKey)) order.push_back(n.appKey);
        groups[n.appKey].push_back(&n);
    }
    std::vector<Row> rows;
    for (auto const& k : order) {
        auto& g = groups[k];
        bool open = g.size() == 1 || expanded.count(k);
        if (open) {
            for (auto* n : g) {
                Row r;
                r.key = L"n" + std::to_wstring(n->id);
                r.groupKey = k;
                r.ids = {n->id};
                r.n = *n;
                rows.push_back(std::move(r));
            }
            if (g.size() > 1) {
                Row r;
                r.key = L"c" + k;
                r.kind = K::Collapse;
                r.groupKey = k;
                rows.push_back(std::move(r));
            }
        } else {
            Row r;
            r.key = L"g" + k;
            r.kind = K::Group;
            r.groupKey = k;
            r.count = static_cast<int>(g.size());
            for (auto* n : g) r.ids.push_back(n->id);
            r.n = *g[0];
            rows.push_back(std::move(r));
        }
    }
    return rows;
}

float NotificationCenter::Impl::MeasureBody(std::wstring& body, float width, int* lines) {
    *lines = 0;
    if (body.empty() || !fBody) return 0;
    for (int guard = 0; guard < 40; ++guard) {
        winrt::com_ptr<IDWriteTextLayout> lay;
        if (FAILED(dw->CreateTextLayout(body.c_str(), static_cast<UINT32>(body.size()), fBody.get(), width, 1000, lay.put()))) return 0;
        DWRITE_TEXT_METRICS tm{};
        lay->GetMetrics(&tm);
        if (tm.lineCount <= 2) { *lines = static_cast<int>(tm.lineCount); return kLine * tm.lineCount; }
        // Too long: cut to roughly two lines, ending in an ellipsis, and measure again.
        UINT32 n = 0;
        lay->GetLineMetrics(nullptr, 0, &n);
        std::vector<DWRITE_LINE_METRICS> lm(n);
        lay->GetLineMetrics(lm.data(), n, &n);
        size_t keep = lm[0].length + lm[1].length;
        if (guard) keep = body.size() - 2;
        while (keep > 1 && (body[keep - 1] == L' ' || body[keep - 1] == L'\n' || body[keep - 1] == L'\r' || body[keep - 1] == L'.' || body[keep - 1] == L'…')) --keep;
        body = body.substr(0, keep > 1 ? keep - 1 : keep) + L"…";
    }
    *lines = 2;
    return kLine * 2;
}

void NotificationCenter::Impl::ShiftMonth(int d) {
    int m = calMonth + d, y = calYear;
    if (m < 1) { m = 12; --y; }
    if (m > 12) { m = 1; ++y; }
    calYear = y; calMonth = m;
    for (auto& c : cards)
        if (c.row.kind == K::Calendar) Draw(c, false, 0);
}

// ---------------------------------------------------------------------------------------------
// window

LRESULT CALLBACK NotificationCenter::Impl::Thunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self) return DefWindowProcW(h, m, w, l);
    try {
        return self->Proc(h, m, w, l);
    } catch (winrt::hresult_error const& e) {  // a failed WinRT call (a card's visuals, say) must never take the dock down
        svc::Log(L"notifications: message " + std::to_wstring(m) + L" failed: " + std::wstring(e.message().c_str()));
        return DefWindowProcW(h, m, w, l);
    }
}

// x, y in panel coordinates (logical). part: 0 body, 1 x, 2 Clear all, 3 prev month, 4 next month, 5 month label, -1 inert.
int NotificationCenter::Impl::CardAt(float x, float y, int* part) {
    if (part) *part = -1;
    const float left = kPanelPad, right = kW - kPanelPad;  // a card's edges: the panel's padding is not a card
    for (size_t i = 0; i < cards.size(); ++i) {
        auto const& r = cards[i].row;
        if (cards[i].gone || x < left || x >= right || y < r.y || y >= r.y + r.h) continue;
        if (!part) return static_cast<int>(i);
        const float ly = y - r.y;
        switch (r.kind) {
            case K::Notif: case K::Group: {
                const float cx = right - kPadX - kHeadLine / 2, cy = kPadY + kHeadLine / 2, reach = kHeadLine / 2 + ui::kS1;
                *part = (x - cx) * (x - cx) + (ly - cy) * (ly - cy) <= reach * reach ? 1 : 0;
                break;
            }
            case K::Collapse: *part = 0; break;
            case K::Header: *part = Visible() && x >= right - kClearW ? 2 : -1; break;
            case K::Calendar: {
                if (ly >= kCalHead && ly < kCalHead + kCalNav) {
                    const float next = right - kPadX - ui::kRadiusSmall, prev = next - kNavStep;  // the arrows' centres
                    *part = x >= next - kNavStep / 2 ? 4 : x >= prev - kNavStep / 2 ? 3 : x < kW / 2 ? 5 : -1;
                }
                break;
            }
            default: break;
        }
        return static_cast<int>(i);
    }
    return -1;
}

LRESULT NotificationCenter::Impl::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    const float x = static_cast<short>(LOWORD(l)) / s - motion::kPad, y = static_cast<short>(HIWORD(l)) / s - motion::kPad - shift;
    // Redraws the card that has this key with its hover state, so a press or its end shows at once.
    auto redraw = [&](std::wstring const& key) {
        for (size_t i = 0; i < cards.size(); ++i)
            if (cards[i].row.key == key) Draw(cards[i], static_cast<int>(i) == hoverCard, static_cast<int>(i) == hoverCard ? hoverPart : -1);
    };
    switch (m) {
        case WM_ERASEBKGND: return 1;
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE && st == St::Open) {  // clicked outside, unless it was the Control Center
                HWND other = reinterpret_cast<HWND>(l);
                if (other && api->siblingHwnd && other == api->siblingHwnd()) return 0;
                Dismissed();
            }
            return 0;
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            // The fonts, noise brush, surfaces and hit rects use the scale from Open(), which takes it from its monitor.
            // Close by the normal path; the next Open() rebuilds the window at the new scale.
            if (st == St::Open) Dismissed();
            return 0;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) Dismissed();
            return 0;
        case WM_NCHITTEST: {
            POINT p{static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
            ScreenToClient(h, &p);
            // The glass panel takes the pointer, so a click on its padding is not a click on the app behind it; the
            // rest of the window (it may be taller than the panel) does not.
            if (p.x >= motion::kPad * s && p.x < (motion::kPad + kW) * s && p.y >= (motion::kPad + shift) * s &&
                p.y < (motion::kPad + shift + totalH) * s)
                return HTCLIENT;
            return HTTRANSPARENT;
        }
        case WM_MOUSEMOVE: {
            if (!tracking && !_wgetenv(L"HALO_TEST")) {  // test hook: posted moves must not be undone by a real WM_MOUSELEAVE
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
                tracking = TrackMouseEvent(&tme);
            }
            int part = -1;
            int i = CardAt(x, y, &part);
            if (i != hoverCard || part != hoverPart) {
                int old = hoverCard;
                hoverCard = i;
                hoverPart = part;
                if (old != i && old >= 0 && old < static_cast<int>(cards.size())) Draw(cards[old], false, -1);
                if (i >= 0) Draw(cards[i], true, part);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            tracking = false;
            int old = hoverCard;
            hoverCard = -1;
            hoverPart = -1;
            if (old >= 0 && old < static_cast<int>(cards.size())) Draw(cards[old], false, -1);
            return 0;
        }
        case WM_LBUTTONDOWN: {  // the press shows its look at once; what it means happens on release, over the same thing
            if (st != St::Open) return 0;
            int part = -1;
            int i = CardAt(x, y, &part);
            if (i < 0 || part < 0) return 0;
            pressKey = cards[i].row.key;
            pressPart = part;
            SetCapture(h);
            Draw(cards[i], true, part);
            return 0;
        }
        case WM_LBUTTONUP: {
            if (pressKey.empty()) return 0;
            const std::wstring key = std::move(pressKey);
            const int pressedPart = pressPart;
            pressKey.clear();
            pressPart = -1;
            if (GetCapture() == h) ReleaseCapture();
            redraw(key);
            if (st != St::Open) return 0;
            int part = -1;
            int i = CardAt(x, y, &part);
            if (i < 0 || cards[i].row.key != key || part != pressedPart) return 0;
            Row r = cards[i].row;  // copy: Update() rebuilds the cards
            switch (r.kind) {
                case K::Collapse: expanded.erase(r.groupKey); Update(false); break;
                case K::Notif: if (part == 1) Dismiss(r); else Activate(r); break;
                case K::Group: if (part == 1) Dismiss(r); else { expanded.insert(r.groupKey); Update(false); } break;
                case K::Header: if (part == 2) ClearAll(); break;
                case K::Calendar:
                    if (part == 3) ShiftMonth(-1);
                    else if (part == 4) ShiftMonth(1);
                    else if (part == 5) { calYear = today.wYear; calMonth = today.wMonth; ShiftMonth(0); }
                    break;
                default: break;
            }
            return 0;
        }
        case WM_CAPTURECHANGED:  // the press was taken away: it ends without acting
            if (!pressKey.empty()) {
                const std::wstring key = std::move(pressKey);
                pressKey.clear();
                pressPart = -1;
                redraw(key);
            }
            return 0;
        case WM_TIMER:
            if (w == kTimerLeave) {
                CheckPointer();
            } else if (w == kTimerGone) {
                KillTimer(h, kTimerGone);
                for (auto const& c : dying) panelVis.Children().Remove(c.outer);
                dying.clear();
                Place();
            } else if (w == kTimerClose) {
                Teardown();
            }
            return 0;
        case WM_NCDESTROY: hwnd = nullptr; break;
    }
    return DefWindowProcW(h, m, w, l);
}

void NotificationCenter::Impl::Dismiss(Row const& r) {
    for (UINT id : r.ids) {
        if (dry) { hidden.insert(id); svc::Log(L"notifications: DRY RUN, would remove id " + std::to_wstring(id)); continue; }
        try {
            wun::Management::UserNotificationListener::Current().RemoveNotification(id);
            hidden.insert(id);
        } catch (winrt::hresult_error const& e) {
            svc::Log(L"notifications: RemoveNotification failed, preserved: " + std::wstring(e.message().c_str()));
        }
    }
    hoverCard = -1;
    Update(false);
}

void NotificationCenter::Impl::ClearAll() {
    Row r;
    for (auto const& n : all)
        if (!hidden.count(n.id)) r.ids.push_back(n.id);
    svc::Log(L"notifications: clear all (" + std::to_wstring(r.ids.size()) + L")");
    if (dry || r.ids.empty()) { Dismiss(r); return; }
    // One call, not a RemoveNotification round trip per toast (each is a cross-process call: hundreds froze the panel).
    try {
        wun::Management::UserNotificationListener::Current().ClearNotifications();
        for (UINT id : r.ids) hidden.insert(id);
    } catch (winrt::hresult_error const& e) {
        svc::Log(L"notifications: ClearNotifications failed, preserved: " + std::wstring(e.message().c_str()));
    }
    hoverCard = -1;
    Update(false);
}

void NotificationCenter::Impl::Activate(Row const& r) {
    if (dry) { svc::Log(L"notifications: DRY RUN, would open " + r.n.aumid + L" and remove id " + std::to_wstring(r.n.id)); return; }
    if (r.n.aumid.empty()) {
        svc::Log(L"notifications: missing app ID, preserved");
        return;
    }
    auto res = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", (L"shell:AppsFolder\\" + r.n.aumid).c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    svc::Log(L"notifications: open " + r.n.aumid + L" -> " + std::to_wstring(res));
    if (res <= 32) return;
    Dismiss(r);  // Windows removes a toast once it has been clicked
}

void NotificationCenter::Impl::BuildFonts() {
    if (dw) return;
    winrt::check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.put())));
    auto mk = [&](winrt::com_ptr<IDWriteTextFormat>& out, DWRITE_FONT_WEIGHT wt, float size, DWRITE_TEXT_ALIGNMENT al, bool wrap, bool mid = false) {
        winrt::check_hresult(dw->CreateTextFormat(ui::kFontText, nullptr, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out.put()));
        out->SetTextAlignment(al);
        out->SetParagraphAlignment(mid ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (!wrap) {
            winrt::com_ptr<IDWriteInlineObject> sign;
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.get(), sign.put()))) out->SetTrimming(&trim, sign.get());
        }
    };
    // The type scale: 12 caption, 14 body and title, 28 display; two weights.
    const auto SB = DWRITE_FONT_WEIGHT_SEMI_BOLD, R = DWRITE_FONT_WEIGHT_NORMAL;
    const auto L_ = DWRITE_TEXT_ALIGNMENT_LEADING, C = DWRITE_TEXT_ALIGNMENT_CENTER;
    mk(fTime, R, ui::kCaption, DWRITE_TEXT_ALIGNMENT_TRAILING, false, true);  // the app and the age
    mk(fTitle, SB, ui::kBody, L_, false, true);
    mk(fBody, R, ui::kBody, L_, true);
    mk(fPill, SB, ui::kCaption, C, false, true);                              // the letter of an app without a logo
    mk(fCapC, R, ui::kCaption, C, false, true);                               // Clear all, Show less, N more
    mk(fBodyC, R, ui::kBody, C, false, true);                                 // the empty state
    mk(fBig, SB, ui::kDisplay, L_, false);
    mk(fCalDow, SB, ui::kCaption, L_, false);
    mk(fNav, SB, ui::kBody, L_, false, true);                                 // the heading and the month
    mk(fDay, R, ui::kBody, C, false, true);
    mk(fDayB, SB, ui::kBody, C, false, true);
    mk(fDow, SB, ui::kCaption, C, false, true);
}

wuc::CompositionBrush NotificationCenter::Impl::NoiseBrush(int w, int h) {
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

// ---------------------------------------------------------------------------------------------
// cards

// One glass panel (the "frame") sits behind every row; a card is only its own drawing, a tile on that glass.
// The panel takes the glass settings of the surface it belongs to: the Control Center's, or Start's in Halo 2.
void NotificationCenter::Impl::CreateCard(Card& c, bool backgroundOnly) {
    const float wPx = std::ceil(kW * s), hPx = std::ceil(c.row.h * s);
    const auto& p = theme::P();
    c.outer = comp.CreateContainerVisual();
    c.outer.Size({wPx, hPx});
    c.outer.CenterPoint({wPx / 2, 0, 0});
    c.vis = comp.CreateContainerVisual();
    c.vis.Size({wPx, hPx});

    if (!backgroundOnly) {
        c.outer.Children().InsertAtTop(c.vis);
        c.surf = gdev.CreateDrawingSurface({wPx, hPx}, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                           winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
        c.content = comp.CreateSpriteVisual();
        c.content.Size({wPx, hPx});
        auto sb = comp.CreateSurfaceBrush(c.surf);
        sb.Stretch(wuc::CompositionStretch::None);
        c.content.Brush(sb);
        c.vis.Children().InsertAtTop(c.content);
        Draw(c, false, -1);
        return;
    }

    const float rad = ui::kPanelRadius * s;
    // The shadow sits beside the clipped glass (a clip would cut it off), both riding the panel's motion.
    if (auto sh = MakeShadow(comp, gdev, wPx, hPx, rad, p.shadowBlur * s, p.shadowY * s, p.shadow)) {
        c.outer.Children().InsertAtTop(sh);
        c.shadow = sh;
        c.shadowM = std::ceil(p.shadowBlur * s + p.shadowY * s);  // the room MakeShadow leaves around the panel
    }
    c.outer.Children().InsertAtTop(c.vis);

    auto glass = comp.CreateSpriteVisual();
    glass.RelativeSizeAdjustment({1, 1});
    // The host backdrop already comes blurred by DWM; another Gaussian pass on top cost dropped frames
    // whenever the panel moved (measured with tools/framegaps.cpp) for a barely softer look.
    glass.Brush(liquid::Backdrop(comp));
    c.vis.Children().InsertAtTop(glass);

    auto tint = comp.CreateSpriteVisual();
    tint.RelativeSizeAdjustment({1, 1});
    const auto& cfg = settings::Get();
    const settings::Surface& surface = cfg.halo2 ? static_cast<const settings::Surface&>(cfg.start)
                                                   : static_cast<const settings::Surface&>(cfg.cc);
    tint.Brush(comp.CreateColorBrush(theme::C(theme::Glass(surface).tint)));
    c.vis.Children().InsertAtTop(tint);

    if (noise) {
        auto n = comp.CreateSpriteVisual();
        n.RelativeSizeAdjustment({1, 1});
        n.Opacity(p.noise);
        n.Brush(noise);
        c.vis.Children().InsertAtTop(n);
    }
    if (auto lq = liquid::Layer(comp, gdev, rad, s)) c.vis.Children().InsertAtTop(lq);

    // The 1 px gradient rim, then (on light glass) the hairline that separates it from a light wallpaper.
    const float t = ui::kHair * s;
    c.rim = comp.CreateRoundedRectangleGeometry();
    c.rim.Offset({t / 2, t / 2});
    c.rim.CornerRadius({rad - t / 2, rad - t / 2});
    c.rim.Size({wPx - t, hPx - t});
    auto gradient = comp.CreateLinearGradientBrush();
    gradient.MappingMode(wuc::CompositionMappingMode::Relative);
    gradient.StartPoint({0, 0});
    gradient.EndPoint({0, 1});
    auto stop = [&](float at, theme::Argb col) { gradient.ColorStops().Append(comp.CreateColorGradientStop(at, theme::C(col))); };
    stop(0.0f, p.rimTop); stop(0.35f, p.rimMid); stop(0.7f, p.rimLow); stop(1.0f, p.rimBottom);
    auto sprite = comp.CreateSpriteShape(c.rim);
    sprite.StrokeBrush(gradient);
    sprite.StrokeThickness(t);
    auto rimVisual = comp.CreateShapeVisual();
    rimVisual.RelativeSizeAdjustment({1, 1});
    rimVisual.Shapes().Append(sprite);
    if (p.edge.a) {
        auto edge = comp.CreateSpriteShape(c.rim);
        edge.StrokeBrush(comp.CreateColorBrush(theme::C(p.edge)));
        edge.StrokeThickness(t);
        rimVisual.Shapes().Append(edge);
    }
    c.vis.Children().InsertAtTop(rimVisual);

    c.clip = comp.CreateRoundedRectangleGeometry();
    c.clip.CornerRadius({rad, rad});
    c.clip.Size({wPx, hPx});
    c.vis.Clip(comp.CreateGeometricClip(c.clip));
}

// The panel follows the height of its rows: it springs (glides) to it together with the rows, so nothing is ever
// outside the glass while a card leaves.
void NotificationCenter::Impl::ResizeFrame(bool animate) {
    if (!frame.outer) return;
    const float w = std::ceil(kW * s), h = std::ceil(totalH * s), t = ui::kHair * s;
    const bool still = !animate || settings::Get().reduceMotion;
    auto to = [&](auto const& o, float2 size) {
        if (still) {
            o.StopAnimation(L"Size");
            o.Size(size);
            return;
        }
        auto a = comp.CreateVector2KeyFrameAnimation();
        a.InsertKeyFrame(1.0f, size, Ease());
        a.Duration(std::chrono::milliseconds(ui::kSlowMs));
        o.StartAnimation(L"Size", a);
    };
    to(frame.outer, {w, h});
    to(frame.vis, {w, h});
    to(frame.clip, {w, h});
    to(frame.rim, {w - t, h - t});
    if (frame.shadow) to(frame.shadow, {w + 2 * frame.shadowM, h + 2 * frame.shadowM});
}

// The window is as tall as the tallest the panel has been, glued to the Control Center at its bottom; the panel sits
// at the bottom of it. When rows leave and the panel gets shorter its top edge glides down, and the window never
// has to shrink (which would have moved everything above the rows that stayed).
void NotificationCenter::Impl::ApplyShift(bool instant) {
    if (!panelVis) return;
    // Only where the window is glued at its bottom (above the Control Center, or above the dock); a panel at the top stays at the top.
    const float want = attached || settings::Get().halo2 ? std::max(0.0f, winH - totalH) : 0.0f;
    if (want == shift) return;
    shift = want;
    if (instant || settings::Get().reduceMotion) {
        panelVis.StopAnimation(L"Offset.Y");
        panelVis.Offset({0, want * s, 0});
        return;
    }
    auto a = comp.CreateScalarKeyFrameAnimation();
    a.InsertKeyFrame(1.0f, want * s, Ease());
    a.Duration(std::chrono::milliseconds(ui::kSlowMs));
    panelVis.StartAnimation(L"Offset.Y", a);
}

void NotificationCenter::Impl::Draw(Card& c, bool hover, int part) {
    if (!c.surf) return;
    auto interop = c.surf.as<ICompositionDrawingSurfaceInterop>();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    POINT off{};
    if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off))) return;
    try {
        auto const& r = c.row;
        const auto& pal = theme::P();
        dc->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(static_cast<float>(off.x), static_cast<float>(off.y)));
        dc->Clear(ColorF(0, 0.0f));
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        winrt::com_ptr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(kText, br.put());
        const bool pressed = !pressKey.empty() && r.key == pressKey && pressPart == 0;
        const D2D1_RECT_F rowRect = D2D1::RectF(kPanelPad, 0, kW - kPanelPad, r.h);
        // A tile on the glass: the palette's fill, fillHover under the pointer, fillPress while pressed. The calendar is not a button.
        if (r.kind == K::Notif || r.kind == K::Group || r.kind == K::Calendar) {
            br->SetColor(r.kind == K::Calendar ? pal.fill : pressed ? pal.fillPress : hover ? pal.fillHover : pal.fill);
            dc->FillRoundedRectangle(D2D1::RoundedRect(rowRect, kRadius, kRadius), br.get());
        }
        switch (r.kind) {
            case K::Collapse:
                if (hover) {
                    br->SetColor(pressed ? pal.fillPress : pal.fillHover);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(rowRect, ui::kRadiusHover, ui::kRadiusHover), br.get());
                }
                br->SetColor(hover ? kText : kDim);
                dc->DrawText(L"Show less", 9, fCapC.get(), rowRect, br.get());
                break;
            case K::More: {
                std::wstring t = std::to_wstring(r.count) + L" more";
                br->SetColor(kDim);
                dc->DrawText(t.c_str(), static_cast<UINT32>(t.size()), fCapC.get(), rowRect, br.get());
                break;
            }
            case K::Empty: {
                br->SetColor(kDim);
                const std::wstring text = haveData ? L"You're all caught up" : L"Checking notifications…";
                dc->DrawText(text.c_str(), static_cast<UINT32>(text.size()), fBodyC.get(), rowRect, br.get());
                break;
            }
            case K::Header: DrawHeader(dc.get(), br.get(), r, hover ? part : -1); break;
            case K::Calendar: DrawCalendar(dc.get(), br.get(), hover ? part : -1); break;
            default: DrawNotif(dc.get(), br.get(), r, hover, hover && part == 1); break;
        }
    } catch (...) {}
    interop->EndDraw();
}

// "Notifications" at the left, Clear all at the right (only while there is something to clear).
void NotificationCenter::Impl::DrawHeader(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, Row const& r, int part) {
    const auto& pal = theme::P();
    const float right = kW - kPanelPad;
    br->SetColor(kText);
    dc->DrawText(L"Notifications", 13, fNav.get(), D2D1::RectF(kPanelPad + ui::kS1, 0, right - kClearW, r.h), br);
    if (!Visible()) return;
    const D2D1_ROUNDED_RECT btn = D2D1::RoundedRect(D2D1::RectF(right - kClearW, (r.h - kCollapseH) / 2, right, (r.h + kCollapseH) / 2),
                                                    ui::kRadiusHover, ui::kRadiusHover);
    if (part == 2) {
        br->SetColor(!pressKey.empty() && r.key == pressKey && pressPart == 2 ? pal.fillPress : pal.fillHover);
        dc->FillRoundedRectangle(btn, br);
    }
    br->SetColor(part == 2 ? kText : kDim);
    dc->DrawText(L"Clear all", 9, fCapC.get(), btn.rect, br);
}

// A notification card: the app's icon (28) at the left; the title (14 semibold) over up to two lines of body; at the
// right of the title the app and the age (12, muted), which the close button replaces while the pointer is over it.
void NotificationCenter::Impl::DrawNotif(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, Row const& r, bool hover, bool closeHover) {
    const auto& pal = theme::P();
    const float left = kPanelPad + kPadX, right = kW - kPanelPad - kPadX;  // the card's inner edges
    const D2D1_ROUNDED_RECT ir = D2D1::RoundedRect(D2D1::RectF(left, kPadY, left + kIcon, kPadY + kIcon), kIconRadius, kIconRadius);
    auto ic = icons.find(r.n.appKey);
    bool drawn = false;
    if (ic != icons.end()) {
        winrt::com_ptr<ID2D1Bitmap> bmp;
        auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(ic->second.w, ic->second.h), ic->second.px.data(), ic->second.w * 4, &props, bmp.put()))) {
            winrt::com_ptr<ID2D1BitmapBrush> bb;
            if (SUCCEEDED(dc->CreateBitmapBrush(bmp.get(), bb.put()))) {
                bb->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                bb->SetTransform(D2D1::Matrix3x2F::Scale(kIcon / ic->second.w, kIcon / ic->second.h) * D2D1::Matrix3x2F::Translation(ir.rect.left, ir.rect.top));
                // a plate behind transparent logos so they read on the glass
                br->SetColor(pal.iconPlate);
                dc->FillRoundedRectangle(ir, br);
                dc->FillRoundedRectangle(ir, bb.get());
                drawn = true;
            }
        }
    }
    if (!drawn) {  // no logo: a tile with the app's letter
        br->SetColor(pal.off);
        dc->FillRoundedRectangle(ir, br);
        std::wstring letter = r.n.app.empty() ? L"?" : std::wstring(1, static_cast<wchar_t>(towupper(r.n.app[0])));
        br->SetColor(kText);
        dc->DrawText(letter.c_str(), 1, fPill.get(), ir.rect, br);
    }

    const float tx = kTextX, tw = TextW();
    // the caption: the app, how many are folded into this card, and how long ago
    std::wstring cap = r.n.app.empty() ? L"Notification" : r.n.app;
    if (r.kind == K::Group && r.count > 1) cap += L" · " + std::to_wstring(r.count);
    cap += L" · " + Rel(r.n.ft);
    float capW = 0;
    winrt::com_ptr<IDWriteTextLayout> lay;
    if (SUCCEEDED(dw->CreateTextLayout(cap.c_str(), static_cast<UINT32>(cap.size()), fTime.get(), tw / 2, kHeadLine, lay.put()))) {
        DWRITE_TEXT_METRICS tm{};
        lay->GetMetrics(&tm);
        capW = tm.widthIncludingTrailingWhitespace;
    }
    float titleRight = right - capW - ui::kS2;
    if (hover) {  // the close button where the caption was
        const float rad = kHeadLine / 2;
        const D2D1_POINT_2F ctr = D2D1::Point2F(right - rad, kPadY + rad);
        const bool down = closeHover && !pressKey.empty() && r.key == pressKey && pressPart == 1;
        br->SetColor(theme::Wash(down ? 0.40f : closeHover ? 0.32f : 0.16f));
        dc->FillEllipse(D2D1::Ellipse(ctr, rad, rad), br);
        br->SetColor(kText);
        const float arm = ui::kS1 * 0.8f, stroke = ui::kHair * 1.4f;
        dc->DrawLine(D2D1::Point2F(ctr.x - arm, ctr.y - arm), D2D1::Point2F(ctr.x + arm, ctr.y + arm), br, stroke);
        dc->DrawLine(D2D1::Point2F(ctr.x - arm, ctr.y + arm), D2D1::Point2F(ctr.x + arm, ctr.y - arm), br, stroke);
        titleRight = right - kHeadLine - ui::kS2;
    } else {
        br->SetColor(kDim);
        dc->DrawText(cap.c_str(), static_cast<UINT32>(cap.size()), fTime.get(), D2D1::RectF(right - capW, kPadY, right, kPadY + kHeadLine), br);
    }

    std::wstring title = r.n.title.empty() ? L"New notification" : r.n.title;
    br->SetColor(kText);
    dc->DrawText(title.c_str(), static_cast<UINT32>(title.size()), fTitle.get(), D2D1::RectF(tx, kPadY, titleRight, kPadY + kHeadLine), br);
    if (!r.n.body.empty()) {
        std::wstring body = r.n.body;
        int lines = 0;
        MeasureBody(body, tw, &lines);
        br->SetColor(pal.textSoft);
        dc->DrawText(body.c_str(), static_cast<UINT32>(body.size()), fBody.get(), D2D1::RectF(tx, kPadY + kHeadLine, tx + tw, kPadY + kHeadLine + kLine * 2), br);
    }
}

// The calendar tile: the month and its two arrows, the weekday letters, and six weeks; today is an accent disc.
void NotificationCenter::Impl::DrawCalendar(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, int part) {
    const auto& pal = theme::P();
    wchar_t buf[96];
    SYSTEMTIME t = today;
    const float left = kPanelPad + kPadX, right = kW - kPanelPad - kPadX;
    if (!attached && !settings::Get().halo2) {  // big weekday + date (standalone only; attached, the Control Center header shows them)
        br->SetColor(accent);
        if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"dddd", buf, 96, nullptr)) {
            CharUpperW(buf);
            dc->DrawText(buf, static_cast<UINT32>(wcslen(buf)), fCalDow.get(), D2D1::RectF(left, kPadY, right, kPadY + kHeadLine), br);
        }
        br->SetColor(kText);
        if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"d MMMM", buf, 96, nullptr))
            dc->DrawText(buf, static_cast<UINT32>(wcslen(buf)), fBig.get(), D2D1::RectF(left, kPadY + kHeadLine, right, kCalHead - ui::kS1), br);
    }

    // month nav
    SYSTEMTIME mo{};
    mo.wYear = static_cast<WORD>(calYear); mo.wMonth = static_cast<WORD>(calMonth); mo.wDay = 1;
    br->SetColor(kText);
    if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &mo, L"MMMM yyyy", buf, 96, nullptr))
        dc->DrawText(buf, static_cast<UINT32>(wcslen(buf)), fNav.get(), D2D1::RectF(left, kCalHead, right - 2 * kNavStep, kCalHead + kCalNav), br);
    const float cy = kCalHead + kCalNav / 2, ax = ui::kS1 / 2, ay = ui::kS1 + ui::kS1 / 8, stroke = ui::kHair * 1.5f;
    for (int d = 0; d < 2; ++d) {
        const float cx = right - ui::kRadiusSmall - (1 - d) * kNavStep;  // previous, then next
        if (part == 3 + d) {
            br->SetColor(!pressKey.empty() && pressKey == L"cal" && pressPart == part ? pal.fillPress : pal.fillHover);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), ui::kRadiusSmall, ui::kRadiusSmall), br);
        }
        br->SetColor(kText);
        float dir = d ? 1.0f : -1.0f;
        dc->DrawLine(D2D1::Point2F(cx - dir * ax, cy - ay), D2D1::Point2F(cx + dir * ax, cy), br, stroke);
        dc->DrawLine(D2D1::Point2F(cx + dir * ax, cy), D2D1::Point2F(cx - dir * ax, cy + ay), br, stroke);
    }

    // weekday letters and the grid
    int fdVal = 0;
    GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK | LOCALE_RETURN_NUMBER, reinterpret_cast<LPWSTR>(&fdVal), 2);
    const int firstSun = (fdVal + 1) % 7;  // 0 = Monday in the locale, SYSTEMTIME counts from Sunday
    const float gx = left, cw = (right - left) / 7, dowY = kCalHead + kCalNav + kNavGap, gridY = dowY + kCalDow + kDowGap;
    br->SetColor(kDim);
    for (int c = 0; c < 7; ++c) {
        int mon = ((firstSun + c) % 7 + 6) % 7;
        wchar_t nm[16] = L"";
        GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SABBREVDAYNAME1 + mon, nm, 16);
        UINT32 n = nm[0] ? 1 : 0;
        if (nm[0] >= 0xD800 && nm[0] < 0xDC00) n = 2;
        dc->DrawText(nm, n, fDow.get(), D2D1::RectF(gx + c * cw, dowY, gx + (c + 1) * cw, dowY + kCalDow), br);
    }
    FILETIME ft;
    SYSTEMTIME first{};
    SystemTimeToFileTime(&mo, &ft);
    FileTimeToSystemTime(&ft, &first);
    const int offset = (first.wDayOfWeek - firstSun + 7) % 7;
    const int dim = DaysIn(calYear, calMonth);
    const int prevDim = calMonth == 1 ? 31 : DaysIn(calYear, calMonth - 1);
    for (int i = 0; i < 42; ++i) {
        int day = i - offset + 1;
        bool inMonth = day >= 1 && day <= dim;
        if (day < 1) day += prevDim;
        else if (day > dim) day -= dim;
        const float cx = gx + (i % 7) * cw + cw / 2, cyy = gridY + (i / 7) * kCalRow + kCalRow / 2;
        const bool isToday = inMonth && calYear == today.wYear && calMonth == today.wMonth && day == today.wDay;
        if (isToday) {
            br->SetColor(accent);
            const float rad = std::min(ui::kRadiusSmall, kCalRow / 2 - 1);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cyy), rad, rad), br);
        }
        std::wstring ds = std::to_wstring(day);
        br->SetColor(isToday ? pal.onAccent : inMonth ? kText : theme::A(kDim, 0.6f));
        dc->DrawText(ds.c_str(), static_cast<UINT32>(ds.size()), isToday ? fDayB.get() : fDay.get(),
                     D2D1::RectF(cx - cw / 2, cyy - kCalRow / 2, cx + cw / 2, cyy + kCalRow / 2), br);
    }
}

// Only newly arriving alerts animate independently; opening moves the column as one.
void NotificationCenter::Impl::AnimateIn(Card& c) {
    if (settings::Get().reduceMotion) { c.outer.Opacity(1); return; }
    const auto slow = std::chrono::milliseconds(ui::kSlowMs);
    c.outer.Opacity(0);
    auto fade = comp.CreateScalarKeyFrameAnimation();
    fade.InsertKeyFrame(1.0f, 1.0f);
    fade.Duration(slow);
    c.outer.StartAnimation(L"Opacity", fade);
    auto slide = comp.CreateScalarKeyFrameAnimation();
    slide.InsertKeyFrame(0.0f, ui::kS2 * s);
    slide.InsertKeyFrame(1.0f, 0.0f, Ease());
    slide.Duration(slow);
    c.outer.StartAnimation(L"Offset.X", slide);
}

void NotificationCenter::Impl::AnimateOut(Card& c) {
    if (settings::Get().reduceMotion) { c.outer.Opacity(0); return; }
    auto fade = comp.CreateScalarKeyFrameAnimation();
    fade.InsertKeyFrame(1.0f, 0.0f);
    fade.Duration(std::chrono::milliseconds(ui::kFastMs));
    c.outer.StartAnimation(L"Opacity", fade);
}

// Diffs the wanted rows against the live cards: new ones animate in, gone ones fade out,
// survivors glide to their new slot. Top to bottom: the calendar, the heading, the notifications.
void NotificationCenter::Impl::Update(bool firstShow) {
    if (st != St::Open || !root) return;
    GetLocalTime(&today);
    auto src = BuildRows();

    std::vector<Row> rows;
    float y = kPanelPad;
    auto add = [&](Row r, float h) {
        r.h = h;
        r.y = y;
        y += h + kGap;
        rows.push_back(std::move(r));
    };
    {
        Row r;
        r.key = L"cal";
        r.kind = K::Calendar;
        add(std::move(r), kCalH);
    }
    {
        Row r;
        r.key = L"hdr";
        r.kind = K::Header;
        r.count = Visible();
        add(std::move(r), kHeadH);
    }
    const float cardsAvail = availH - 2 * kPanelPad - (kHeadH + kGap) - (kCalH + kGap);
    if (src.empty()) {
        Row r;
        r.key = L"empty";
        r.kind = K::Empty;
        add(std::move(r), kEmptyH);
    }
    // heights first, then keep the prefix that fits under the card limit
    struct Sized { Row r; float h; };
    std::vector<Sized> sized;
    int counted = 0;
    for (auto& r : src) {
        float h;
        if (r.kind == K::Collapse) h = kCollapseH;
        else if (++counted > (attached ? kMaxCardsAttached : kMaxCards) + 1) h = 0;  // past the card limit: only "N more" counts it, so skip the text layouts (hundreds of toasts)
        else {
            int lines = 0;
            std::wstring b = r.n.body;
            MeasureBody(b, TextW(), &lines);
            h = std::max(kMinH, 2 * kPadY + kHeadLine + kLine * lines);
        }
        sized.push_back({std::move(r), h});
    }
    size_t keep = 0;
    float used = 0;
    int cardsShown = 0;
    for (auto& z : sized) {
        const bool isCard = z.r.kind != K::Collapse;
        float use = z.h + kGap;
        if ((isCard && cardsShown >= (attached ? kMaxCardsAttached : kMaxCards)) || used + use > cardsAvail) break;
        used += use;
        cardsShown += isCard;
        ++keep;
    }
    // room for the "N more" pill
    if (keep < sized.size() && !attached)
        while (keep > 1 && used + kMoreH + kGap > cardsAvail) {
            --keep;
            used -= sized[keep].h + kGap;
        }
    int more = 0;
    for (size_t i = keep; i < sized.size(); ++i)
        if (sized[i].r.kind == K::Notif) more += 1;
        else if (sized[i].r.kind == K::Group) more += sized[i].r.count;
    for (size_t i = 0; i < keep; ++i) {
        add(std::move(sized[i].r), sized[i].h);
    }
    if (more && (!attached || used + kMoreH + kGap <= cardsAvail)) {
        Row r;
        r.key = L"more";
        r.kind = K::More;
        r.count = more;
        add(std::move(r), kMoreH);
    }
    totalH = y - kGap + kPanelPad;
    if (!frame.outer) {  // the one glass panel behind every row
        frame.row.h = totalH;
        frame.row.kind = K::Calendar;
        CreateCard(frame, true);
        panelVis.Children().InsertAtBottom(frame.outer);
    } else {
        ResizeFrame(!firstShow);
    }

    std::vector<Card> next;
    for (auto& r : rows) {
        std::wstring sig = r.n.title + L"\x1f" + r.n.body + L"\x1f" + Rel(r.n.ft) + L"\x1f" + std::to_wstring(r.count) + L"\x1f" +
                           std::to_wstring(r.h) + (r.kind == K::Group ? L"g" : L"") + (icons.count(r.n.appKey) ? L"i" : L"") +
                           (r.kind == K::Header ? std::to_wstring(Visible()) : L"") +
                           (r.kind == K::Calendar ? std::to_wstring(today.wYear * 10000 + today.wMonth * 100 + today.wDay) : L"");
        auto it = std::find_if(cards.begin(), cards.end(), [&](Card const& c) { return c.row.key == r.key && !c.gone; });
        if (it != cards.end() && it->row.h == r.h && it->row.kind == r.kind) {
            Card c = std::move(*it);
            cards.erase(it);
            bool moved = c.row.y != r.y;
            c.row = r;
            if (c.sig != sig) { c.sig = sig; Draw(c, false, -1); }
            if (moved) {
                auto glide = comp.CreateScalarKeyFrameAnimation();
                glide.InsertKeyFrame(1.0f, r.y * s, Ease());
                glide.Duration(settings::Get().reduceMotion ? 1ms : std::chrono::milliseconds(ui::kSlowMs));
                c.outer.StartAnimation(L"Offset.Y", glide);
            }
            next.push_back(std::move(c));
        } else {
            Card c;
            c.row = r;
            c.sig = sig;
            CreateCard(c);
            c.outer.Offset({0, r.y * s, 0});
            panelVis.Children().InsertAtTop(c.outer);
            if (!firstShow) AnimateIn(c);  // opening moves the whole column once, like the dock
            next.push_back(std::move(c));
        }
    }
    // whatever is left disappears
    for (auto& c : cards) {
        c.gone = true;
        AnimateOut(c);
        dying.push_back(std::move(c));
    }
    cards = std::move(next);
    hoverCard = -1;
    if (!dying.empty()) SetTimer(hwnd, kTimerGone, ui::kSlowMs, nullptr);
    Place();
    ApplyShift(firstShow);
}

// The window is content-sized when it opens, with motion::kPad of empty margin around the visual; it grows with
// the rows and keeps its height while it is open (ApplyShift seats the rows at its bottom, against the Control Center).
void NotificationCenter::Impl::Place() {
    if (!hwnd) return;
    float h = totalH;
    h = std::max(h, winH);
    h = std::min(h, availH);
    winH = h;
    const int wPx = static_cast<int>(std::ceil((kW + 2 * motion::kPad) * s));
    const int hPx = std::max(1, static_cast<int>(std::ceil((h + 2 * motion::kPad) * s)));
    int x = work.right - wPx + static_cast<int>((motion::kPad - kEdge) * s);
    int yy = work.top + static_cast<int>((kEdge - motion::kPad) * s);
    if (!attached && settings::Get().halo2)
        yy = work.bottom - hPx + static_cast<int>((motion::kPad - kEdge - DockClearance()) * s);
    if (attached) {  // directly above the Control Center, same left edge
        const int pad = static_cast<int>(std::lround(motion::kPad * s));
        x = anchorRc.left - pad;
        yy = anchorRc.top - static_cast<int>(std::lround(kAttachGap * s)) - hPx + pad;
    }
    SetWindowPos(hwnd, HWND_TOPMOST, x, yy, wPx, hPx, SWP_NOACTIVATE);
}

// The panel takes focus so Esc works and clicking elsewhere closes it (same as the Control Center).
void NotificationCenter::Impl::Focus() {
    DWORD me = GetCurrentThreadId(), fg = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    bool attached = fg && fg != me && AttachThreadInput(me, fg, TRUE);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(me, fg, FALSE);
}

// Monitor, scale, width, available height and calendar size. Attached, everything follows the Control Center.
void NotificationCenter::Impl::ApplyGeometry() {
    HMONITOR hm;
    if (attached) hm = MonitorFromRect(&anchorRc, MONITOR_DEFAULTTOPRIMARY);
    else hm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(hm, &mi);
    work = mi.rcWork;
    monitorBottom = mi.rcMonitor.bottom;
    UINT dx = 96, dy = 96;
    GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy);
    s = dx / 96.0f;
    if (!attached) {
        kW = kWStd;
        kCalHead = settings::Get().halo2 ? kPadY : kCalHeadStd;
        kCalRow = settings::Get().halo2 ? ui::kNotificationCalendarRow : kCalRowStd;
        kCalH = kCalHead + kCalNav + kNavGap + kCalDow + kDowGap + 6 * kCalRow + kPadY;
        availH = (work.bottom - work.top) / s - 2 * kEdge - DockClearance();
        return;
    }
    kW = (anchorRc.right - anchorRc.left) / s;
    const float bottom = anchorRc.top - kAttachGap * s;
    availH = std::max(120.0f, (bottom - mi.rcMonitor.top) / s - kAttachMargin);
    // Compact calendar: just the month row, the weekday letters and the grid. Shorter rows only if even
    // the calendar alone would not fit (cards are dropped first, see Update).
    kCalHead = kPadY;
    auto calH = [&](float row) { return kCalHead + kCalNav + kNavGap + kCalDow + kDowGap + 6 * row + kPadY; };
    kCalRow = availH < calH(ui::kS6) ? kHeadLine : ui::kS6;
    kCalH = calH(kCalRow);
}

void NotificationCenter::Impl::Open() {
    if (st == St::Open) return;
    if (st == St::Closing) Teardown();
    visible = true;
    try {
        ApplyGeometry();
        GetLocalTime(&today);
        calYear = today.wYear;
        calMonth = today.wMonth;
        BuildFonts();
        hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, L"Halo Notification Center", WS_POPUP,
                               work.right - 1, work.top, 1, 1, nullptr, nullptr, inst, this);
        if (!hwnd) { visible = false; return; }
        BOOL on = TRUE;
        DwmSetWindowAttribute(hwnd, 17 /* DWMWA_USE_HOSTBACKDROPBRUSH */, &on, sizeof(on));
        winrt::check_hresult(comp.as<ICompositorDesktopInterop>()->CreateDesktopWindowTarget(hwnd, TRUE, winrt::put_abi(target)));
        root = comp.CreateContainerVisual();
        root.RelativeSizeAdjustment({1, 1});
        target.Root(root);
        motionVis = comp.CreateContainerVisual();
        motionVis.Size({std::ceil(kW * s), 1});
        const float3 rest{motion::kPad * s, motion::kPad * s, 0};
        motionVis.Offset(rest);
        root.Children().InsertAtTop(motionVis);
        panelVis = comp.CreateContainerVisual();
        panelVis.Size({std::ceil(kW * s), 1});
        motionVis.Children().InsertAtTop(panelVis);
        // The grain covers the whole panel, which can be as tall as the work area.
        try { noise = NoiseBrush(static_cast<int>(std::ceil(kW * s)), static_cast<int>(work.bottom - work.top)); } catch (...) { noise = nullptr; }
        st = St::Open;
        winH = 0;
        shift = 0;
        Update(true);
        motion::In(comp, motionVis, rest, Travel(), MotionConfig());  // before the show: no frame at rest first
        ShowWindow(hwnd, attached ? SW_SHOWNOACTIVATE : SW_SHOW);  // attached: the Control Center keeps the focus
        if (!attached) Focus();
        entered = false;
        outSince = 0;
        if (!attached) SetTimer(hwnd, kTimerLeave, 100, nullptr);
        SetEvent(evReq);
        svc::Log(std::wstring(L"notifications: open") + (attached ? L" (attached)" : L"") + L" availH=" + std::to_wstring(static_cast<int>(availH)) +
                 L" totalH=" + std::to_wstring(static_cast<int>(totalH)));
    } catch (winrt::hresult_error const& e) {
        svc::Log(L"notifications: open failed: " + std::wstring(e.message().c_str()));
        Teardown();
    }
}

void NotificationCenter::Impl::CheckPointer() {
    if (st != St::Open || attached || !settings::Get().cc.closeOnLeave || (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) return;
    POINT p;
    RECT r;
    if (!GetCursorPos(&p) || !GetWindowRect(hwnd, &r)) return;
    if (PtInRect(&r, p)) entered = true;
    if (!byPointer && !entered) return;
    const int slack = static_cast<int>(ui::kS4 * s);
    InflateRect(&r, slack, slack);
    bool inside = PtInRect(&r, p);
    // Allow an edge-opened panel to be reached before the cursor has entered it.
    if (!entered && p.x >= work.right - slack && p.x < work.right && p.y >= work.top && p.y < work.bottom) inside = true;
    if (inside) { outSince = 0; return; }
    const auto now = GetTickCount64();
    if (!outSince) outSince = now;
    else if (now - outSince >= static_cast<ULONGLONG>(settings::Get().taskbar.hideDelay)) Dismissed();
}

void NotificationCenter::Impl::Close() {
    visible = false;
    if (st != St::Open) return;
    st = St::Closing;
    KillTimer(hwnd, kTimerLeave);
    motion::Out(comp, motionVis, {motion::kPad * s, motion::kPad * s, 0}, Travel(), MotionConfig());
    SetTimer(hwnd, kTimerClose, motion::OutMs(MotionConfig()) + 10, nullptr);
}

void NotificationCenter::Impl::Teardown() {
    visible = false;
    if (hwnd) { KillTimer(hwnd, kTimerGone); KillTimer(hwnd, kTimerClose); KillTimer(hwnd, kTimerLeave); }
    cards.clear();
    dying.clear();
    frame = {};
    panelVis = nullptr;
    motionVis = nullptr;
    shift = 0;
    pressKey.clear();
    pressPart = -1;
    root = nullptr;
    target = nullptr;
    noise = nullptr;
    st = St::Closed;  // before DestroyWindow: its WM_ACTIVATE must not find the column Open and dismiss both panels
    if (hwnd) DestroyWindow(hwnd);
    hwnd = nullptr;
    hoverCard = -1;
    tracking = false;
}

// ---------------------------------------------------------------------------------------------
// public

NotificationCenter::NotificationCenter(HINSTANCE inst, HWND, wuc::Compositor comp, wuc::CompositionGraphicsDevice gdev)
    : m(std::make_unique<Impl>(this, inst, std::move(comp), std::move(gdev))) {
    m->Start();
}
NotificationCenter::~NotificationCenter() { m->Stop(); }
void NotificationCenter::Toggle() { IsOpen() ? Close() : Open(); }
void NotificationCenter::Open(bool byPointer) { m->byPointer = byPointer; m->Open(); }
void NotificationCenter::Close() { m->Close(); }
bool NotificationCenter::IsOpen() const { return m->st == Impl::St::Open; }
HWND NotificationCenter::Hwnd() const { return m->st == Impl::St::Closed ? nullptr : m->hwnd; }
// Attach above the Control Center panel (physical px); an empty rect detaches. Re-lays out while open.
void NotificationCenter::SetAnchor(RECT ccPanel) {
    m->attached = !settings::Get().halo2 && ccPanel.right > ccPanel.left;
    m->anchorRc = ccPanel;
    if (m->st == Impl::St::Open && m->attached) {
        m->ApplyGeometry();
        m->Update(false);
    }
}

}  // namespace halo
