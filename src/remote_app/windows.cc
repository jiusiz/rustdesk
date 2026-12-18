#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <imm.h>
#include <d2d1.h>
#include <shellapi.h>
#include <propsys.h>
#include <propkey.h>
#include "../../flutter/windows/runner/resource.h"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {
constexpr wchar_t kClass[] = L"RustDesk.RemoteApp.1";
constexpr int kOpen = 8, kClose = 9, kDismiss = 10, kRefresh = 11, kLaunch = 12;
constexpr UINT kShowApps = 0x1010, kSwap = 0x1020, kControl = 0x1030, kTranslate = 0x1040;
constexpr int kHorizontal = 13, kResize = 14, kText = 15;

struct Input {
    uint32_t stream, surface;
    int kind;
    uint32_t x, y;
    int code;
    uint32_t modifiers;
};

struct QueuedInput : Input {
    std::wstring text;
};

struct Surface {
    uint32_t stream = 0, id = 0;
    HWND hwnd = nullptr;
    HICON icon = nullptr;
    int width = 0, height = 0;
    RECT bounds = {};
    int pointsW = 0, pointsH = 0, wheel = 0, horizontal = 0;
    bool adjusting = false, maximized = false, sizing = false, userResized = false;
    bool holding = false;
    bool translated[256]{};
    wchar_t high = 0;
    std::vector<uint32_t> overlay;
    ID2D1HwndRenderTarget *target = nullptr;
    ID2D1Bitmap *bitmap = nullptr;
    void resetTarget() {
        if (bitmap) { bitmap->Release(); bitmap = nullptr; }
        if (target) { target->Release(); target = nullptr; }
    }
    ~Surface() {
        resetTarget();
        if (hwnd) DestroyWindow(hwnd);
        if (icon) DestroyIcon(icon);
    }
    SIZE contentSize() const {
        // At 1x the Mac pads odd dimensions for video. Retina pixels and
        // resolution-limited frames need their actual decoded dimensions.
        if (!id && width == pointsW + pointsW % 2 && height == pointsH + pointsH % 2)
            return {pointsW, pointsH};
        return {width, height};
    }
    RECT viewport() const {
        RECT r{};
        GetClientRect(hwnd, &r);
        if (id || !width || !height || !r.right || !r.bottom) return r;
        auto size = contentSize();
        int w = std::min<int>(r.right, MulDiv(r.bottom, size.cx, size.cy));
        int h = std::min<int>(r.bottom, MulDiv(r.right, size.cy, size.cx));
        int x = (r.right - w) / 2, y = (r.bottom - h) / 2;
        return {x, y, x + w, y + h};
    }
};

using Key = std::pair<uint32_t, uint32_t>;
struct Choice {
    std::wstring name, title, detail;
    int side = 0;
    uint32_t window = 0;
    uint64_t token = 0;
    std::vector<uint8_t> icon;
};

struct WindowChoice {
    std::wstring title;
    uint64_t launchToken = 0;
};

struct Desktop {
    ID2D1Factory *factory = nullptr;
    HWND picker = nullptr, search = nullptr;
    WNDPROC editProc = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr, smallFont = nullptr, heading = nullptr, searchFont = nullptr, symbol = nullptr;
    std::vector<size_t> filtered;
    std::wstring notice, searchLabel;
    int selected = 0, hover = -1;
    bool standalone = false;
    bool comInitialized = false;
    int dip(int value) const { return MulDiv(value, dpi, 96); }
    std::vector<Choice> choices;
    std::wstring windowLabel, runningLabel, installedLabel;
    std::map<Key, std::unique_ptr<Surface>> views;
    std::deque<QueuedInput> events;
    std::wstring text, swapLabel, controlLabel, translateLabel;
    bool nativeKeys = false, swap = false, control = false, translate = false;
    std::map<uint32_t, WindowChoice> names;
    bool overflow = false;
    void enqueue(Input e, std::wstring text = {}) {
        if (e.kind == 2 && !events.empty()) {
            auto &last = events.back();
            if (last.kind == 2 && last.stream == e.stream && last.surface == e.surface) {
                static_cast<Input &>(last) = e;
                return;
            }
        }
        if (events.size() >= 256) overflow = true;
        else events.push_back({e, std::move(text)});
    }
};

thread_local Desktop desk;

// A projection has no local shortcut to relaunch. Give each top-level window
// its own taskbar button without changing the Flutter process's AppUserModelID.
void taskbarIdentity(HWND hwnd, const wchar_t *id) {
    IPropertyStore *store = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store)))) return;
    PROPVARIANT pin{}, app{};
    if (id) {
        pin.vt = VT_BOOL;
        pin.boolVal = VARIANT_TRUE;
        app.vt = VT_LPWSTR;
        app.pwszVal = const_cast<wchar_t *>(id);
    }
    store->SetValue(PKEY_AppUserModel_PreventPinning, pin);
    store->SetValue(PKEY_AppUserModel_ID, app);
    store->Release();
}

HICON windowIcon(const Choice &choice) {
    int side = choice.side;
    if (!side) return nullptr;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = side;
    info.bmiHeader.biHeight = -side;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void *pixels = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!color) return nullptr;
    std::copy(choice.icon.begin(), choice.icon.end(), static_cast<uint8_t *>(pixels));
    // The 32-bit BGRA bitmap already contains the alpha channel.
    uint8_t mask[48 * 48 / 8]{};
    ICONINFO icon{};
    icon.fIcon = TRUE;
    icon.hbmColor = color;
    icon.hbmMask = CreateBitmap(side, side, 1, 1, mask);
    HICON result = icon.hbmMask ? CreateIconIndirect(&icon) : nullptr;
    if (icon.hbmMask) DeleteObject(icon.hbmMask);
    DeleteObject(color);
    return result;
}

