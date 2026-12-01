#include "song_popup.h"

#include "json_wire.h"
#include "log.h"
#include "wide_io.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

#pragma comment(lib, "gdiplus.lib")

namespace doomnet {

namespace {

constexpr double kEnterSeconds = 0.4;
constexpr double kHoldSeconds = 4.2;
constexpr double kExitSeconds = 0.4;

SongPopupModel g_model;
uint64_t g_seen_seq = 0;
ULONGLONG g_settings_stamp = 0;
ULONGLONG g_popup_stamp = 0;
bool g_primed = false;
HWND g_window = nullptr;
UINT_PTR g_timer = 0;
DWORD g_last_tick = 0;
ULONG_PTR g_gdi_token = 0;
bool g_gdi_started = false;
bool g_logged_window = false;
COLORREF g_accent = RGB(102, 192, 244);
double g_opacity = 0.7;

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), needed);
    return wide;
}

// Draws at the screen's real pixels instead of letting Windows stretch the panel.
class ScopedDpi {
public:
    ScopedDpi() {
        using SetContext = HANDLE(WINAPI*)(HANDLE);
        HMODULE user = GetModuleHandleW(L"user32.dll");
        auto set = user != nullptr ? reinterpret_cast<SetContext>(GetProcAddress(user, "SetThreadDpiAwarenessContext")) : nullptr;
        if (set != nullptr) {
            previous_ = set(reinterpret_cast<HANDLE>(-4));
            set_ = set;
        }
    }
    ~ScopedDpi() {
        if (set_ != nullptr && previous_ != nullptr) {
            set_(previous_);
        }
    }
    ScopedDpi(const ScopedDpi&) = delete;
    ScopedDpi& operator=(const ScopedDpi&) = delete;

private:
    HANDLE(WINAPI* set_)(HANDLE) = nullptr;
    HANDLE previous_ = nullptr;
};

std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

bool file_exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// The player keeps a small copy of each cover in 	humbs and the full one in lbums.
std::string find_art(const std::string& art_dir, const std::string& safe) {
    if (art_dir.empty() || safe.empty() || art_dir.find("..") != std::string::npos) {
        return {};
    }
    for (char ch : safe) {
        const bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!plain) {
            return {};
        }
    }
    const std::wstring dir = utf8_to_wide(art_dir);
    const std::wstring name = utf8_to_wide(safe);
    const std::wstring tries[] = {
        dir + L"\\thumbs\\" + name + L".jpg",
        dir + L"\\albums\\" + name + L".jpg",
        dir + L"\\albums\\" + name + L".jpeg",
        dir + L"\\albums\\" + name + L".png",
    };
    for (const std::wstring& candidate : tries) {
        if (file_exists(candidate)) {
            return wide_to_utf8(candidate);
        }
    }
    return {};
}

COLORREF color_from_hex(const std::string& hex, COLORREF fallback) {
    if (hex.size() != 7 || hex[0] != '#') {
        return fallback;
    }
    auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        if (ch >= 'A' && ch <= 'F') {
            return ch - 'A' + 10;
        }
        return -1;
    };
    int bytes[3] = {};
    for (int i = 0; i < 3; ++i) {
        const int hi = nibble(hex[static_cast<size_t>(1 + i * 2)]);
        const int lo = nibble(hex[static_cast<size_t>(2 + i * 2)]);
        if (hi < 0 || lo < 0) {
            return fallback;
        }
        bytes[i] = hi * 16 + lo;
    }
    return RGB(bytes[0], bytes[1], bytes[2]);
}

COLORREF accent_from_settings(const std::string& json) {
    Json parsed;
    std::string error;
    if (!json_parse(json, parsed, error)) {
        return RGB(102, 192, 244);
    }
    const std::string theme = parsed.key_string("uiColorTheme");
    if (theme == "red") {
        return RGB(179, 50, 50);
    }
    if (theme == "blue") {
        return RGB(61, 139, 253);
    }
    if (theme == "green") {
        return RGB(61, 155, 74);
    }
    if (theme == "custom") {
        return color_from_hex(parsed.key_string("uiCustomColor"), RGB(179, 50, 50));
    }
    return RGB(102, 192, 244);
}

