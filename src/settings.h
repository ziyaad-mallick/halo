// Halo's user settings: %LOCALAPPDATA%\Halo\settings.ini, written by Halo Settings (halo-settings.exe) and
// watched by halo.exe. The keys, types, defaults and ranges are the table in settings.cpp; docs/SETTINGS.md
// is the contract. Values are clamped and bad ones fall back to the default, so a hand-edited file never
// breaks the shell.
#pragma once
#include <windows.h>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace halo::settings {

enum class Type { Bool, Int, Color, Effect, Theme };
enum class Effect { Rise, Bounce, Swipe, Fade, Swoop, None };
enum class Theme { System, Dark, Light };

// One key of the schema. For Int: lo..hi. For Color: `def` may be empty (= the theme's colour).
struct Key {
    const char* section;
    const char* name;
    Type type;
    const char* def;
    int lo = 0, hi = 0;
};
const std::vector<Key>& Schema();

// The glass and motion every surface has.
struct Surface {
    Effect effect = Effect::Rise;
    int speed = 100, motion = 100, opacity = 66, blur = 40;
    bool hasTint = false;
    uint32_t tint = 0;  // 0xRRGGBB, when hasTint
};
struct Taskbar : Surface {
    int iconSize = 48, magnification = 150, hideDelay = 500;
    int spacing = 10, thickness = 11, roundness = 80, lift = 6, zoomRange = 100;
    bool autohide = true, bounceOnLaunch = true, runningDots = true;
    bool alwaysOn = false;  // never hide, and reserve the dock's strip of the screen (an app bar), so maximised windows stop above it
};
struct ControlCenter : Surface {
    bool hotCorner = true, closeOnLeave = true, showMedia = true, showSliders = true;
    int cornerWidth = 20, cornerDelay = 120;
};
struct Start : Surface {
    int pinnedApps = 12, recentApps = 6, recentFiles = 10;  // classic Start, top to bottom: pinned, files, recent apps
    int columns = 6, iconSize = 44, width = 640, roundness = 36;  // classic Start's grid and shape
    bool dimDesktop = false;
};
struct Settings {
    Theme theme = Theme::System;
    uint32_t accent = 0x14A394;
    bool reduceMotion = false;
    int contrast = 1;  // 0 soft (flat tiles), 1 clear (firmer tiles with a hairline edge), 2 high
    int glass = 1;     // 0 clear (more see-through), 1 frosted (as designed), 2 solid (nearly opaque), 3 liquid (liquid.h)
    bool halo2 = false;  // HALO 2.0: Start hosts the control centre; the right edge is notifications + calendar
    bool developerMode = false;  // the dock's Windows logo opens Windows' power-user (Win+X) menu; Start stays on the Windows key
    Taskbar taskbar;
    ControlCenter cc;
    Start start;
};

// Raw values by "section.key" (only keys in the schema; values already validated).
using Values = std::map<std::string, std::string>;

std::wstring Dir();   // %LOCALAPPDATA%\Halo
std::wstring Path();  // ...\settings.ini

Values Read();                       // the file, validated; missing keys absent
Values Defaults();                   // every key at its default
Settings Parse(Values const& v);     // typed, defaults filled in
bool Write(Values const& v);         // atomic (tmp + MoveFileEx); writes every schema key
// Validates one value for "section.key"; returns the normalised value, or "" when it is not acceptable.
std::string Normalize(std::string const& sectionKey, std::string const& value);

// Pure ini handling (no file access). ParseIni keeps only valid schema keys; maxLine > 0 drops longer lines, and
// `dropped` (if given) counts the key lines and stray lines it could not keep (comments and headers are not counted).
Values ParseIni(std::string text, size_t maxLine = 0, int* dropped = nullptr);
std::string Serialize(Values const& v);   // the file text Write() would save
bool WriteText(std::string const& text);  // atomic (tmp + MoveFileEx)

// Import of an untrusted settings file (a shared theme). Only schema keys survive, each coerced by its type;
// keys the file does not mention keep their value in `currentIni`. `text` is the merged file; ok is false (and
// `error` says why) when `imported` is over kMaxImport bytes.
constexpr size_t kMaxImport = 64 * 1024, kMaxImportLine = 256;
struct ImportResult { bool ok = false; std::string text, error; int applied = 0, dropped = 0; };
ImportResult MergeImport(std::string const& currentIni, std::string const& imported);

// The settings Halo runs with. Reload() re-reads the file; true when anything changed.
const Settings& Get();
bool Reload();

// Watches Dir() on its own thread and posts `msg` to `hwnd` (debounced 150 ms) when settings.ini changes.
void Watch(HWND hwnd, UINT msg);

// Helpers for the surfaces.
inline float Speed(Surface const& s) { return s.speed / 100.0f; }    // duration ÷ this, period ÷ this
inline float Amount(Surface const& s) { return s.motion / 100.0f; }  // travel × this

}  // namespace halo::settings
