#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <roapi.h>
#include <winstring.h>
#ifdef __MINGW32__
// MinGW represents boolean and BYTE with the same C++ type.
#define ____FIReference_1_boolean_INTERFACE_DEFINED__
#endif
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <wrl/client.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <userenv.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <deque>
#include <utility>

namespace {
using Microsoft::WRL::ComPtr;
namespace Capture = ABI::Windows::Graphics::Capture;
namespace Direct = ABI::Windows::Graphics::DirectX::Direct3D11;
using ABI::Windows::Graphics::SizeInt32;
using AddWindow = void (*)(void *, uint32_t, const char *);
using AddApp = void (*)(void *, uint64_t, const char *, bool, const uint8_t *, size_t);
using Frame = void (*)(void *, const uint8_t *, size_t, uint32_t, uint32_t, int32_t, int32_t, uint32_t,
                       uint32_t);
using Geometry = void (*)(void *, uint32_t, uint32_t, const char *);

struct FactoryStatus {
    HRESULT name = E_PENDING;
    HRESULT activation = E_PENDING;
};

struct CaptureProbe {
    DWORD tid = 0;
    HRESULT init = E_PENDING;
    FactoryStatus session;
    HRESULT check = E_PENDING;
    int32_t supported = -1;
    FactoryStatus item;
};

template <typename T, size_t N>
bool factory(const wchar_t (&name)[N], ComPtr<T> &out, FactoryStatus *status = nullptr) {
    HSTRING_HEADER header{};
    HSTRING text = nullptr;
    HRESULT hr = WindowsCreateStringReference(name, N - 1, &header, &text);
    if (status) status->name = hr;
    if (FAILED(hr)) return false;
    hr = RoGetActivationFactory(text, IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
    if (status) status->activation = hr;
    return SUCCEEDED(hr);
}

bool supported(CaptureProbe &probe) {
    ComPtr<Capture::IGraphicsCaptureSessionStatics> session;
    ComPtr<IGraphicsCaptureItemInterop> interop;
    boolean yes = false;
    if (!factory(L"Windows.Graphics.Capture.GraphicsCaptureSession", session, &probe.session))
        return false;
    probe.check = session->IsSupported(&yes);
    if (FAILED(probe.check)) return false;
    probe.supported = yes;
    return yes && factory(L"Windows.Graphics.Capture.GraphicsCaptureItem", interop, &probe.item);
}

template <typename T> void closeObject(ComPtr<T> &value) {
    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (value && SUCCEEDED(value.As(&closable))) closable->Close();
    value.Reset();
}

struct Graphics {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<Direct::IDirect3DDevice> runtime;
    ComPtr<Capture::IDirect3D11CaptureFramePoolStatics2> pools;
    ComPtr<IGraphicsCaptureItemInterop> items;
    bool init() {
        using CreateDevice = HRESULT(WINAPI *)(IDXGIDevice *, IInspectable **);
        auto create = reinterpret_cast<CreateDevice>(
            GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "CreateDirect3D11DeviceFromDXGIDevice"));
        if (!create || !factory(L"Windows.Graphics.Capture.GraphicsCaptureItem", items) ||
            !factory(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool", pools))
            return false;
        for (auto driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
            if (SUCCEEDED(D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
                break;
        }
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IInspectable> object;
        return device && SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(create(dxgi.Get(), &object)) &&
               SUCCEEDED(object.As(&runtime));
    }
};

// IDirect3DDxgiInterfaceAccess from windows.graphics.directx.direct3d11.interop.h.
// MinGW ships the Direct3D11 WinRT types but not that interop header.
struct DxgiAccess : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID, void **) = 0;
};
constexpr GUID kAccess = {0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
constexpr auto kBGRA = ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;

struct Stream {
    ComPtr<Capture::IGraphicsCaptureItem> item;
    ComPtr<Capture::IDirect3D11CaptureFramePool> pool;
    ComPtr<Capture::IGraphicsCaptureSession> capture;
    ComPtr<ID3D11Texture2D> stage;
    SizeInt32 size{};
    bool retry = false;
    bool restarting = false;
    ~Stream() {
        closeObject(capture);
        closeObject(pool);
    }
    bool open(Graphics &gpu, HWND hwnd) {
        if (FAILED(gpu.items->CreateForWindow(hwnd, IID_PPV_ARGS(item.ReleaseAndGetAddressOf()))) ||
            FAILED(item->get_Size(&size)) || size.Width < 2 || size.Height < 2 ||
            FAILED(gpu.pools->CreateFreeThreaded(gpu.runtime.Get(), kBGRA, 2, size, &pool)) ||
            FAILED(pool->CreateCaptureSession(item.Get(), &capture)))
            return false;
        ComPtr<Capture::IGraphicsCaptureSession2> options;
        if (SUCCEEDED(capture.As(&options))) options->put_IsCursorCaptureEnabled(false);
        return SUCCEEDED(capture->StartCapture());
    }
    int restart(Graphics &gpu, HWND hwnd, HRESULT failure) {
        // RO_E_CLOSED is absent from the MinGW headers.
        constexpr HRESULT closed = static_cast<HRESULT>(0x80000013u);
        if (restarting || failure == E_ACCESSDENIED || failure == closed) return -1;
        // Only a broken pool needs a new capture session. Do not loop if the
        // replacement cannot deliver even one frame of the same window.
        restarting = true;
        closeObject(capture);
        closeObject(pool);
        stage.Reset();
        return open(gpu, hwnd) ? 0 : -1;
    }
    int read(Graphics &gpu, HWND hwnd, bool popup, Frame deliver, void *out, RECT bounds) {
        ComPtr<Capture::IDirect3D11CaptureFrame> frame;
        for (int i = 0; i < 2; i++) {
            ComPtr<Capture::IDirect3D11CaptureFrame> next;
            HRESULT hr = pool->TryGetNextFrame(&next);
            if (FAILED(hr)) {
                closeObject(frame);
                return restart(gpu, hwnd, hr);
            }
            if (!next) break;
            closeObject(frame);
            frame = std::move(next);
        }
        if (frame) {
            SizeInt32 content{};
            if (FAILED(frame->get_ContentSize(&content)) || content.Width < 2 || content.Height < 2) {
                closeObject(frame);
                return 0;
            }
            if (content.Width != size.Width || content.Height != size.Height) {
                closeObject(frame);
                stage.Reset();
                size = content;
                HRESULT hr = pool->Recreate(gpu.runtime.Get(), kBGRA, 2, size);
                return SUCCEEDED(hr) ? 0 : restart(gpu, hwnd, hr);
            }
            ComPtr<Direct::IDirect3DSurface> surface;
            ComPtr<DxgiAccess> access;
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(frame->get_Surface(&surface)) ||
                FAILED(surface->QueryInterface(kAccess, reinterpret_cast<void **>(access.GetAddressOf()))) ||
                FAILED(access->GetInterface(IID_PPV_ARGS(texture.GetAddressOf())))) {
                closeObject(frame);
                return 0;
            }
            if (!stage) {
                D3D11_TEXTURE2D_DESC desc{};
                texture->GetDesc(&desc);
                desc.Usage = D3D11_USAGE_STAGING;
                desc.BindFlags = desc.MiscFlags = 0;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (desc.Width < (UINT)size.Width || desc.Height < (UINT)size.Height ||
                    FAILED(gpu.device->CreateTexture2D(&desc, nullptr, &stage))) {
                    closeObject(frame);
                    return FAILED(gpu.device->GetDeviceRemovedReason()) ? -1 : 0;
                }
            }
            gpu.context->CopyResource(stage.Get(), texture.Get());
            closeObject(frame);
        } else if (!retry || !stage)
            return 0;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(gpu.context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            retry = true;
            return FAILED(gpu.device->GetDeviceRemovedReason()) ? -1 : 0;
        }
        retry = restarting = false;
        auto pixels = static_cast<const uint8_t *>(mapped.pData);
        int w = size.Width & ~1, h = size.Height & ~1;
        double ratio =
            std::min({1., 8192. / std::max(w, h), std::sqrt((popup ? 2097152. : 9437184.) / w / h)});
        UINT stride = mapped.RowPitch;
        std::vector<uint32_t> scaled;
        if (ratio < 1) {
            int xw = std::max(2, int(w * ratio) & ~1), yh = std::max(2, int(h * ratio) & ~1);
            scaled.resize(xw * yh);
            for (int y = 0; y < yh; y++) {
                auto row = reinterpret_cast<const uint32_t *>(pixels + stride * (y * h / yh));
                for (int x = 0; x < xw; x++)
                    scaled[y * xw + x] = row[x * w / xw];
            }
            pixels = reinterpret_cast<const uint8_t *>(scaled.data());
            stride = xw * 4;
            w = xw;
            h = yh;
        }
        deliver(out, pixels, stride, w, h, bounds.left, bounds.top, bounds.right, bounds.bottom);
        gpu.context->Unmap(stage.Get(), 0);
        return 1;
    }
};
#include "windows_audio.h"

DWORD process(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid;
}
std::wstring className(HWND hwnd) {
    wchar_t name[256]{};
    GetClassNameW(hwnd, name, 256);
    return name;
}
std::wstring title(HWND hwnd) {
    wchar_t name[512]{};
    GetWindowTextW(hwnd, name, 512);
    return name;
}
std::string utf8(const std::wstring &s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string text(n, 0);
    if (n) WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), text.data(), n, nullptr, nullptr);
    return text;
}
bool rect(HWND hwnd, RECT &r) {
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))) &&
        !GetWindowRect(hwnd, &r))
        return false;
    return r.right > r.left + 1 && r.bottom > r.top + 1;
}
bool visible(HWND hwnd) {
    DWORD cloaked = 0, affinity = 0;
    if (!IsWindowVisible(hwnd) || hwnd == GetShellWindow() || process(hwnd) == GetCurrentProcessId())
        return false;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return false;
    if (GetWindowDisplayAffinity(hwnd, &affinity) && affinity != WDA_NONE) return false;
    return true;
}
bool mainWindow(HWND hwnd) {
    if (!visible(hwnd) || GetWindow(hwnd, GW_OWNER) ||
        (GetWindowLongPtr(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
        return false;
    auto name = className(hwnd);
    return name != L"Progman" && name != L"WorkerW" && name != L"Shell_TrayWnd" &&
           name != L"Shell_SecondaryTrayWnd" && name != L"#32768";
}
struct Target {
    HWND hwnd;
    DWORD pid;
    DWORD thread;
    explicit Target(HWND w) : hwnd(w), pid(process(w)), thread(GetWindowThreadProcessId(w, nullptr)) {}
    bool live() const {
        DWORD now = 0;
        return pid && GetWindowThreadProcessId(hwnd, &now) == thread && now == pid;
    }
    bool owns(HWND child) const {
        if (!child || child == hwnd || process(child) != pid) return false;
        if (GetAncestor(child, GA_ROOTOWNER) == hwnd) return true;
        if (className(child) != L"#32768" || GetWindowThreadProcessId(child, nullptr) != thread) return false;
        GUITHREADINFO info{sizeof(info)};
        return GetGUIThreadInfo(thread, &info) && info.hwndMenuOwner &&
               GetAncestor(info.hwndMenuOwner, GA_ROOTOWNER) == hwnd;
    }
    bool focused() const {
        HWND fg = GetForegroundWindow();
        return live() && (fg == hwnd || owns(fg));
    }
};
struct View : Target {
    Stream video;
    explicit View(HWND w) : Target(w) {}
};
struct Root : View {
    using View::View;
    std::map<uint32_t, std::unique_ptr<View>> children;
    std::unique_ptr<ProcessAudio> audio;
    uint32_t wid = 0;
    std::wstring lastTitle;
    int width = 0, height = 0;
};
UINT dpi(HWND w) {
    using GetDpi = UINT(WINAPI *)(HWND);
    static auto get =
        reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandleW(L"user32"), "GetDpiForWindow"));
    return get ? std::max(96u, get(w)) : 96;
}
template <class F> void eachWindow(F action) {
    EnumWindows(
        [](HWND w, LPARAM value) -> BOOL {
            (*reinterpret_cast<F *>(value))(w);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&action));
}

#include "windows_apps.h"

std::wstring windowLabel(HWND hwnd) {
    auto label = title(hwnd);
    if (!label.empty()) return label;
    auto path = executable(process(hwnd));
    return path.substr(path.find_last_of(L"\\/") + 1);
}

struct Session {
    Graphics graphics;
    AppDirectory directory;
    std::map<uint32_t, Target> catalog;
    std::map<uint32_t, std::unique_ptr<Root>> roots;
    uint32_t next = 0, focused = 0;
    ULONGLONG checkAt = 0;
    std::set<int> keys;
    int button = 0;
    Root *find(uint32_t id) {
        auto i = roots.find(id);
        return i == roots.end() ? nullptr : i->second.get();
    }
    void add(HWND hwnd, AddWindow report, void *out) {
        if (catalog.size() >= 256 || !mainWindow(hwnd)) return;
        auto text = utf8(windowLabel(hwnd));
        if (text.empty()) return;
        uint32_t wid = 0;
        for (auto &entry : roots)
            if (entry.second->hwnd == hwnd && entry.second->live()) wid = entry.second->wid;
        if (!wid) wid = ++next;
        catalog.emplace(wid, Target(hwnd));
        report(out, wid, text.c_str());
    }
    void release();
    ~Session() { release(); }
};
} // namespace