void begin_exit(SongPopupModel& model) {
    if (model.phase == SongPopupPhase::Exit || model.phase == SongPopupPhase::Idle) {
        return;
    }
    model.exit_from = model.shown;
    model.phase = SongPopupPhase::Exit;
    model.phase_time = 0;
}

void begin_enter(SongPopupModel& model, const SongPopupShow& show) {
    model.phase = SongPopupPhase::Enter;
    model.phase_time = 0;
    model.shown = 0;
    model.exit_from = 1;
    model.place = show.place;
    model.title = show.title;
    model.artist = show.artist;
    model.art_path = show.art_path;
    model.has_pending = false;
}

RECT monitor_of_foreground() {
    HWND foreground = GetForegroundWindow();
    HMONITOR monitor = MonitorFromWindow(foreground != nullptr ? foreground : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) {
        RECT fallback = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        return fallback;
    }
    return info.rcMonitor;
}

// Sizes below are for a 1080p screen. Everything is multiplied by the
// monitor's height / 1080 so the panel is drawn at full resolution on 1440p
// and 4K instead of being stretched.
std::unique_ptr<Gdiplus::Bitmap> g_art;
std::string g_art_path;

std::unique_ptr<Gdiplus::Bitmap> load_art(const std::wstring& path) {
    std::unique_ptr<Gdiplus::Bitmap> source(Gdiplus::Bitmap::FromFile(path.c_str(), FALSE));
    if (!source || source->GetLastStatus() != Gdiplus::Ok || source->GetWidth() == 0 || source->GetHeight() == 0) {
        return nullptr;
    }
    const int side = 256;
    std::unique_ptr<Gdiplus::Bitmap> copy(new Gdiplus::Bitmap(side, side, PixelFormat32bppPARGB));
    Gdiplus::Graphics graphics(copy.get());
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    const double w = static_cast<double>(source->GetWidth());
    const double h = static_cast<double>(source->GetHeight());
    const double crop = std::min(w, h);
    Gdiplus::RectF dest(0, 0, static_cast<float>(side), static_cast<float>(side));
    graphics.DrawImage(source.get(), dest, static_cast<float>((w - crop) / 2), static_cast<float>((h - crop) / 2), static_cast<float>(crop), static_cast<float>(crop), Gdiplus::UnitPixel);
    return copy;
}