RECT popup_rect(const Surface &view) {
    auto &root = *desk.views.at({view.stream, 0});
    RECT r = root.viewport();
    int w = r.right - r.left, h = r.bottom - r.top;
    POINT pt{r.left, r.top};
    ClientToScreen(root.hwnd, &pt);
    return {pt.x + MulDiv(view.bounds.left, w, 1000), pt.y + MulDiv(view.bounds.top, h, 1000),
            std::clamp(MulDiv(view.bounds.right, w, 1000), 1, 8192),
            std::clamp(MulDiv(view.bounds.bottom, h, 1000), 1, 8192)};
}

bool paint(Surface &view) {
    if (!view.target || !view.bitmap) return false;
    auto r = view.viewport();
    auto size = view.contentSize();
    view.target->BeginDraw();
    view.target->Clear(D2D1::ColorF(D2D1::ColorF::Black));
    view.target->DrawBitmap(view.bitmap, D2D1::RectF((float)r.left, (float)r.top,
        (float)r.right, (float)r.bottom), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
        D2D1::RectF(0, 0, (float)size.cx, (float)size.cy));
    auto result = view.target->EndDraw();
    if (result == D2DERR_RECREATE_TARGET) {
        view.resetTarget();
        return true;
    }
    return SUCCEEDED(result);
}

uint32_t modifiers() {
    uint32_t flags = 0;
    int bit = 1;
    for (int key : {VK_SHIFT, VK_LCONTROL, VK_LMENU, VK_LWIN, VK_RCONTROL, VK_RMENU, VK_RWIN}) {
        if (GetKeyState(key) < 0) flags |= bit;
        bit <<= 1;
    }
    return flags;
}

struct Grid {
    RECT client{};
    int top = desk.dip(70), bottom, columns, width, height = desk.dip(106), header = desk.dip(32);
    int windows = 0, count = (int)desk.filtered.size(), split, extent, offset;
    Grid() {
        GetClientRect(desk.picker, &client);
        bottom = std::max<int>(top, client.bottom - desk.dip(38));
        int available = std::max<int>(1, client.right - desk.dip(32));
        columns = std::max(1, available / desk.dip(116));
        width = available / columns;
        while (windows < count && desk.choices[desk.filtered[windows]].window) ++windows;
        auto group = [&](int n) { return n ? header + ((n + columns - 1) / columns) * height : 0; };
        split = group(windows);
        extent = split + group(count - windows);
        offset = GetScrollPos(desk.picker, SB_VERT);
    }
    RECT tile(int i) const {
        int local = i < windows ? i : i - windows;
        int x = desk.dip(16) + local % columns * width;
        int y = top - offset + (i < windows ? 0 : split) + header + local / columns * height;
        return {x, y, x + width, y + height};
    }
    RECT refresh() const {
        return {client.right - desk.dip(60), desk.dip(14), client.right - desk.dip(16), desk.dip(58)};
    }
    int hit(POINT pt) const {
        RECT button = refresh();
        if (PtInRect(&button, pt)) return -2;
        if (pt.y >= top && pt.y < bottom) {
            for (int i = 0; i < count; ++i) {
                RECT r = tile(i);
                if (PtInRect(&r, pt)) return i;
            }
        }
        return -1;
    }
    void scroll(int pos) const {
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0,
                        std::max(0, extent - 1), (UINT)(bottom - top), std::max(0, pos)};
        SetScrollInfo(desk.picker, SB_VERT, &info, TRUE);
        InvalidateRect(desk.picker, nullptr, FALSE);
    }
    void select(int i) const {
        if (!count) return;
        desk.selected = std::clamp(i, 0, count - 1);
        RECT r = tile(desk.selected);
        if (desk.selected == 0) scroll(0);
        else if (r.top < top) scroll(offset + r.top - top);
        else if (r.bottom > bottom) scroll(offset + r.bottom - bottom);
        else InvalidateRect(desk.picker, nullptr, FALSE);
    }
    int vertical(int direction) const {
        int i = desk.selected, next = i + direction * columns;
        if (i < windows && direction > 0 && next >= windows && windows < count)
            return windows + i % columns;
        if (i >= windows && direction < 0 && next < windows && windows)
            return std::min(windows - 1, (windows - 1) / columns * columns + (i - windows) % columns);
        return next;
    }
};

void filterChoices() {
    wchar_t query[257]{};
    GetWindowText(desk.search, query, 257);
    auto matches = [&](const std::wstring &value) {
        return !value.empty() && FindNLSStringEx(LOCALE_NAME_USER_DEFAULT, FIND_FROMSTART | NORM_IGNORECASE,
            value.c_str(), -1, query, -1, nullptr, nullptr, nullptr, 0) >= 0;
    };
    desk.filtered.clear();
    for (size_t i = 0; i < desk.choices.size(); ++i) {
        const auto &c = desk.choices[i];
        if (!*query || matches(c.name) || matches(c.title)) desk.filtered.push_back(i);
    }
    desk.selected = 0;
    desk.hover = -1;
    Grid().scroll(0);
}

void choose() {
    if ((size_t)desk.selected >= desk.filtered.size()) return;
    const auto &c = desk.choices[desk.filtered[desk.selected]];
    if (c.token)
        desk.enqueue({0, 0, kLaunch, (uint32_t)c.token, (uint32_t)(c.token >> 32)});
    else
        desk.enqueue({0, 0, kOpen, c.window});
}

