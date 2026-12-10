// Halo's embedded type: Inter (the stand-in for SF Pro) and Material Symbols Rounded Filled (for SF Symbols), from
// src/cc_fonts.h, loaded into one in-memory DirectWrite collection that the Control Center and Start share.
// Nothing is installed: a surface passes Collection() to CreateTextFormat and asks for kInter / kSymbols.
#pragma once

#include <windows.h>
#include <dwrite_3.h>
#include <string>
#include <string_view>
#include <utility>
#include <winrt/base.h>

#include "cc_fonts.h"

namespace halo::fonts {

constexpr wchar_t kInter[] = L"Halo Inter", kSymbols[] = L"Halo Symbols";

// The shared collection, built once per process; nullptr if DirectWrite can't load it (then use the system fonts).
inline IDWriteFontCollection* Collection(IDWriteFactory* base) {
    static winrt::com_ptr<IDWriteFontCollection1> coll;
    static bool tried = false;
    if (!base || std::exchange(tried, true)) return coll.get();
    try {
        winrt::com_ptr<IDWriteFactory5> f;
        winrt::check_hresult(base->QueryInterface(__uuidof(IDWriteFactory5), f.put_void()));
        static winrt::com_ptr<IDWriteInMemoryFontFileLoader> loader;  // must outlive every font that uses it
        winrt::check_hresult(f->CreateInMemoryFontFileLoader(loader.put()));
        winrt::check_hresult(f->RegisterFontFileLoader(loader.get()));
        winrt::com_ptr<IDWriteFontSetBuilder1> b;
        winrt::check_hresult(f->CreateFontSetBuilder(b.put()));
        auto add = [&](void const* data, UINT32 size) {
            winrt::com_ptr<IDWriteFontFile> file;
            winrt::check_hresult(loader->CreateInMemoryFontFileReference(f.get(), data, size, nullptr, file.put()));
            winrt::check_hresult(b->AddFontFile(file.get()));
        };
        add(ccfonts::kInterRegular, sizeof ccfonts::kInterRegular);
        add(ccfonts::kInterMedium, sizeof ccfonts::kInterMedium);
        add(ccfonts::kInterSemiBold, sizeof ccfonts::kInterSemiBold);
        add(ccfonts::kSymbols, sizeof ccfonts::kSymbols);
        winrt::com_ptr<IDWriteFontSet> set;
        winrt::check_hresult(b->CreateFontSet(set.put()));
        winrt::check_hresult(f->CreateFontCollectionFromFontSet(set.get(), coll.put()));
    } catch (...) {
        coll = nullptr;
    }
    return coll.get();
}

// The face for a text format: Halo Inter from the embedded collection (a semibold ask gets Medium, as in the
// Control Center), or `fallback` from the system fonts when the collection can't load.
struct Face {
    wchar_t const* family;
    IDWriteFontCollection* coll;
    DWRITE_FONT_WEIGHT weight;
};
inline Face Text(IDWriteFactory* f, wchar_t const* fallback, DWRITE_FONT_WEIGHT w) {
    if (auto* c = Collection(f)) return {kInter, c, w == DWRITE_FONT_WEIGHT_SEMI_BOLD ? DWRITE_FONT_WEIGHT_MEDIUM : w};
    return {fallback, nullptr, w};
}

// Segoe Fluent Icons codepoint -> the Material symbol drawn in its place (0 if there is none), so code written
// against Fluent glyphs draws the filled set unchanged.
inline wchar_t FromFluent(wchar_t g) {
    switch (g) {
        case 0xE701: return 0xE63E;  // Wi-Fi
        case 0xE702: return 0xE1A7;  // Bluetooth
        case 0xE704: return 0xE1E2;  // hotspot
        case 0xE706: return 0xE518;  // brightness
        case 0xE708: return 0xE1F9;  // focus / quiet hours
        case 0xE709: return 0xE195;  // airplane
        case 0xE70D: return 0xE5CF;  // chevron down
        case 0xE713: return 0xE8B8;  // settings
        case 0xE720: return 0xE029;  // microphone
        case 0xE721: return 0xE8B6;  // search
        case 0xE72B: return 0xE408;  // back
        case 0xE72E: return 0xE88D;  // lock
        case 0xE73E: return 0xE5CA;  // check
        case 0xE74F: return 0xE04F;  // mute
        case 0xE767: return 0xE32D;  // speaker
        case 0xE768: return 0xE037;  // play
        case 0xE769: return 0xE034;  // pause
        case 0xE76B: return 0xE408;  // chevron left
        case 0xE76C: return 0xE409;  // chevron right
        case 0xE790: return 0xEB37;  // dark mode
        case 0xE7E8: return 0xE8AC;  // power
        case 0xE7ED: return 0xE7F4;  // notifications
        case 0xE7F4: return 0xE30C;  // project / display
        case 0xE83F: return 0xEFDE;  // battery saver
        case 0xE892: return 0xE045;  // previous
        case 0xE893: return 0xE044;  // next
        case 0xE8D6: return 0xE3A1;  // music
        case 0xE992: case 0xE993: return 0xE04E;  // volume, no waves
        case 0xE994: return 0xE04D;  // volume, one wave
        case 0xE995: return 0xE050;  // volume, full
        case 0xEC15: return 0xE307;  // cast
        case 0xEC54: return 0xE02B;  // microphone off
        case 0xF08C: return 0xE1C6;  // night light
        case 0xF7ED: return 0xF7D2;  // snip
        default: return 0;
    }
}

// `text` with every Fluent glyph swapped for its Material one (glyphs without a match are kept).
inline std::wstring FromFluent(std::wstring_view text) {
    std::wstring out(text);
    for (auto& ch : out)
        if (wchar_t m = FromFluent(ch)) ch = m;
    return out;
}

}  // namespace halo::fonts