void paint_popup() {
    if (g_window == nullptr || g_model.phase == SongPopupPhase::Idle) {
        return;
    }
    const RECT monitor = monitor_of_foreground();
    double scale = static_cast<double>(monitor.bottom - monitor.top) / 1080.0;
    scale = std::max(0.75, std::min(scale, 2.5));
    auto px = [scale](double base) { return static_cast<int>(base * scale + 0.5); };
    const int panel_w = px(402);
    const int panel_h = px(58);
    const int margin = px(28);
    int rest_x = monitor.left + (monitor.right - monitor.left - panel_w) / 2;
    int rest_y = monitor.top + margin;
    if (g_model.place == SongPopupPlace::TopLeft || g_model.place == SongPopupPlace::BottomLeft) {
        rest_x = monitor.left + margin;
    } else if (g_model.place == SongPopupPlace::TopRight || g_model.place == SongPopupPlace::BottomRight) {
        rest_x = monitor.right - margin - panel_w;
    }
    if (song_popup_from_bottom(g_model.place)) {
        rest_y = monitor.bottom - margin - panel_h;
    }
    const double eased = song_popup_ease(g_model.shown);
    const int travel = static_cast<int>((1.0 - eased) * (panel_h + margin));
    const int y = song_popup_from_bottom(g_model.place) ? rest_y + travel : rest_y - travel;
    const int alpha = static_cast<int>(eased * 235.0);

    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = panel_w;
    info.bmiHeader.biHeight = -panel_h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ previous = SelectObject(memory, dib);

    if (g_gdi_started && dib != nullptr && bits != nullptr) {
        if (g_art_path != g_model.art_path) {
            g_art_path = g_model.art_path;
            g_art = g_art_path.empty() ? nullptr : load_art(utf8_to_wide(g_art_path));
        }
        // Draw straight into the premultiplied pixels of the window bitmap so
        // edges and letters are not smeared by a later conversion.
        Gdiplus::Bitmap surface(panel_w, panel_h, panel_w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(bits));
        Gdiplus::Graphics graphics(&surface);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
        const float edge_width = static_cast<float>(std::max(2, px(2)));
        const float radius = static_cast<float>(px(10));
        const float left = edge_width / 2;
        const float top = edge_width / 2;
        const float right = static_cast<float>(panel_w) - edge_width / 2;
        const float bottom = static_cast<float>(panel_h) - edge_width / 2;
        Gdiplus::GraphicsPath path;
        path.AddArc(left, top, radius * 2, radius * 2, 180, 90);
        path.AddArc(right - radius * 2, top, radius * 2, radius * 2, 270, 90);
        path.AddArc(right - radius * 2, bottom - radius * 2, radius * 2, radius * 2, 0, 90);
        path.AddArc(left, bottom - radius * 2, radius * 2, radius * 2, 90, 90);
        path.CloseFigure();
        Gdiplus::SolidBrush fill(Gdiplus::Color(static_cast<BYTE>(alpha * g_opacity), 22, 24, 28));
        graphics.FillPath(&fill, &path);
        Gdiplus::Pen edge(Gdiplus::Color(static_cast<BYTE>(alpha), GetRValue(g_accent), GetGValue(g_accent), GetBValue(g_accent)), edge_width);
        graphics.DrawPath(&edge, &path);

        const int pad = px(8);
        const int thumb = panel_h - pad * 2;
        int text_left = px(16);
        if (g_art) {
            Gdiplus::GraphicsPath thumb_path;
            const float tr = static_cast<float>(px(6));
            const float tx = static_cast<float>(pad);
            const float ty = static_cast<float>(pad);
            const float ts = static_cast<float>(thumb);
            thumb_path.AddArc(tx, ty, tr * 2, tr * 2, 180, 90);
            thumb_path.AddArc(tx + ts - tr * 2, ty, tr * 2, tr * 2, 270, 90);
            thumb_path.AddArc(tx + ts - tr * 2, ty + ts - tr * 2, tr * 2, tr * 2, 0, 90);
            thumb_path.AddArc(tx, ty + ts - tr * 2, tr * 2, tr * 2, 90, 90);
            thumb_path.CloseFigure();
            graphics.SetClip(&thumb_path);
            Gdiplus::ImageAttributes attributes;
            Gdiplus::ColorMatrix matrix = {{{1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0}, {0, 0, 0, static_cast<float>(alpha) / 255.0f, 0}, {0, 0, 0, 0, 1}}};
            attributes.SetColorMatrix(&matrix);
            graphics.DrawImage(g_art.get(), Gdiplus::Rect(pad, pad, thumb, thumb), 0, 0, 256, 256, Gdiplus::UnitPixel, &attributes);
            graphics.ResetClip();
            text_left = pad + thumb + px(12);
        }
        const int text_right_pad = px(14);
        const int meter_bar = std::max(2, px(3));
        const int meter_gap = std::max(2, px(3));
        const int meter_bars = 7;
        const int meter_w = meter_bars * meter_bar + (meter_bars - 1) * meter_gap;
        const int meter_h = px(26);
        const int meter_left = panel_w - text_right_pad - meter_w;
        const int view_w = meter_left - px(14) - text_left;
        Gdiplus::Font title_font(L"Segoe UI", static_cast<float>(17.0 * scale), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font artist_font(L"Segoe UI", static_cast<float>(13.0 * scale), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush title_brush(Gdiplus::Color(static_cast<BYTE>(alpha), 255, 255, 255));
        Gdiplus::SolidBrush artist_brush(Gdiplus::Color(static_cast<BYTE>(std::min(alpha, 210)), 196, 202, 210));
        const std::wstring title = utf8_to_wide(g_model.title.empty() ? "Unknown" : g_model.title);
        const std::wstring artist = utf8_to_wide(g_model.artist);
        Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
        Gdiplus::RectF title_box;
        graphics.MeasureString(title.c_str(), -1, &title_font, Gdiplus::PointF(0, 0), &format, &title_box);
        const double hold = g_model.phase == SongPopupPhase::Hold ? g_model.phase_time : 0;
        // The crawl is worked out in 1080p units so it moves at the same speed everywhere.
        const double scroll = song_popup_scroll(title_box.Width / scale, static_cast<double>(view_w) / scale, hold) * scale;
        graphics.SetClip(Gdiplus::Rect(text_left, 0, view_w, panel_h));
        const float title_h = static_cast<float>(17.0 * scale * 1.25);
        const float artist_h = static_cast<float>(13.0 * scale * 1.25);
        const float block = artist.empty() ? title_h : title_h + artist_h + static_cast<float>(px(1));
        const float title_y = (static_cast<float>(panel_h) - block) / 2;
        graphics.DrawString(title.c_str(), -1, &title_font, Gdiplus::PointF(std::floor(static_cast<float>(text_left) - static_cast<float>(scroll)), std::floor(title_y)), &format, &title_brush);
        if (!artist.empty()) {
            graphics.DrawString(artist.c_str(), -1, &artist_font, Gdiplus::PointF(static_cast<float>(text_left), std::floor(title_y + title_h + static_cast<float>(px(1)))), &format, &artist_brush);
        }
        graphics.ResetClip();

        // Moving bars show that the song is playing. They are not read from the audio.
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeNone);
        Gdiplus::SolidBrush meter_brush(Gdiplus::Color(static_cast<BYTE>(alpha), GetRValue(g_accent), GetGValue(g_accent), GetBValue(g_accent)));
        const double clock = static_cast<double>(GetTickCount()) / 1000.0;
        const int meter_base = (panel_h + meter_h) / 2;
        for (int bar = 0; bar < meter_bars; ++bar) {
            const double a = std::sin(clock * (5.1 + bar * 1.3) + bar * 1.7);
            const double b = std::sin(clock * (8.3 + bar * 0.7) + bar * 0.9);
            double level = 0.5 + 0.32 * a + 0.18 * b;
            level = std::max(0.12, std::min(level, 1.0));
            const int bar_h = std::max(px(3), static_cast<int>(level * meter_h));
            graphics.FillRectangle(&meter_brush, meter_left + bar * (meter_bar + meter_gap), meter_base - bar_h, meter_bar, bar_h);
        }
    }

    if (dib != nullptr && bits != nullptr && screen != nullptr) {
        POINT origin = {rest_x, y};
        SIZE size = {panel_w, panel_h};
        POINT source = {0, 0};
        BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_window, screen, &origin, &size, memory, &source, 0, &blend, ULW_ALPHA);
    }
    SelectObject(memory, previous);
    DeleteObject(dib);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
}
void ensure_window() {
    if (g_window != nullptr) {
        return;
    }
    if (!g_gdi_started) {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&g_gdi_token, &input, nullptr) != Gdiplus::Ok) {
            if (!g_logged_window) {
                log_event(L"warn", L"popup", L"The song display could not start its drawing, so song changes stay on the player only.");
                g_logged_window = true;
            }
            return;
        }
        g_gdi_started = true;
    }
    WNDCLASSW window_class = {};
    window_class.lpfnWndProc = [](HWND window, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {
        if (message == WM_TIMER) {
            const DWORD now = GetTickCount();
            double dt = g_last_tick == 0 ? 0.016 : static_cast<double>(now - g_last_tick) / 1000.0;
            if (dt > 0.1) {
                dt = 0.1;
            }
            g_last_tick = now;
            ScopedDpi aware;
            song_popup_advance(g_model, dt);
            if (g_model.phase == SongPopupPhase::Idle) {
                KillTimer(window, g_timer);
                g_timer = 0;
                ShowWindow(window, SW_HIDE);
                return 0;
            }
            paint_popup();
            return 0;
        }
        if (message == WM_NCHITTEST) {
            return HTTRANSPARENT;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    };
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"DoomNetSongPopup";
    RegisterClassW(&window_class);
    g_window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"DoomNetSongPopup",
        L"",
        WS_POPUP,
        0,
        0,
        460,
        78,
        nullptr,
        nullptr,
        window_class.hInstance,
        nullptr);
    if (g_window == nullptr && !g_logged_window) {
        log_event(L"warn", L"popup", L"The song display window was not created, so song changes stay on the player only.");
        g_logged_window = true;
    }
}

