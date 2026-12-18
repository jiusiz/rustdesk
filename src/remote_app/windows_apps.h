struct Installed {
    std::wstring name, path;
    BY_HANDLE_FILE_INFORMATION file{};
    std::vector<uint8_t> icon;
    bool running = false;
};

static bool same(const std::wstring &a, const std::wstring &b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}
static std::wstring executable(DWORD pid) {
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!handle) return {};
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(handle, 0, path, &n) != FALSE;
    CloseHandle(handle);
    return ok ? path : L"";
}
static bool identify(const std::wstring &path, BY_HANDLE_FILE_INFORMATION &info) {
    if (path.size() < 7 || path.size() > MAX_PATH - 5 || path[1] != L':' || path[2] != L'\\' ||
        !same(path.substr(path.size() - 4), L".exe") ||
        GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED)
        return false;
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = GetFileInformationByHandle(file, &info) &&
              !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
    CloseHandle(file);
    return ok;
}
static std::vector<uint8_t> programIcon(const std::wstring &path, int side) {
    SHFILEINFOW info{};
    UINT size = side == 24 ? SHGFI_SMALLICON : SHGFI_LARGEICON;
    if (!SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_ICON | size)) return {};
    BITMAPINFO format{};
    format.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    format.bmiHeader.biWidth = side;
    format.bmiHeader.biHeight = -side;
    format.bmiHeader.biPlanes = 1;
    format.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    void *bits = nullptr;
    auto bitmap = CreateDIBSection(dc, &format, DIB_RGB_COLORS, &bits, nullptr, 0);
    std::vector<uint8_t> result;
    if (dc && bitmap && bits) {
        auto old = SelectObject(dc, bitmap);
        memset(bits, 0, side * side * 4);
        if (DrawIconEx(dc, 0, 0, info.hIcon, side, side, 0, nullptr, DI_NORMAL)) {
            GdiFlush();
            auto p = static_cast<uint8_t *>(bits);
            result.assign(p, p + side * side * 4);
        }
        SelectObject(dc, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (dc) DeleteDC(dc);
    DestroyIcon(info.hIcon);
    return result;
}
struct Scan {
    int iconSize = 24;
    std::map<uint64_t, Installed> entries;
    std::vector<std::wstring> running;
    std::wstring self = executable(GetCurrentProcessId());
    std::atomic<bool> finished{false}, cancelled{false};

    void folder(const std::wstring &dir, int depth) {
        WIN32_FIND_DATAW item{};
        HANDLE search = FindFirstFileW((dir + L"\\*").c_str(), &item);
        if (search == INVALID_HANDLE_VALUE) return;
        do {
            if (cancelled || entries.size() >= 512) break;
            if (item.cFileName[0] == L'.' ||
                item.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_HIDDEN))
                continue;
            auto path = dir + L"\\" + item.cFileName;
            if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (depth < 4) folder(path, depth + 1);
                continue;
            }
            if (!same(path.substr(path.size() - 4), L".lnk")) continue;
            ComPtr<IShellLinkW> link;
            ComPtr<IPersistFile> file;
            wchar_t args[1024]{}, target[MAX_PATH]{};
            DWORD flags = 0;
            ComPtr<IShellLinkDataList> options;
            if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(link.GetAddressOf()))) ||
                FAILED(link.As(&file)) || FAILED(file->Load(path.c_str(), STGM_READ)) ||
                FAILED(link.As(&options)) || FAILED(options->GetFlags(&flags)) || (flags & SLDF_RUNAS_USER) ||
                FAILED(link->GetArguments(args, 1024)) || *args ||
                link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH) != S_OK)
                continue;
            Installed app;
            app.path = target;
            if (same(app.path, self) || !identify(app.path, app.file) ||
                std::any_of(entries.begin(), entries.end(),
                            [&](auto &entry) { return same(entry.second.path, app.path); }))
                continue;
            app.name = item.cFileName;
            app.name.resize(app.name.size() - 4);
            app.running =
                std::any_of(running.begin(), running.end(), [&](auto &p) { return same(p, app.path); });
            app.icon = programIcon(app.path, iconSize);
            uint64_t token = 0;
            if (!BCryptGenRandom(nullptr, reinterpret_cast<BYTE *>(&token), sizeof(token),
                                 BCRYPT_USE_SYSTEM_PREFERRED_RNG) &&
                token)
                entries.emplace(token, std::move(app));
        } while (FindNextFileW(search, &item));
        FindClose(search);
    }

    void run() {
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
            eachWindow([&](HWND w) {
                if (mainWindow(w)) running.push_back(executable(process(w)));
            });
            // Resolve the logged-in user's Programs folder also when RustDesk is a service.
            HANDLE shell = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process(GetShellWindow()));
            HANDLE user = nullptr;
            if (shell) {
                OpenProcessToken(shell, TOKEN_QUERY | TOKEN_IMPERSONATE, &user);
                CloseHandle(shell);
            }
            for (auto &id : {FOLDERID_Programs, FOLDERID_CommonPrograms}) {
                PWSTR path = nullptr;
                HANDLE token = IsEqualGUID(id, FOLDERID_Programs) ? user : nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, token, &path))) {
                    if (path && GetDriveTypeW(std::wstring(path, 3).c_str()) == DRIVE_FIXED) folder(path, 0);
                    CoTaskMemFree(path);
                }
            }
            if (user) CloseHandle(user);
            CoUninitialize();
        }
        finished = true;
    }
};
struct AppDirectory {
    std::shared_ptr<Scan> scan;
    std::wstring pending;
    std::set<HWND> candidates;
    ULONGLONG since = 0;
    ~AppDirectory() {
        if (scan) scan->cancelled = true;
    }
};