extern "C" bool ra_probe_capture(CaptureProbe *result) {
    CaptureProbe probe;
    probe.tid = GetCurrentThreadId();
    probe.init = RoInitialize(RO_INIT_MULTITHREADED);
    bool ok = (SUCCEEDED(probe.init) || probe.init == RPC_E_CHANGED_MODE) && supported(probe);
    if (SUCCEEDED(probe.init)) RoUninitialize();
    *result = probe;
    return ok;
}
extern "C" Session *ra_create() {
    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return nullptr;
    using SetContext = DPI_AWARENESS_CONTEXT(WINAPI *)(DPI_AWARENESS_CONTEXT);
    auto set = reinterpret_cast<SetContext>(
        GetProcAddress(GetModuleHandleW(L"user32"), "SetThreadDpiAwarenessContext"));
    if (set) set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto ctx = std::make_unique<Session>();
    if (!ctx->graphics.init()) {
        ctx.reset();
        RoUninitialize();
        return nullptr;
    }
    return ctx.release();
}
extern "C" void ra_destroy(Session *ctx) {
    if (ctx) {
        delete ctx;
        RoUninitialize();
    }
}
extern "C" int ra_list(Session *ctx, AddWindow report, void *out) {
    ctx->catalog.clear();
    eachWindow([&](HWND w) { ctx->add(w, report, out); });
    return 0;
}
extern "C" bool ra_open(Session *ctx, uint32_t id, uint32_t wid) {
    auto it = ctx->catalog.find(wid);
    if (it == ctx->catalog.end() || !it->second.live() || !mainWindow(it->second.hwnd) || ctx->find(id))
        return false;
    auto hwnd = it->second.hwnd;
    for (auto &entry : ctx->roots)
        if (entry.second->hwnd == hwnd) return false;
    if (IsIconic(hwnd)) ShowWindowAsync(hwnd, SW_RESTORE);
    auto root = std::make_unique<Root>(hwnd);
    root->wid = wid;
    if (!root->video.open(ctx->graphics, hwnd)) return false;
    ctx->roots[id] = std::move(root);
    return true;
}
extern "C" void ra_close(Session *ctx, uint32_t id) {
    if (id == ctx->focused) ctx->release();
    ctx->roots.erase(id);
}
extern "C" void ra_refresh(Session *ctx) {
    auto now = GetTickCount64();
    if (now < ctx->checkAt) return;
    ctx->checkAt = now + 24;
    auto root = ctx->find(ctx->focused);
    if (!root || !root->focused()) {
        if (root) {
            if (ctx->button || !ctx->keys.empty()) {
                auto id = ctx->focused;
                ctx->release();
                ctx->focused = id;
            } else
                root->children.clear();
        }
        return;
    }
    std::set<HWND> owned;
    eachWindow([&](HWND w) {
        if (owned.size() < 6 && visible(w) && !IsIconic(w) && root->owns(w)) owned.insert(w);
    });
    for (auto it = root->children.begin(); it != root->children.end();) {
        if (it->second->live() && owned.erase(it->second->hwnd))
            ++it;
        else
            it = root->children.erase(it);
    }
    for (auto w : owned) {
        auto popup = std::make_unique<View>(w);
        if (popup->video.open(ctx->graphics, w)) root->children[++ctx->next] = std::move(popup);
    }
}
extern "C" int ra_popups(Session *ctx, uint32_t id, uint32_t *ids, int capacity) {
    auto root = ctx->find(id);
    if (!root || !root->live()) return -1;
    int n = 0;
    for (auto &item : root->children)
        if (n < capacity) ids[n++] = item.first;
    return n;
}
extern "C" void ra_geometry(Session *ctx, uint32_t id, Geometry emit, void *out) {
    auto root = ctx->find(id);
    RECT r{};
    if (!root || !root->live() || IsIconic(root->hwnd) || !rect(root->hwnd, r)) return;
    int d = dpi(root->hwnd), w = MulDiv(r.right - r.left, 96, d), h = MulDiv(r.bottom - r.top, 96, d);
    auto label = title(root->hwnd);
    if (label.empty()) label = root->lastTitle.empty() ? windowLabel(root->hwnd) : root->lastTitle;
    if (w == root->width && h == root->height && label == root->lastTitle) return;
    root->width = w;
    root->height = h;
    root->lastTitle = label;
    emit(out, w, h, utf8(label).c_str());
}
extern "C" bool ra_resize(Session *ctx, uint32_t id, uint32_t w, uint32_t h) {
    auto root = ctx->find(id);
    if (!root || ctx->focused != id || !root->live() || w < 60 || h < 40 || w > 8192 || h > 8192)
        return false;
    HWND hwnd = root->hwnd;
    RECT bounds{}, frame{};
    if (IsIconic(hwnd) || IsZoomed(hwnd) || !(GetWindowLongPtr(hwnd, GWL_STYLE) & WS_THICKFRAME) ||
        !rect(hwnd, bounds) || !GetWindowRect(hwnd, &frame))
        return false;
    int d = dpi(hwnd);
    return SetWindowPos(hwnd, nullptr, 0, 0,
                        MulDiv(w, d, 96) + (frame.right - frame.left) - (bounds.right - bounds.left),
                        MulDiv(h, d, 96) + (frame.bottom - frame.top) - (bounds.bottom - bounds.top),
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != FALSE;
}
extern "C" int ra_take(Session *ctx, uint32_t id, uint32_t surface, Frame deliver, void *out) {
    auto root = ctx->find(id);
    if (!root || !root->live()) return -1;
    if (IsIconic(root->hwnd)) return 0;
    if (!surface) return root->video.read(ctx->graphics, root->hwnd, false, deliver, out, {0, 0, 1000, 1000});
    auto it = root->children.find(surface);
    if (it == root->children.end()) return 0;
    auto &child = *it->second;
    RECT r{}, p{};
    if (!child.live() || !root->owns(child.hwnd) || !rect(root->hwnd, r) || !rect(child.hwnd, p)) return 0;
    int w = r.right - r.left, h = r.bottom - r.top;
    RECT bounds{MulDiv(p.left - r.left, 1000, w), MulDiv(p.top - r.top, 1000, h),
                MulDiv(p.right - p.left, 1000, w), MulDiv(p.bottom - p.top, 1000, h)};
    int rc = child.video.read(ctx->graphics, child.hwnd, true, deliver, out, bounds);
    if (rc < 0) root->children.erase(it);
    return std::max(0, rc);
}
extern "C" void ra_retry(Session *ctx, uint32_t id) {
    if (auto root = ctx->find(id)) root->video.retry = true;
}
extern "C" uint32_t ra_audio_source(Session *ctx, uint32_t id) {
    auto root = ctx->find(id);
    return root && root->live() ? root->pid : 0;
}
extern "C" bool ra_audio(Session *ctx, uint32_t id, float *data, size_t n) {
    auto root = ctx->find(id);
    if (!root) return false;
    if (!data || !root->live()) {
        root->audio.reset();
        return false;
    }
    if (!root->audio) root->audio = std::make_unique<ProcessAudio>(root->pid);
    return root->audio->read(data, n);
}

extern "C" void ra_scan(Session *ctx, bool grid) {
    auto &dir = ctx->directory;
    if (dir.scan) dir.scan->cancelled = true;
    dir.scan = std::make_shared<Scan>();
    dir.scan->iconSize = grid ? 48 : 24;
    auto task = new std::shared_ptr<Scan>(dir.scan);
    if (!QueueUserWorkItem(
            [](void *p) -> DWORD {
                std::unique_ptr<std::shared_ptr<Scan>> scan(static_cast<std::shared_ptr<Scan> *>(p));
                (*scan)->run();
                return 0;
            },
            task, WT_EXECUTELONGFUNCTION)) {
        delete task;
        dir.scan->finished = true;
    }
}
extern "C" bool ra_apps(Session *ctx, AddApp add, void *out) {
    auto &scan = ctx->directory.scan;
    if (!scan || !scan->finished) return false;
    std::vector<uint64_t> order;
    for (auto &entry : scan->entries)
        order.push_back(entry.first);
    std::sort(order.begin(), order.end(),
              [&](auto a, auto b) { return scan->entries.at(a).name < scan->entries.at(b).name; });
    for (auto token : order) {
        auto &app = scan->entries.at(token);
        add(out, token, utf8(app.name).c_str(), app.running, app.icon.empty() ? nullptr : app.icon.data(), app.icon.size());
    }
    return true;
}
using WindowInfo = void (*)(void *, uint64_t, const char *, const uint8_t *, size_t);
extern "C" void ra_window_info(Session *ctx, uint32_t wid, WindowInfo emit, void *out) {
    auto it = ctx->catalog.find(wid);
    if (it == ctx->catalog.end() || !it->second.live()) return;
    auto path = executable(it->second.pid);
    if (path.empty()) return;
    const auto &scan = ctx->directory.scan;
    if (scan && scan->finished) {
        for (const auto &[token, entry] : scan->entries) {
            if (same(path, entry.path)) {
                emit(out, token, utf8(entry.name).c_str(), entry.icon.data(), entry.icon.size());
                return;
            }
        }
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!identify(path, info)) return;
    auto name = path.substr(path.find_last_of(L"\\") + 1);
    name.resize(name.size() - 4);
    auto icon = programIcon(path, 48);
    emit(out, 0, utf8(name).c_str(), icon.empty() ? nullptr : icon.data(), icon.size());
}
extern "C" bool ra_launch(Session *ctx, uint64_t token, bool (*launch)(const wchar_t *, size_t)) {
    auto &dir = ctx->directory;
    if (!dir.scan || !dir.scan->finished || !dir.scan->entries.count(token)) return false;
    const auto &app = dir.scan->entries.at(token);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!identify(app.path, info) || info.dwVolumeSerialNumber != app.file.dwVolumeSerialNumber ||
        info.nFileIndexHigh != app.file.nFileIndexHigh || info.nFileIndexLow != app.file.nFileIndexLow)
        return false;
    bool found = false;
    eachWindow([&](HWND w) {
        if (mainWindow(w) && same(executable(process(w)), app.path)) found = true;
    });
    if (!found && !launch(app.path.data(), app.path.size())) return false;
    dir.pending = app.path;
    dir.candidates.clear();
    return true;
}
extern "C" int ra_match(Session *ctx, AddWindow report, void *out) {
    auto &dir = ctx->directory;
    if (dir.pending.empty()) return -1;
    std::set<HWND> now;
    eachWindow([&](HWND w) {
        if (mainWindow(w) && same(executable(process(w)), dir.pending)) now.insert(w);
    });
    if (now != dir.candidates) {
        dir.candidates = now;
        dir.since = GetTickCount64();
    }
    if (now.empty() || GetTickCount64() - dir.since < 800) return 0;
    // Auto-opening a single result leaves the original picker on screen.
    // Keep its window tokens valid until refresh or a multi-document choice.
    if (now.size() == 1) {
        for (const auto &[id, target] : ctx->catalog) {
            if (target.hwnd != *now.begin() || !target.live()) continue;
            auto text = utf8(windowLabel(target.hwnd));
            if (text.empty()) return 0;
            report(out, id, text.c_str());
            return 1;
        }
        if (ctx->catalog.size() >= 256) return -1;
    } else {
        ctx->catalog.clear();
    }
    auto before = ctx->catalog.size();
    for (auto w : now) ctx->add(w, report, out);
    return ctx->catalog.size() > before ? 1 : 0;
}
extern "C" void ra_cancel(Session *ctx) {
    ctx->directory.pending.clear();
    ctx->directory.candidates.clear();
}