void show_model() {
    if (g_model.phase == SongPopupPhase::Idle) {
        return;
    }
    ensure_window();
    if (g_window == nullptr) {
        return;
    }
    ShowWindow(g_window, SW_SHOWNOACTIVATE);
    if (g_timer == 0) {
        g_last_tick = GetTickCount();
        g_timer = SetTimer(g_window, 1, 16, nullptr);
    }
    paint_popup();
}

ULONGLONG file_stamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA info = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        return 0;
    }
    ULARGE_INTEGER stamp = {};
    stamp.HighPart = info.ftLastWriteTime.dwHighDateTime;
    stamp.LowPart = info.ftLastWriteTime.dwLowDateTime;
    return stamp.QuadPart;
}

}  // namespace

SongPopupPlace song_popup_place_from(const std::string& value) {
    if (value == "off") {
        return SongPopupPlace::Off;
    }
    if (value == "bottomMiddle") {
        return SongPopupPlace::BottomMiddle;
    }
    if (value == "bottomRight") {
        return SongPopupPlace::BottomRight;
    }
    if (value == "bottomLeft") {
        return SongPopupPlace::BottomLeft;
    }
    if (value == "topRight") {
        return SongPopupPlace::TopRight;
    }
    if (value == "topLeft") {
        return SongPopupPlace::TopLeft;
    }
    if (value == "topMiddle") {
        return SongPopupPlace::TopMiddle;
    }
    return SongPopupPlace::TopMiddle;
}

