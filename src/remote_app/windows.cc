#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <imm.h>
#include <d2d1.h>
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
    }
    RECT viewport() const {
        RECT r{};
        GetClientRect(hwnd, &r);
        if (id || !width || !height || !r.right || !r.bottom) return r;
        int w = std::min<int>(r.right, MulDiv(r.bottom, width, height));
        int h = std::min<int>(r.bottom, MulDiv(r.right, height, width));
        int x = (r.right - w) / 2, y = (r.bottom - h) / 2;
        return {x, y, x + w, y + h};
    }
};

using Key = std::pair<uint32_t, uint32_t>;
struct Choice {
    std::wstring name;
    uint32_t window = 0;
    uint64_t token = 0;
    bool running = false;
    std::vector<uint8_t> icon;
};

struct Desktop {
    ID2D1Factory *factory = nullptr;
    HWND picker = nullptr, list = nullptr, search = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr;
    int dip(int value) const { return MulDiv(value, dpi, 96); }
    std::vector<Choice> choices;
    std::wstring windowLabel, runningLabel, installedLabel;
    std::map<Key, std::unique_ptr<Surface>> views;
    std::deque<QueuedInput> events;
    std::wstring text, swapLabel, controlLabel, translateLabel;
    bool swap = false, control = false, translate = false;
    std::map<uint32_t, std::wstring> names;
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
    view.target->BeginDraw();
    view.target->Clear(D2D1::ColorF(D2D1::ColorF::Black));
    view.target->DrawBitmap(view.bitmap, D2D1::RectF((float)r.left, (float)r.top,
        (float)r.right, (float)r.bottom), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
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

void filterChoices() {
    wchar_t query[257]{};
    GetWindowText(desk.search, query, 257);
    SendMessage(desk.list, WM_SETREDRAW, FALSE, 0);
    ListBox_ResetContent(desk.list);
    for (size_t i = 0; i < desk.choices.size(); ++i) {
        auto &choice = desk.choices[i];
        if (*query && FindNLSStringEx(LOCALE_NAME_USER_DEFAULT, FIND_FROMSTART | NORM_IGNORECASE,
              choice.name.c_str(), -1, query, -1, nullptr, nullptr, nullptr, 0) < 0) continue;
        int row = ListBox_AddString(desk.list, choice.name.c_str());
        if (row >= 0) ListBox_SetItemData(desk.list, row, i);
    }
    ListBox_SetCurSel(desk.list, 0);
    SendMessage(desk.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(desk.list, nullptr, TRUE);
}

void choose() {
    int index = ListBox_GetCurSel(desk.list);
    if (index == LB_ERR) return;
    size_t i = ListBox_GetItemData(desk.list, index);
    if (i >= desk.choices.size()) return;
    auto &choice = desk.choices[i];
    if (choice.token)
        desk.enqueue({0, 0, kLaunch, (uint32_t)choice.token, (uint32_t)(choice.token >> 32)});
    else
        desk.enqueue({0, 0, kOpen, choice.window});
}

void drawChoice(const DRAWITEMSTRUCT &item) {
    if (item.itemID == (UINT)-1 || item.itemData >= desk.choices.size()) return;
    auto &choice = desk.choices[item.itemData];
    bool selected = item.itemState & ODS_SELECTED;
    int bg = selected ? COLOR_HIGHLIGHT : COLOR_WINDOW;
    RECT r = item.rcItem;
    HDC dc = item.hDC;
    FillRect(dc, &r, GetSysColorBrush(bg));
    if (!choice.icon.empty()) {
        // Composite the premultiplied icon on the actual selection color.
        uint8_t pixels[24 * 24 * 4];
        COLORREF color = GetSysColor(bg);
        for (size_t i = 0; i < sizeof(pixels); i += 4) {
            int a = 255 - choice.icon[i + 3];
            pixels[i] = choice.icon[i] + GetBValue(color) * a / 255;
            pixels[i + 1] = choice.icon[i + 1] + GetGValue(color) * a / 255;
            pixels[i + 2] = choice.icon[i + 2] + GetRValue(color) * a / 255;
            pixels[i + 3] = 255;
        }
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = 24;
        bitmap.bmiHeader.biHeight = -24;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        int side = desk.dip(24);
        StretchDIBits(dc, r.left + desk.dip(6), (r.top + r.bottom - side) / 2, side, side,
                      0, 0, 24, 24, pixels, &bitmap, DIB_RGB_COLORS, SRCCOPY);
    }
    int saved = SaveDC(dc);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
    r.left += desk.dip(38);
    r.right -= desk.dip(10);
    RECT label = r;
    label.right -= desk.dip(90);
    UINT style = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;
    DrawText(dc, choice.name.c_str(), -1, &label, style);
    if (!selected) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
    const auto &state = !choice.token ? desk.windowLabel : choice.running ? desk.runningLabel : desk.installedLabel;
    DrawText(dc, state.c_str(), -1, &r, style | DT_RIGHT);
    if (saved) RestoreDC(dc, saved);
}

UINT windowDpi(HWND hwnd) {
    using GetDpi = UINT(WINAPI *)(HWND);
    static auto getDpi = reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandle(L"user32"), "GetDpiForWindow"));
    return getDpi ? std::max(96u, getDpi(hwnd)) : 96;
}

void scalePicker(UINT dpi) {
    desk.dpi = dpi;
    auto font = CreateFont(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           DEFAULT_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    if (font) {
        for (auto child : {desk.search, desk.list})
            SendMessage(child, WM_SETFONT, (WPARAM)font, TRUE);
        if (desk.font) DeleteObject(desk.font);
        desk.font = font;
    }
    SendMessage(desk.list, LB_SETITEMHEIGHT, 0, desk.dip(34));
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

LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto view = static_cast<Surface *>(reinterpret_cast<CREATESTRUCT *>(lp)->lpCreateParams);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        if (view) view->hwnd = hwnd;
    }
    auto view = reinterpret_cast<Surface *>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    if (!view) {
        if (msg == WM_CLOSE) {
            ShowWindow(hwnd, SW_HIDE);
            desk.enqueue({0, 0, kDismiss});
            return 0;
        }
        if (msg == WM_DPICHANGED && desk.list) {
            scalePicker(HIWORD(wp));
            auto r = reinterpret_cast<RECT *>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            return 0;
        }
        if (msg == WM_SIZE && desk.list) {
            int height = desk.dip(30);
            MoveWindow(desk.search, 0, 0, LOWORD(lp), height, TRUE);
            MoveWindow(desk.list, 0, height, LOWORD(lp), std::max(0, HIWORD(lp) - height), TRUE);
            return 0;
        }
        if (msg == WM_MEASUREITEM) {
            reinterpret_cast<MEASUREITEMSTRUCT *>(lp)->itemHeight = desk.dip(34);
            return TRUE;
        }
        if (msg == WM_DRAWITEM) {
            drawChoice(*reinterpret_cast<DRAWITEMSTRUCT *>(lp));
            return TRUE;
        }
        if (msg == WM_COMMAND && (HWND)lp == desk.search && HIWORD(wp) == EN_CHANGE && desk.list) {
            filterChoices();
            return 0;
        }
        if (msg == WM_COMMAND && (HWND)lp == desk.list && HIWORD(wp) == LBN_DBLCLK) {
            choose();
            return 0;
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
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

extern "C" void ra_win_options(bool swap, bool control, bool translate, const wchar_t *swapLabel,
                                const wchar_t *controlLabel, const wchar_t *translateLabel) {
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
    SetWindowText(view.hwnd, (std::wstring(L"RustDesk  |  ") + title).c_str());
    if (view.pointsW == (int)width && view.pointsH == (int)height) return;
    view.pointsW = width;
    view.pointsH = height;
    applySize(view);
}

extern "C" bool ra_win_begin(const wchar_t *search, const wchar_t *window,
                             const wchar_t *running, const wchar_t *installed) {
    // Only this native window thread changes its DPI context. Flutter owns the process default.
    using SetContext = DPI_AWARENESS_CONTEXT (WINAPI *)(DPI_AWARENESS_CONTEXT);
    auto setContext = reinterpret_cast<SetContext>(
        GetProcAddress(GetModuleHandle(L"user32"), "SetThreadDpiAwarenessContext"));
    if (setContext) setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    desk.windowLabel = window;
    desk.runningLabel = running;
    desk.installedLabel = installed;
    WNDCLASS wc{};
    wc.lpfnWndProc = procedure;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    if (!RegisterClass(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &desk.factory))) return false;
    desk.picker = CreateWindow(kClass, L"RustDesk RemoteApp", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 620, 360, nullptr, nullptr, wc.hInstance, nullptr);
    if (!desk.picker) return false;
    desk.search = CreateWindowEx(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE |
        ES_AUTOHSCROLL, 0, 0, 600, 30, desk.picker, nullptr, wc.hInstance, nullptr);
    desk.list = CreateWindowEx(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE |
        WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
        0, 30, 600, 280, desk.picker, nullptr, wc.hInstance, nullptr);
    if (!desk.search || !desk.list) return false;
    SendMessage(desk.search, EM_SETLIMITTEXT, 256, 0);
    SendMessage(desk.search, EM_SETCUEBANNER, TRUE, (LPARAM)search);
    scalePicker(windowDpi(desk.picker));
    SetWindowPos(desk.picker, nullptr, 0, 0, desk.dip(620), desk.dip(360),
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE);
    return true;
}

extern "C" void ra_win_notice(const wchar_t *title) {
    SetWindowText(desk.picker, title);
}

extern "C" void ra_win_catalog(const wchar_t *title) {
    desk.names.clear();
    desk.choices.clear();
    ListBox_ResetContent(desk.list);
    SetWindowText(desk.search, L"");
    ra_win_notice(title);
    ShowWindow(desk.picker, SW_SHOWNORMAL);
    SetForegroundWindow(desk.picker);
    SetFocus(desk.search);
}

extern "C" void ra_win_item(uint32_t id, const wchar_t *label, bool autoOpen) {
    desk.names[id] = label;
    if (autoOpen) desk.enqueue({0, 0, kOpen, id});
    else desk.choices.push_back({label, id});
}

extern "C" void ra_win_app(uint64_t token, const wchar_t *label, bool running, const uint8_t *icon) {
    Choice choice{label, 0, token, running};
    if (icon) choice.icon.assign(icon, icon + 24 * 24 * 4);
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
    if (!desk.names.count(id)) return false;
    auto root = std::make_unique<Surface>();
    root->stream = stream;
    auto title = L"RustDesk  |  " + desk.names.at(id);
    if (!CreateWindow(kClass, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                      980, 680, nullptr, nullptr, GetModuleHandle(nullptr), root.get())) return false;
    auto hwnd = root->hwnd;
    if (auto menu = GetSystemMenu(hwnd, FALSE)) {
        AppendMenu(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenu(menu, MF_STRING, kShowApps, L"Remote apps...");
        AppendMenu(menu, MF_STRING, kSwap, desk.swapLabel.c_str());
        AppendMenu(menu, MF_STRING, kControl, desk.controlLabel.c_str());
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
        if ((msg.hwnd == desk.picker || msg.hwnd == desk.list || msg.hwnd == desk.search)
            && msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_TAB || (msg.hwnd == desk.search && msg.wParam == VK_DOWN)) {
                SetFocus(msg.hwnd == desk.list ? desk.search : desk.list);
                continue;
            }
            if (msg.wParam == VK_F5) {
                desk.enqueue({0, 0, kRefresh});
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                choose();
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                SendMessage(desk.picker, WM_CLOSE, 0, 0);
                continue;
            }
        }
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
    if (desk.font) DeleteObject(desk.font);
    if (desk.factory) desk.factory->Release();
}