namespace {
constexpr int kPauseScan = 0xE11D45;
INPUT keyInput(int scan, bool down, bool unicode = false) {
    INPUT item{};
    item.type = INPUT_KEYBOARD;
    if (!unicode && scan == kPauseScan) {
        item.ki.wVk = VK_PAUSE;
        item.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        return item;
    }
    item.ki.wScan = unicode ? scan : (scan & 255);
    item.ki.dwFlags = unicode ? KEYEVENTF_UNICODE : KEYEVENTF_SCANCODE;
    if (!unicode && (scan >> 8) == 0xe0) item.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!down) item.ki.dwFlags |= KEYEVENTF_KEYUP;
    return item;
}
DWORD buttonFlag(int button, bool down) {
    if (button == 1) return down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    if (button == 2) return down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    return down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
}
void Session::release() {
    for (auto code : keys) {
        auto up = keyInput(code, false);
        SendInput(1, &up, sizeof(up));
    }
    if (button) {
        INPUT up{};
        up.type = INPUT_MOUSE;
        up.mi.dwFlags = buttonFlag(button, false);
        SendInput(1, &up, sizeof(up));
    }
    keys.clear();
    button = 0;
    if (auto root = find(focused)) root->children.clear();
    focused = 0;
}
} // namespace

extern "C" bool ra_text(Session *ctx, uint32_t id, const uint16_t *text, size_t count) {
    auto root = ctx->find(id);
    if (!root || id != ctx->focused || !text || !count || count > 256 || !root->focused()) return false;
    INPUT keys[512]{};
    for (size_t i = 0; i < count; i++) {
        keys[i * 2] = keyInput(text[i], true, true);
        keys[i * 2 + 1] = keyInput(text[i], false, true);
    }
    return SendInput((UINT)count * 2, keys, sizeof(INPUT)) == count * 2;
}
extern "C" bool ra_input(Session *ctx, uint32_t id, uint32_t surface, int kind, uint32_t x, uint32_t y,
                         int code, uint32_t mods) {
    auto root = ctx->find(id);
    if (!root || !root->live()) return false;
    if (kind == 1) {
        if (ctx->focused == id) ctx->release();
        return true;
    }
    if (kind == 0 && !surface) {
        ctx->release();
        ctx->focused = id;
        if (IsIconic(root->hwnd)) ShowWindowAsync(root->hwnd, SW_RESTORE);
        auto popup = GetLastActivePopup(root->hwnd);
        SetForegroundWindow(root->owns(popup) ? popup : root->hwnd);
        return root->focused();
    }
    if (ctx->focused != id) return false;
    if (!root->focused()) {
        if (kind == 3 && !surface && !ctx->button && ctx->keys.empty()) {
            // A foreground request may be denied. A real click can still activate
            // this window if the exact target is under the pointer (checked below).
            SetForegroundWindow(root->hwnd);
        } else {
            ctx->release();
            ctx->focused = id;
            return false;
        }
    }
    if ((kind == 6 || kind == 7) && !surface) {
        if (code != kPauseScan && (code <= 0 || (code > 255 && (code >> 8) != 0xe0))) return false;
        if (kind == 7 && !ctx->keys.count(code)) return false;
        auto key = keyInput(code, kind == 6);
        if (SendInput(1, &key, sizeof(key)) != 1) return false;
        if (kind == 6)
            ctx->keys.insert(code);
        else
            ctx->keys.erase(code);
        return true;
    }
    if (kind != 2 && kind != 3 && kind != 4 && kind != 5 && kind != 8) return false;
    if ((kind == 3 || kind == 4) && (code < 1 || code > 3 || (kind == 4 && ctx->button != code)))
        return false;
    auto missed = [&]() {
        if (kind == 4) {
            ctx->release();
            ctx->focused = id;
        }
        return false;
    };
    HWND target = root->hwnd;
    if (surface) {
        auto it = root->children.find(surface);
        if (it == root->children.end() || !it->second->live() || !root->owns(it->second->hwnd))
            return missed();
        target = it->second->hwnd;
    }
    RECT bounds{};
    if (!rect(target, bounds)) return missed();
    POINT point{bounds.left + MulDiv(x, bounds.right - bounds.left - 1, 65535),
                bounds.top + MulDiv(y, bounds.bottom - bounds.top - 1, 65535)};
    if (GetAncestor(WindowFromPoint(point), GA_ROOT) != target) return missed();
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    int px = point.x - GetSystemMetrics(SM_XVIRTUALSCREEN),
        py = point.y - GetSystemMetrics(SM_YVIRTUALSCREEN);
    if (w < 2 || h < 2 || px < 0 || py < 0 || px >= w || py >= h) return missed();
    INPUT events[2]{};
    events[0].type = INPUT_MOUSE;
    events[0].mi.dx = MulDiv(px, 65535, w - 1);
    events[0].mi.dy = MulDiv(py, 65535, h - 1);
    events[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    events[1].type = INPUT_MOUSE;
    if (kind == 3 || kind == 4) {
        if (kind == 3 && ctx->button) return false;
        events[1].mi.dwFlags = buttonFlag(code, kind == 3);
    } else if (kind == 5 || kind == 8) {
        events[1].mi.dwFlags = kind == 5 ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL;
        events[1].mi.mouseData = std::clamp(code, -30, 30) * WHEEL_DELTA / 3;
    }
    UINT count = kind == 2 ? 1 : 2;
    if (SendInput(count, events, sizeof(INPUT)) != count) return missed();
    if (kind == 3 || kind == 4) {
        ctx->button = kind == 3 ? code : 0;
        ctx->checkAt = 0;
    }
    return true;
}