bool song_popup_from_bottom(SongPopupPlace place) {
    return place == SongPopupPlace::BottomMiddle || place == SongPopupPlace::BottomLeft || place == SongPopupPlace::BottomRight;
}

double song_popup_ease(double shown) {
    if (shown < 0) {
        shown = 0;
    } else if (shown > 1) {
        shown = 1;
    }
    return shown * shown * (3.0 - 2.0 * shown);
}

double song_popup_scroll(double text_width, double view_width, double hold_elapsed) {
    if (text_width <= view_width || hold_elapsed <= 0.6) {
        return 0;
    }
    const double travel = text_width - view_width;
    double moved = (hold_elapsed - 0.6) * 30.0;
    if (moved > travel) {
        moved = travel;
    }
    return moved;
}

void song_popup_request(SongPopupModel& model, const SongPopupShow& show) {
    if (show.place == SongPopupPlace::Off) {
        model.has_pending = false;
        begin_exit(model);
        return;
    }
    if (model.phase == SongPopupPhase::Idle) {
        begin_enter(model, show);
        return;
    }
    if (model.phase == SongPopupPhase::Exit) {
        model.pending = show;
        model.has_pending = true;
        return;
    }
    model.pending = show;
    model.has_pending = true;
    begin_exit(model);
}

void song_popup_advance(SongPopupModel& model, double dt) {
    if (dt < 0) {
        dt = 0;
    }
    if (model.phase == SongPopupPhase::Idle) {
        return;
    }
    model.phase_time += dt;
    if (model.phase == SongPopupPhase::Enter) {
        const double t = model.phase_time / kEnterSeconds;
        if (t >= 1.0 - 1e-9) {
            const double extra = model.phase_time - kEnterSeconds;
            model.shown = 1;
            model.phase = SongPopupPhase::Hold;
            model.phase_time = 0;
            if (extra > 0) {
                song_popup_advance(model, extra);
            }
            return;
        }
        model.shown = t;
        return;
    }
    if (model.phase == SongPopupPhase::Hold) {
        if (model.phase_time + 1e-9 >= kHoldSeconds) {
            const double extra = model.phase_time - kHoldSeconds;
            model.shown = 1;
            model.exit_from = 1;
            model.phase = SongPopupPhase::Exit;
            model.phase_time = 0;
            if (extra > 0) {
                song_popup_advance(model, extra);
            }
        }
        return;
    }
    const double t = model.phase_time / kExitSeconds;
    if (t >= 1.0 - 1e-9) {
        const double extra = model.phase_time - kExitSeconds;
        model.shown = 0;
        if (model.has_pending) {
            const SongPopupShow next = model.pending;
            model.has_pending = false;
            begin_enter(model, next);
            if (extra > 0) {
                song_popup_advance(model, extra);
            }
            return;
        }
        model.phase = SongPopupPhase::Idle;
        model.phase_time = 0;
        return;
    }
    model.shown = model.exit_from * (1.0 - t);
}