void roundBox(HDC dc, RECT r, COLORREF color, int radius) {
    auto brush = SelectObject(dc, GetStockObject(DC_BRUSH));
    auto pen = SelectObject(dc, GetStockObject(NULL_PEN));
    SetDCBrushColor(dc, color);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, desk.dip(radius * 2), desk.dip(radius * 2));
    SelectObject(dc, pen);
    SelectObject(dc, brush);
}

void drawChoice(HDC dc, RECT r, const Choice &c, bool selected, bool hover) {
    int x = (r.left + r.right) / 2, y = r.top + desk.dip(9);
    int side = desk.dip(48);
    COLORREF bg = selected ? RGB(220, 235, 255) : hover ? RGB(234, 238, 245) : RGB(248, 249, 252);
    InflateRect(&r, -desk.dip(3), -desk.dip(3));
    if (selected || hover) roundBox(dc, r, bg, 13);
    if (c.side) {
        uint8_t pixels[48 * 48 * 4];
        for (size_t i = 0; i < c.icon.size(); i += 4) {
            int a = 255 - c.icon[i + 3];
            pixels[i] = c.icon[i] + GetBValue(bg) * a / 255;
            pixels[i + 1] = c.icon[i + 1] + GetGValue(bg) * a / 255;
            pixels[i + 2] = c.icon[i + 2] + GetRValue(bg) * a / 255;
            pixels[i + 3] = 255;
        }
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = c.side;
        bitmap.bmiHeader.biHeight = -c.side;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(dc, x - side / 2, y, side, side, 0, 0, c.side, c.side,
                      pixels, &bitmap, DIB_RGB_COLORS, SRCCOPY);
    } else {
        RECT icon{x - side / 2, y, x - side / 2 + side, y + side};
        roundBox(dc, icon, RGB(82, 112, 171), 12);
        SelectObject(dc, desk.searchFont);
        SetTextColor(dc, RGB(255,255,255));
        DrawText(dc, c.name.c_str(), 1, &icon, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
    UINT style = DT_SINGLELINE | DT_CENTER | DT_NOPREFIX | DT_END_ELLIPSIS;
    SelectObject(dc, desk.font);
    SetTextColor(dc, selected ? RGB(17, 69, 143) : RGB(31, 38, 53));
    r.top = y + side + desk.dip(6);
    DrawText(dc, c.name.c_str(), -1, &r, style);
    if (!c.detail.empty()) {
        r.top += desk.dip(18);
        SelectObject(dc, desk.smallFont);
        SetTextColor(dc, RGB(87, 101, 123));
        DrawText(dc, c.detail.c_str(), -1, &r, style);
    }
}

void paintPicker() {
    Grid g;
    PAINTSTRUCT ps{};
    auto target = BeginPaint(desk.picker, &ps);
    auto dc = CreateCompatibleDC(target);
    auto bitmap = CreateCompatibleBitmap(target, g.client.right, g.client.bottom);
    if (dc && bitmap) {
        auto old = SelectObject(dc, bitmap);
        SetBkMode(dc, TRANSPARENT);
        SetDCBrushColor(dc, RGB(248,249,252));
        FillRect(dc, &g.client, (HBRUSH)GetStockObject(DC_BRUSH));
        RECT box{desk.dip(16),desk.dip(14),g.client.right - desk.dip(68),desk.dip(58)};
        roundBox(dc, box, GetFocus() == desk.search ? RGB(105,161,234) : RGB(206,214,225), 12);
        InflateRect(&box, -desk.dip(1), -desk.dip(1));
        roundBox(dc, box, RGB(255,255,255), 11);
        auto button = g.refresh();
        roundBox(dc, button, desk.hover == -2 ? RGB(215,230,250) : RGB(232,238,247), 12);
        SetTextColor(dc, RGB(51,91,156));
        SelectObject(dc, desk.symbol);
        DrawText(dc, L"\uE72C", 1, &button, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        box.right = box.left + desk.dip(40);
        DrawText(dc, L"\uE721", 1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        int saved = SaveDC(dc);
        IntersectClipRect(dc, 0, g.top, g.client.right, g.bottom);
        auto section = [&](int y, const std::wstring &name, int n) {
            if (!n) return;
            RECT r{desk.dip(22),g.top + y - g.offset,g.client.right - desk.dip(22),g.top + y - g.offset + g.header};
            SelectObject(dc, desk.heading);
            SetTextColor(dc, RGB(68,80,105));
            std::wstring label = name + L"   " + std::to_wstring(n);
            DrawText(dc, label.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        };
        section(0, desk.windowLabel, g.windows);
        section(g.split, desk.installedLabel, g.count - g.windows);
        if (!g.count && GetWindowTextLength(desk.search)) {
            RECT r{0,g.top,g.client.right,g.bottom};
            SelectObject(dc, desk.font);
            SetTextColor(dc, RGB(86,100,120));
            auto empty = desk.searchLabel + L"   ·   0";
            DrawText(dc, empty.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
        }
        for (int i = 0; i < g.count; ++i) {
            RECT r = g.tile(i);
            if (r.top >= g.bottom) break;
            if (r.bottom > g.top)
                drawChoice(dc, r, desk.choices[desk.filtered[i]], i == desk.selected, i == desk.hover);
        }
        if (saved) RestoreDC(dc, saved);
        RECT footer{0,g.bottom,g.client.right,g.client.bottom};
        SetDCBrushColor(dc, RGB(238,242,248));
        FillRect(dc, &footer, (HBRUSH)GetStockObject(DC_BRUSH));
        InflateRect(&footer, -desk.dip(20), 0);
        SetTextColor(dc, RGB(77,93,116));
        SelectObject(dc, desk.font);
        const auto &hint = desk.hover < 0 || desk.hover >= g.count ? desk.notice
            : g.windows > desk.hover ? desk.choices[desk.filtered[desk.hover]].title
                                     : desk.choices[desk.filtered[desk.hover]].name;
        DrawText(dc, hint.c_str(), -1, &footer, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        BitBlt(target, 0, 0, g.client.right, g.client.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (dc) DeleteDC(dc);
    EndPaint(desk.picker, &ps);
}

UINT windowDpi(HWND hwnd) {
    using GetDpi = UINT(WINAPI *)(HWND);
    static auto getDpi = reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandle(L"user32"), "GetDpiForWindow"));
    return getDpi ? std::max(96u, getDpi(hwnd)) : 96;
}

void scalePicker(UINT dpi) {
    desk.dpi = dpi;
    auto replace = [&](HFONT &font, int size, int weight, const wchar_t *face) {
        auto next = CreateFont(-desk.dip(size), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
        if (!next) return;
        if (&font == &desk.searchFont) SendMessage(desk.search, WM_SETFONT, (WPARAM)next, TRUE);
        if (font) DeleteObject(font);
        font = next;
    };
    replace(desk.font, 13, FW_MEDIUM, L"Segoe UI");
    replace(desk.smallFont, 12, FW_NORMAL, L"Segoe UI");
    replace(desk.heading, 14, FW_SEMIBOLD, L"Segoe UI");
    replace(desk.searchFont, 17, FW_NORMAL, L"Segoe UI");
    replace(desk.symbol, 18, FW_NORMAL, L"Segoe MDL2 Assets");
}

void requestSize(Surface &v) {
    if (v.id || !v.pointsW || v.adjusting || IsIconic(v.hwnd)) return;
    RECT r{};
    GetClientRect(v.hwnd, &r);
    auto dpi = windowDpi(v.hwnd);
    int w = MulDiv(r.right, 96, dpi), h = MulDiv(r.bottom, 96, dpi);
    if (w < 60 || h < 40 || (w == v.pointsW && h == v.pointsH)) return;
    desk.enqueue({v.stream, 0, kResize, (uint32_t)w, (uint32_t)h});
}

void applySize(Surface &v) {
    if (!v.pointsW || v.sizing || IsZoomed(v.hwnd) || IsIconic(v.hwnd)) return;
    RECT frame{}, client{};
    GetWindowRect(v.hwnd, &frame);
    GetClientRect(v.hwnd, &client);
    auto dpi = windowDpi(v.hwnd);
    // Mac points correspond to Windows DIPs. Measure the actual non-client area at this DPI.
    int width = MulDiv(v.pointsW, dpi, 96) + frame.right - frame.left - client.right;
    int height = MulDiv(v.pointsH, dpi, 96) + frame.bottom - frame.top - client.bottom;
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfo(MonitorFromWindow(v.hwnd, MONITOR_DEFAULTTONEAREST), &info)) return;
    auto &r = info.rcWork;
    width = std::min<int>(width, r.right - r.left);
    height = std::min<int>(height, r.bottom - r.top);
    v.adjusting = true;
    SetWindowPos(v.hwnd, nullptr, std::clamp(frame.left, r.left, r.right - width),
                 std::clamp(frame.top, r.top, r.bottom - height), width, height,
                 SWP_NOACTIVATE | SWP_NOZORDER);
    v.adjusting = false;
}

void optionChecks(HWND hwnd) {
    auto menu = GetSystemMenu(hwnd, FALSE);
    CheckMenuItem(menu, kSwap, MF_BYCOMMAND | (desk.swap ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu, kControl, MF_BYCOMMAND | (desk.control ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu, kTranslate, MF_BYCOMMAND | (desk.translate ? MF_CHECKED : MF_UNCHECKED));
}

bool printable(WPARAM key) {
    return key == VK_SPACE || key == VK_PROCESSKEY || key == VK_PACKET ||
        (key >= VK_NUMPAD0 && key <= VK_DIVIDE) ||
        (key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z') ||
        (key >= VK_OEM_1 && key <= VK_OEM_3) || (key >= VK_OEM_4 && key <= VK_OEM_8) || key == VK_OEM_102;
}

bool layered(Surface &view, const void *pixels);

// Older edit controls do not implement EM_SETCUEBANNER.
LRESULT CALLBACK searchWithHint(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto result = CallWindowProc(desk.editProc, hwnd, msg, wp, lp);
    if (msg == WM_PAINT && !GetWindowTextLength(hwnd)) {
        RECT r{};
        GetClientRect(hwnd, &r);
        auto dc = GetDC(hwnd);
        if (dc) {
            auto font = SelectObject(dc, desk.searchFont);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(111,124,145));
            DrawText(dc, desk.searchLabel.c_str(), -1, &r, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, font);
            ReleaseDC(hwnd, dc);
        }
    }
    return result;
}

LRESULT pickerMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!desk.search) return DefWindowProc(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            desk.enqueue({0, 0, desk.standalone ? kClose : kDismiss});
            return 0;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO *>(lp)->ptMinTrackSize = {desk.dip(350), desk.dip(310)};
            return 0;
        case WM_DPICHANGED: {
            scalePicker(HIWORD(wp));
            auto r = reinterpret_cast<RECT *>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                MoveWindow(desk.search, desk.dip(58), desk.dip(24),
                           std::max(1, LOWORD(lp) - desk.dip(140)), desk.dip(25), TRUE);
                Grid grid;
                grid.scroll(grid.offset);
            }
            return 0;
        case WM_COMMAND:
            if ((HWND)lp == desk.search && HIWORD(wp) == EN_CHANGE) filterChoices();
            if (HIWORD(wp) == EN_KILLFOCUS || HIWORD(wp) == EN_SETFOCUS) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CTLCOLOREDIT:
            SetBkColor((HDC)wp, RGB(255,255,255));
            SetTextColor((HDC)wp, RGB(25,35,54));
            return (LRESULT)GetStockObject(WHITE_BRUSH);
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paintPicker(); return 0;
        case WM_MOUSEWHEEL: {
            Grid grid;
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            grid.scroll(grid.offset - delta * grid.height / WHEEL_DELTA);
            desk.hover = -1;
            return 0;
        }
        case WM_VSCROLL: {
            SCROLLINFO si{sizeof(si), SIF_ALL};
            GetScrollInfo(hwnd, SB_VERT, &si);
            switch (LOWORD(wp)) {
                case SB_LINEUP: si.nPos -= desk.dip(32); break;
                case SB_LINEDOWN: si.nPos += desk.dip(32); break;
                case SB_PAGEUP: si.nPos -= (int)si.nPage; break;
                case SB_PAGEDOWN: si.nPos += (int)si.nPage; break;
                case SB_THUMBTRACK: case SB_THUMBPOSITION: si.nPos = si.nTrackPos; break;
                case SB_TOP: si.nPos = 0; break;
                case SB_BOTTOM: si.nPos = si.nMax; break;
                default: return 0;
            }
            Grid().scroll(si.nPos);
            return 0;
        }
        case WM_MOUSELEAVE:
            desk.hover = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            Grid grid;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int i = grid.hit(pt);
            if (msg == WM_MOUSEMOVE) {
                if (desk.hover != i) {
                    desk.hover = i;
                    TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&track);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                if (i == -2) SetCursor(LoadCursor(nullptr, IDC_HAND));
            } else if (i == -2) {
                desk.enqueue({0, 0, kRefresh});
            } else if (i >= 0) {
                SetFocus(hwnd);
                grid.select(i);
                if (msg == WM_LBUTTONDBLCLK) choose();
            } else if (pt.y < grid.top) SetFocus(desk.search);
            return 0;
        }
        case WM_CHAR:
            if (wp >= 32) {
                SetFocus(desk.search);
                SendMessage(desk.search, msg, wp, lp);
            }
            return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

bool pickerKey(const MSG &msg) {
    bool editing = msg.hwnd == desk.search;
    if (editing) {
        HIMC imc = ImmGetContext(desk.search);
        if (imc) {
            LONG length = ImmGetCompositionStringW(imc, GCS_COMPSTR, nullptr, 0);
            ImmReleaseContext(desk.search, imc);
            if (length > 0) return false;
        }
    }
    Grid g;
    switch (msg.wParam) {
        case VK_TAB: SetFocus(editing ? desk.picker : desk.search); break;
        case VK_RETURN: choose(); break;
        case VK_ESCAPE:
            SetWindowText(desk.search, L"");
            SetFocus(desk.search);
            desk.enqueue({0, 0, kDismiss});
            break;
        case VK_F5: desk.enqueue({0, 0, kRefresh}); break;
        case VK_UP: case VK_DOWN:
            if (editing) SetFocus(desk.picker);
            else if (msg.wParam == VK_UP && desk.selected < g.columns &&
                     (desk.selected < g.windows || !g.windows)) SetFocus(desk.search);
            else g.select(g.vertical(msg.wParam == VK_DOWN ? 1 : -1));
            break;
        default:
            if (editing) return false;
            switch (msg.wParam) {
                case VK_LEFT: g.select(desk.selected - 1); break;
                case VK_RIGHT: g.select(desk.selected + 1); break;
                case VK_HOME: g.select(0); break;
                case VK_END: g.select(g.count - 1); break;
                case VK_PRIOR: case VK_NEXT:
                    g.select(desk.selected + (msg.wParam == VK_NEXT ? 1 : -1) *
                        g.columns * std::max(1, (g.bottom - g.top) / g.height));
                    break;
                default: return false;
            }
    }
    return true;
}

LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto view = static_cast<Surface *>(reinterpret_cast<CREATESTRUCT *>(lp)->lpCreateParams);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        if (view) view->hwnd = hwnd;
    }
    auto view = reinterpret_cast<Surface *>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    if (msg == WM_DESTROY && (hwnd == desk.picker || (view && !view->id)))
        taskbarIdentity(hwnd, nullptr);
    if (!view) return hwnd == desk.picker ? pickerMessage(hwnd, msg, wp, lp)
                                          : DefWindowProc(hwnd, msg, wp, lp);
    Input e{view->stream, view->id};
    switch (msg) {
        case WM_SYSCOMMAND:
            if ((wp & 0xfff0) == kSwap || (wp & 0xfff0) == kControl || (wp & 0xfff0) == kTranslate) {
                e.kind = (wp & 0xfff0) == kSwap ? 16 : (wp & 0xfff0) == kControl ? 17 : 18;
                desk.enqueue(e);
                return 0;
            }
            if ((wp & 0xfff0) == kShowApps) {
                desk.enqueue({0, 0, kRefresh});
                return 0;
            }
            break;
        case WM_NCDESTROY:
            view->hwnd = nullptr;
            SetWindowLongPtr(hwnd, GWLP_USERDATA, 0);
            break;
        case WM_CLOSE:
            e.kind = kClose;
            desk.enqueue(e);
            return 0;
        case WM_MOUSEACTIVATE:
            if (view->id) return MA_NOACTIVATE;
            break;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            if (msg == WM_KILLFOCUS) {
                view->high = 0;
                std::fill_n(view->translated, 256, false);
            }
            e.kind = msg == WM_SETFOCUS ? 0 : 1;
            desk.enqueue(e);
            return 0;
        case WM_ENTERSIZEMOVE:
            view->sizing = true;
            view->userResized = false;
            return 0;
        case WM_SIZING:
            view->userResized = true;
            break;
        case WM_EXITSIZEMOVE:
            view->sizing = false;
            if (view->userResized) requestSize(*view);
            return 0;
        case WM_DPICHANGED: {
            if (view->id) break;
            view->adjusting = true;
            auto r = reinterpret_cast<RECT *>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            view->adjusting = false;
            return 0;
        }
        case WM_SIZE:
        case WM_MOVE:
            if (!view->id && msg == WM_SIZE && wp != SIZE_MINIMIZED) {
                bool maximized = wp == SIZE_MAXIMIZED;
                if (maximized != view->maximized) {
                    view->maximized = maximized;
                    requestSize(*view);
                }
            }
            if (!view->id && view->target) {
                if (msg == WM_SIZE && LOWORD(lp) && HIWORD(lp)) {
                    if (FAILED(view->target->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)))))
                        view->resetTarget();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                for (auto &entry : desk.views) {
                    auto &child = *entry.second;
                    if (child.stream != view->stream || !child.id) continue;
                    auto r = popup_rect(child);
                    if (msg == WM_SIZE && !child.overlay.empty())
                        layered(child, child.overlay.data());
                    else
                        SetWindowPos(child.hwnd, nullptr, r.left, r.top, r.right, r.bottom,
                                     SWP_NOACTIVATE | SWP_NOZORDER);
                }
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            if (!view->id) paint(*view);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_IME_COMPOSITION:
            if (desk.translate && view->pointsW && (lp & GCS_RESULTSTR)) {
                HIMC imc = ImmGetContext(hwnd);
                if (!imc) break;
                wchar_t buf[256];
                LONG n = ImmGetCompositionStringW(imc, GCS_RESULTSTR, buf, sizeof(buf));
                ImmReleaseContext(hwnd, imc);
                if (n > 0 && (size_t)n <= sizeof(buf)) {
                    e.kind = kText;
                    desk.enqueue(e, std::wstring(buf, n / sizeof(wchar_t)));
                }
                return 0;
            }
            break;
        case WM_CHAR:
            if (desk.translate && view->pointsW && wp >= 32 && wp != 127 && !(modifiers() & ~1u)) {
                if (wp >= 0xd800 && wp <= 0xdbff) {
                    view->high = (wchar_t)wp;
                    return 0;
                }
                std::wstring text;
                if (view->high && wp >= 0xdc00 && wp <= 0xdfff) text += view->high;
                view->high = 0;
                text += (wchar_t)wp;
                e.kind = kText;
                desk.enqueue(e, std::move(text));
            }
            return 0;
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_KEYDOWN:
        case WM_KEYUP:
            if (wp == VK_F4 && (lp & (1 << 29))) break;
            e.kind = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN ? 6 : 7;
            if (wp < 256) {
                if (e.kind == 6 && !(lp & (1u << 30)))
                    view->translated[wp] = view->pointsW && desk.translate && printable(wp) && !(modifiers() & ~1u);
                if (view->translated[wp]) {
                    if (e.kind == 7) view->translated[wp] = false;
                    return 0;
                }
            }
            e.code = ((lp >> 16) & 255) | ((lp & (1 << 24)) ? 0xE000 : 0);
            // WM_KEYDOWN reports 0x45 for both Pause and Num Lock. Preserve the full Pause make code.
            if (desk.nativeKeys && wp == VK_PAUSE) e.code = 0xE11D45;
            e.modifiers = modifiers();
            desk.enqueue(e);
            return 0;
        case WM_CAPTURECHANGED:
            if (view->holding) {
                view->holding = false;
                desk.enqueue({view->stream, 0, 1});
                HWND owner = view->id ? GetWindow(hwnd, GW_OWNER) : hwnd;
                if (owner && GetFocus() == owner) desk.enqueue({view->stream, 0, 0});
            }
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP:
        case WM_MOUSEHWHEEL:
        case WM_MOUSEWHEEL: {
            if (!view->id && !view->bitmap && !view->holding) return 0;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT r = view->viewport();
            if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) ScreenToClient(hwnd, &pt);
            if (!PtInRect(&r, pt) && GetCapture() != hwnd) return 0;
            auto normalize = [](LONG v, LONG start, LONG end) {
                return MulDiv(std::clamp(v - start, 0L, std::max(0L, end - start - 1)),
                              65535, std::max(1L, end - start - 1));
            };
            e.x = normalize(pt.x, r.left, r.right);
            e.y = normalize(pt.y, r.top, r.bottom);
            e.modifiers = modifiers();
            if (msg == WM_MOUSEMOVE) e.kind = 2;
            else if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                int &delta = msg == WM_MOUSEWHEEL ? view->wheel : view->horizontal;
                delta += GET_WHEEL_DELTA_WPARAM(wp);
                e.kind = msg == WM_MOUSEWHEEL ? 5 : kHorizontal;
                e.code = delta / 40;
                delta %= 40;
                if (!e.code) return 0;
            } else {
                bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN;
                view->holding = down;
                if (down) SetCapture(hwnd);
                else ReleaseCapture();
                e.kind = down ? 3 : 4;
                e.code = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 1 :
                    (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 2 : 3;
            }
            desk.enqueue(e);
            return 0;
        }
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

bool layered(Surface &view, const void *pixels) {
    auto r = popup_rect(view);
    if ((int64_t)r.right * r.bottom > 9437184) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = r.right;
    info.bmiHeader.biHeight = -r.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    void *bits = nullptr;
    HBITMAP image = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!image) { DeleteDC(dc); return false; }
    auto previous = SelectObject(dc, image);
    auto dest = static_cast<uint32_t *>(bits);
    auto src = static_cast<const uint32_t *>(pixels);
    for (int y = 0; y < r.bottom; ++y) {
        int row = y * view.height / r.bottom * view.width;
        for (int x = 0; x < r.right; ++x)
            *dest++ = src[row + x * view.width / r.right];
    }
    POINT origin{}, pos{r.left, r.top};
    SIZE size{r.right, r.bottom};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    BOOL ok = UpdateLayeredWindow(view.hwnd, nullptr, &pos, &size, dc, &origin, 0, &blend, ULW_ALPHA);
    SelectObject(dc, previous);
    DeleteObject(image);
    DeleteDC(dc);
    if (ok) ShowWindow(view.hwnd, SW_SHOWNOACTIVATE);
    return ok;
}
} // namespace

extern "C" void ra_win_options(bool nativeKeys, bool swap, bool control, bool translate, const wchar_t *swapLabel,
                                const wchar_t *controlLabel, const wchar_t *translateLabel) {
    desk.nativeKeys = nativeKeys;
    desk.swap = swap;
    desk.control = control;
    desk.translate = translate;
    desk.swapLabel = swapLabel;
    desk.controlLabel = controlLabel;
    desk.translateLabel = translateLabel;
    for (auto &entry : desk.views) if (!entry.second->id) optionChecks(entry.second->hwnd);
}

extern "C" size_t ra_win_text(wchar_t *out, size_t capacity) {
    if (desk.text.size() > capacity) return 0;
    std::copy(desk.text.begin(), desk.text.end(), out);
    return desk.text.size();
}

extern "C" void ra_win_geometry(uint32_t stream, uint32_t width, uint32_t height, const wchar_t *title) {
    auto it = desk.views.find({stream, 0});
    if (it == desk.views.end()) return;
    auto &view = *it->second;
    if (*title) SetWindowText(view.hwnd, title);
    if (view.pointsW == (int)width && view.pointsH == (int)height) return;
    view.pointsW = width;
    view.pointsH = height;
    applySize(view);
}

extern "C" bool ra_win_begin(const wchar_t *search, const wchar_t *window,
                             const wchar_t *running, const wchar_t *installed, bool standalone) {
    // Only this native window thread changes its DPI context. Flutter owns the process default.
    using SetContext = DPI_AWARENESS_CONTEXT (WINAPI *)(DPI_AWARENESS_CONTEXT);
    auto setContext = reinterpret_cast<SetContext>(
        GetProcAddress(GetModuleHandle(L"user32"), "SetThreadDpiAwarenessContext"));
    if (setContext) setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    desk.comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    desk.standalone = standalone;
    desk.searchLabel = search;
    desk.windowLabel = window;
    desk.runningLabel = running;
    desk.installedLabel = installed;
    WNDCLASS wc{};
    wc.lpfnWndProc = procedure;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hIcon = LoadIcon(wc.hInstance, MAKEINTRESOURCE(IDI_APP_ICON));
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    if (!RegisterClass(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    // Projection windows must keep receiving two separate mouse-down events.
    wc.style = CS_DBLCLKS;
    wc.lpszClassName = L"RustDesk.RemoteApp.Picker.1";
    if (!RegisterClass(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &desk.factory))) return false;
    desk.picker = CreateWindow(wc.lpszClassName, L"RemoteApp", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VSCROLL,
        CW_USEDEFAULT, CW_USEDEFAULT, 620, 360, nullptr, nullptr, wc.hInstance, nullptr);
    if (!desk.picker) return false;
    taskbarIdentity(desk.picker, L"RustDesk.RemoteApp.Picker");
    desk.search = CreateWindowEx(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE |
        ES_AUTOHSCROLL, 0, 0, 600, 30, desk.picker, nullptr, wc.hInstance, nullptr);
    if (!desk.search) return false;
    SendMessage(desk.search, EM_SETLIMITTEXT, 256, 0);
    if (!SendMessage(desk.search, EM_SETCUEBANNER, TRUE, (LPARAM)search)) {
        desk.editProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtr(desk.search, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(searchWithHint)));
    }
    scalePicker(windowDpi(desk.picker));
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfo(MonitorFromWindow(desk.picker, MONITOR_DEFAULTTONEAREST), &monitor)) {
        auto area = monitor.rcWork;
        int w = std::min<int>(desk.dip(790), area.right - area.left);
        int h = std::min<int>(desk.dip(640), area.bottom - area.top);
        SetWindowPos(desk.picker, nullptr, (area.left + area.right - w) / 2,
                     (area.top + area.bottom - h) / 2, w, h, SWP_NOACTIVATE | SWP_NOZORDER);
    }
    return true;
}

extern "C" void ra_win_notice(const wchar_t *title) {
    desk.notice = title;
    InvalidateRect(desk.picker, nullptr, FALSE);
}

extern "C" void ra_win_show() {
    ShowWindow(desk.picker, IsIconic(desk.picker) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(desk.picker);
    SetFocus(desk.search);
}

extern "C" void ra_win_catalog(const wchar_t *title) {
    desk.names.clear();
    desk.choices.clear();
    desk.filtered.clear();
    SetWindowText(desk.search, L"");
    ra_win_notice(title);
    ra_win_show();
}

extern "C" void ra_win_auto(uint32_t id, const wchar_t *title, uint64_t token) {
    desk.names[id] = {title, token};
    desk.enqueue({0, 0, kOpen, id});
}

extern "C" void ra_win_choice(uint32_t id, uint64_t token, const wchar_t *name, const wchar_t *title,
                              const uint8_t *icon, uint32_t side, bool running) {
    Choice choice;
    choice.name = name;
    choice.title = title;
    choice.window = id;
    choice.token = token;
    if (id) {
        desk.names[id] = {*title ? title : name};
        auto prefix = choice.name + L" \u2014 ";
        choice.detail = choice.title.compare(0, prefix.size(), prefix) == 0 ?
            choice.title.substr(prefix.size()) : choice.title;
        if (choice.detail == choice.name) choice.detail.clear();
    } else if (running) choice.detail = desk.runningLabel;
    if (icon && (side == 24 || side == 48)) {
        choice.side = (int)side;
        choice.icon.assign(icon, icon + side * side * 4);
    }
    desk.choices.push_back(std::move(choice));
}

extern "C" void ra_win_fill() {
    filterChoices();
}

extern "C" void ra_win_activate(uint32_t stream) {
    auto root = desk.views.find({stream, 0});
    if (root == desk.views.end()) return;
    HWND hwnd = root->second->hwnd;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}

extern "C" bool ra_win_open(uint32_t stream, uint32_t id) {
    auto entry = desk.names.find(id);
    if (entry == desk.names.end()) return false;
    auto root = std::make_unique<Surface>();
    root->stream = stream;
    const auto &title = entry->second.title;
    if (!CreateWindow(kClass, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                      980, 680, nullptr, nullptr, GetModuleHandle(nullptr), root.get())) return false;
    auto hwnd = root->hwnd;
    auto appId = L"RustDesk.RemoteApp.Window." + std::to_wstring(reinterpret_cast<UINT_PTR>(hwnd));
    taskbarIdentity(hwnd, appId.c_str());
    auto token = entry->second.launchToken;
    for (const auto &choice : desk.choices) {
        if (token ? choice.token != token : choice.window != id) continue;
        root->icon = windowIcon(choice);
        if (root->icon) {
            SendMessage(hwnd, WM_SETICON, ICON_BIG, (LPARAM)root->icon);
            SendMessage(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)root->icon);
        }
        break;
    }
    if (auto menu = GetSystemMenu(hwnd, FALSE)) {
        AppendMenu(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenu(menu, MF_STRING, kShowApps, L"Remote apps...");
        if (!desk.nativeKeys) {
            AppendMenu(menu, MF_STRING, kSwap, desk.swapLabel.c_str());
            AppendMenu(menu, MF_STRING, kControl, desk.controlLabel.c_str());
        }
        AppendMenu(menu, MF_STRING, kTranslate, desk.translateLabel.c_str());
        optionChecks(hwnd);
    }
    desk.views.emplace(Key{stream, 0}, std::move(root));
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    return true;
}

extern "C" bool ra_win_draw(uint32_t stream, uint32_t surface, const void *pixels, int width,
                            int height, int left, int top, int dx, int dy) {
    if (!desk.views.count({stream, 0})) return false;
    auto &ptr = desk.views[{stream, surface}];
    if (!ptr) {
        ptr = std::make_unique<Surface>();
        ptr->id = surface;
        ptr->stream = stream;
        HWND owner = desk.views.at({stream, 0})->hwnd;
        if (!CreateWindowEx(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClass, L"",
                            WS_POPUP, 0, 0, 1, 1, owner, nullptr, GetModuleHandle(nullptr), ptr.get())) return false;
    }
    auto &v = *ptr;
    if (v.width != width || v.height != height) {
        if (v.bitmap) { v.bitmap->Release(); v.bitmap = nullptr; }
        v.width = width;
        v.height = height;
    }
    if (surface) {
        v.bounds = {left, top, dx, dy};
        auto src = static_cast<const uint32_t *>(pixels);
        v.overlay.assign(src, src + width * height);
        return layered(v, pixels);
    }
    if (!v.target) {
        RECT r{};
        GetClientRect(v.hwnd, &r);
        auto props = D2D1::RenderTargetProperties();
        props.dpiX = props.dpiY = 96;
        auto options = D2D1::HwndRenderTargetProperties(v.hwnd,
            D2D1::SizeU(std::max(1L, r.right), std::max(1L, r.bottom)), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
        if (FAILED(desk.factory->CreateHwndRenderTarget(props, options, &v.target))) return false;
    }
    auto format = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (!v.bitmap && FAILED(v.target->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, format, &v.bitmap)))
        return false;
    if (FAILED(v.bitmap->CopyFromMemory(nullptr, pixels, width * 4))) return false;
    return paint(v);
}

extern "C" void ra_win_close(uint32_t stream, uint32_t surface) {
    if (!surface) {
        for (auto it = desk.views.begin(); it != desk.views.end();) {
            if (it->first.first == stream && it->first.second) it = desk.views.erase(it);
            else ++it;
        }
    }
    desk.views.erase({stream, surface});
}

extern "C" bool ra_win_poll(Input *input) {
    MSG msg;
    for (int n = 0; n < 64 && PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE); ++n) {
        if (msg.hwnd == desk.search && msg.message == WM_MOUSEWHEEL) msg.hwnd = desk.picker;
        if ((msg.hwnd == desk.picker || msg.hwnd == desk.search) &&
            msg.message == WM_KEYDOWN && pickerKey(msg)) continue;
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    if (desk.overflow) {
        desk.overflow = false;
        *input = {0, 0, kClose};
        return true;
    }
    if (desk.events.empty()) return false;
    *input = desk.events.front();
    desk.text = std::move(desk.events.front().text);
    desk.events.pop_front();
    return true;
}

extern "C" void ra_win_end() {
    while (!desk.views.empty()) ra_win_close(desk.views.begin()->first.first, 0);
    if (desk.picker) DestroyWindow(desk.picker);
    for (auto font : {desk.font, desk.smallFont, desk.heading, desk.searchFont, desk.symbol})
        if (font) DeleteObject(font);
    if (desk.factory) desk.factory->Release();
    if (desk.comInitialized) CoUninitialize();
}