void song_popup_poll(const std::wstring& root) {
    ScopedDpi aware;
    const std::wstring settings_path = root + L"\\player\\backend\\data\\settings.json";
    const ULONGLONG settings_stamp = file_stamp(settings_path);
    if (settings_stamp != 0 && settings_stamp != g_settings_stamp) {
        g_settings_stamp = settings_stamp;
        std::string settings;
        std::wstring error;
        if (read_entire_file(settings_path, settings, error)) {
            Json parsed;
            std::string parse_error;
            if (json_parse(settings, parsed, parse_error)) {
                g_accent = accent_from_settings(settings);
                const Json* opacity = parsed.find("songPopupOpacity");
                g_opacity = 0.7;
                if (opacity != nullptr && opacity->type == Json::Type::Number) {
                    g_opacity = std::max(0.2, std::min(opacity->n, 1.0));
                }
                const std::string place = parsed.key_string("songPopupPlace");
                if (place == "off") {
                    SongPopupShow dismiss;
                    dismiss.place = SongPopupPlace::Off;
                    song_popup_request(g_model, dismiss);
                }
            }
        }
    }

    const std::wstring popup_path = root + L"\\player\\backend\\data\\song_popup.json";
    std::string body;
    std::wstring error;
    const ULONGLONG popup_stamp = file_stamp(popup_path);
    if (popup_stamp == 0) {
        g_primed = true;
    }
    if (popup_stamp != 0 && popup_stamp != g_popup_stamp && read_entire_file(popup_path, body, error)) {
        g_popup_stamp = popup_stamp;
        Json parsed;
        std::string parse_error;
        if (json_parse(body, parsed, parse_error)) {
            const Json* seq = parsed.find("seq");
            const uint64_t number = seq != nullptr && seq->type == Json::Type::Number ? static_cast<uint64_t>(seq->n) : 0;
            if (!g_primed) {
                // A file from an earlier run is not a song change.
                g_primed = true;
                g_seen_seq = number;
            } else if (number != 0 && number != g_seen_seq) {
                g_seen_seq = number;
                SongPopupShow show;
                show.seq = number;
                show.title = parsed.key_string("title");
                show.artist = parsed.key_string("artist");
                show.art_path = find_art(parsed.key_string("artDir"), parsed.key_string("art"));
                show.place = song_popup_place_from(parsed.key_string("place"));
                if (show.place != SongPopupPlace::Off) {
                    song_popup_request(g_model, show);
                }
            }
        }
    }
    show_model();
}

void song_popup_stop() {
    g_art.reset();
    if (g_window != nullptr) {
        if (g_timer != 0) {
            KillTimer(g_window, g_timer);
            g_timer = 0;
        }
        DestroyWindow(g_window);
        g_window = nullptr;
    }
    if (g_gdi_started) {
        Gdiplus::GdiplusShutdown(g_gdi_token);
        g_gdi_started = false;
    }
}

}  // namespace doomnet
