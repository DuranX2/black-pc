// First-run setup: when no game is found, black.exe opens a small window that asks for the player's own copy of
// BLACK, either an Xbox disc image (.iso: a game partition image as extract-xiso makes, or a full disc dump with the
// video partition in front) or a folder that already holds the extracted files. The disc image's file system
// (XDVDFS) is read here: a volume descriptor at sector 32 of the game partition ("MICROSOFT*XBOX*MEDIA", root
// directory sector and size at +0x14 / +0x18), each directory a binary tree of entries (u16 left, u16 right in
// dwords from the table's start, u32 sector, u32 size, u8 attributes (0x10 directory), u8 name length, name),
// 2048-byte sectors. default.xbe is checked against the supported builds before anything is copied; the files go
// to a "game" folder beside the port folder (or a folder the player picks), and the location is kept in black.ini
// (game_path). Nothing of the game is in the port: this only copies the player's files on their PC.
#include "setup.h"

#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace setup {
namespace {

constexpr uint32_t kSector = 2048;
const uint64_t kPartitions[] = {0, 0x18300000ull, 0x0FD90000ull, 0x02080000ull}; // game partition offsets to try

struct Entry {
    std::string path; // relative, '\\' separated
    uint32_t sector, size;
    bool dir;
};

class Iso {
public:
    ~Iso()
    {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    bool open(const std::wstring &file, std::wstring &err)
    {
        h_ = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) {
            err = L"The file cannot be opened.";
            return false;
        }
        for (uint64_t base : kPartitions) {
            uint8_t vd[kSector];
            base_ = base;
            if (!read(32ull * kSector, vd, kSector)) continue;
            if (memcmp(vd, "MICROSOFT*XBOX*MEDIA", 20) || memcmp(vd + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20)) continue;
            memcpy(&root_sector_, vd + 0x14, 4);
            memcpy(&root_size_, vd + 0x18, 4);
            return true;
        }
        err = L"This is not an Xbox disc image (no Xbox file system found in it).";
        return false;
    }
    bool read(uint64_t at, void *dst, uint32_t n)
    {
        LARGE_INTEGER p;
        p.QuadPart = (LONGLONG)(base_ + at);
        DWORD got = 0;
        return SetFilePointerEx(h_, p, nullptr, FILE_BEGIN) && ReadFile(h_, dst, n, &got, nullptr) && got == n;
    }
    // every entry under the root, directories before what they hold
    bool list(std::vector<Entry> &out)
    {
        return walk(root_sector_, root_size_, "", out, 0);
    }

private:
    bool walk(uint32_t sector, uint32_t size, const std::string &prefix, std::vector<Entry> &out, int depth)
    {
        if (!size || !sector) return true;
        if (depth > 32 || size > (64u << 20)) return false;
        std::vector<uint8_t> t(size);
        if (!read((uint64_t)sector * kSector, t.data(), size)) return false;
        std::vector<uint32_t> todo = {0};
        std::vector<char> seen(size / 4 + 1, 0);
        while (!todo.empty()) {
            uint32_t at = todo.back();
            todo.pop_back();
            if (at + 14 > size || seen[at / 4]) continue;
            seen[at / 4] = 1;
            uint16_t left, right;
            uint32_t sec, len;
            memcpy(&left, &t[at], 2);
            memcpy(&right, &t[at + 2], 2);
            if (left == 0xFFFF && right == 0xFFFF) continue; // padding
            memcpy(&sec, &t[at + 4], 4);
            memcpy(&len, &t[at + 8], 4);
            uint8_t attr = t[at + 12], n = t[at + 13];
            if (at + 14 + n > size || !n) continue;
            std::string name((const char *)&t[at + 14], n);
            if (name.find_first_of("\\/:*?\"<>|") != std::string::npos || name == "." || name == "..") return false;
            Entry e{prefix + name, sec, len, (attr & 0x10) != 0};
            out.push_back(e);
            if (e.dir && !walk(sec, len, e.path + "\\", out, depth + 1)) return false;
            if (left) todo.push_back(left * 4u);
            if (right) todo.push_back(right * 4u);
        }
        return true;
    }
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t base_ = 0;
    uint32_t root_sector_ = 0, root_size_ = 0;
};

std::wstring widen_latin1(const std::string &s) { return std::wstring(s.begin(), s.end()); }

std::wstring parent_dir(const std::wstring &p)
{
    size_t cut = p.find_last_of(L"\\/");
    return cut == std::wstring::npos ? L"." : p.substr(0, cut);
}

bool file_exists(const std::wstring &p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool read_whole(const std::wstring &p, std::vector<uint8_t> &out)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart < (64ll << 20);
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}

bool make_dirs(const std::wstring &p)
{
    if (p.empty()) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    std::wstring up = parent_dir(p);
    if (up != p && up.size() > 2) make_dirs(up);
    return CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

bool dir_has_files(const std::wstring &p)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((p + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool any = false;
    do any = any || (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."));
    while (!any && FindNextFileW(h, &fd));
    FindClose(h);
    return any;
}

// ---- the window

enum { kIdIso = 101, kIdFolder, kIdQuit };

struct Ui {
    HWND wnd = nullptr, text = nullptr, status = nullptr, buttons[3] = {};
    HFONT font = nullptr;
    int choice = 0; // the button pressed (0: none yet)
    bool closed = false;
};
Ui g_ui;

LRESULT CALLBACK wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_COMMAND:
        if (LOWORD(wp) >= kIdIso && LOWORD(wp) <= kIdQuit) g_ui.choice = LOWORD(wp);
        return 0;
    case WM_CLOSE:
        g_ui.closed = true;
        g_ui.choice = kIdQuit;
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    return DefWindowProcW(w, m, wp, lp);
}

void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (!IsDialogMessageW(g_ui.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

void set_status(const std::wstring &s)
{
    SetWindowTextW(g_ui.status, s.c_str());
    UpdateWindow(g_ui.status);
    pump();
}

void enable_buttons(bool on)
{
    for (HWND b : g_ui.buttons) EnableWindow(b, on);
}

bool create_window()
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"BlackSetup";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    HDC sdc = GetDC(nullptr); // the system DPI (the process is DPI-aware)
    UINT dpi = (UINT)GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(nullptr, sdc);
    auto px = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
    NONCLIENTMETRICSW ncm = {sizeof ncm};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_ui.font = CreateFontIndirectW(&ncm.lfMessageFont);
    RECT r = {0, 0, px(520), px(250)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    int w = r.right - r.left, h = r.bottom - r.top;
    g_ui.wnd = CreateWindowExW(0, wc.lpszClassName, L"BLACK - setup", style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                               (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    if (!g_ui.wnd) return false;
    auto add = [&](const wchar_t *cls, const wchar_t *text, DWORD st, int x, int y, int cw, int ch, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | st, px(x), px(y), px(cw), px(ch), g_ui.wnd,
                                 (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)g_ui.font, TRUE);
        return c;
    };
    g_ui.text = add(L"STATIC",
                    L"BLACK needs your own copy of the game.\n\nChoose your Xbox disc image (.iso) of BLACK (NTSC-U or PAL "
                    L"Europe), or a folder that already holds its extracted files (default.xbe). A disc image is "
                    L"extracted to a \"game\" folder beside the port.",
                    0, 20, 16, 480, 92, 0);
    g_ui.buttons[0] = add(L"BUTTON", L"Select disc image (.iso)...", WS_TABSTOP | BS_DEFPUSHBUTTON, 20, 120, 230, 32, kIdIso);
    g_ui.buttons[1] = add(L"BUTTON", L"Select extracted game folder...", WS_TABSTOP, 270, 120, 230, 32, kIdFolder);
    g_ui.buttons[2] = add(L"BUTTON", L"Quit", WS_TABSTOP, 400, 205, 100, 28, kIdQuit);
    g_ui.status = add(L"STATIC", L"", 0, 20, 165, 480, 36, 0);
    ShowWindow(g_ui.wnd, SW_SHOW);
    SetForegroundWindow(g_ui.wnd);
    return true;
}

// a file or folder picker; empty if cancelled
std::wstring pick(bool folder)
{
    std::wstring out;
    IFileOpenDialog *dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    DWORD opt = 0;
    dlg->GetOptions(&opt);
    dlg->SetOptions(opt | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    if (folder) dlg->SetTitle(L"The folder with BLACK's files (default.xbe)");
    else {
        const COMDLG_FILTERSPEC types[] = {{L"Xbox disc images (*.iso, *.xiso)", L"*.iso;*.xiso"}, {L"All files", L"*.*"}};
        dlg->SetFileTypes(2, types);
        dlg->SetTitle(L"Your BLACK disc image");
    }
    IShellItem *item = nullptr;
    if (SUCCEEDED(dlg->Show(g_ui.wnd)) && SUCCEEDED(dlg->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            out = p;
            CoTaskMemFree(p);
        }
        item->Release();
    }
    dlg->Release();
    return out;
}

void error_box(const std::wstring &text) { MessageBoxW(g_ui.wnd, text.c_str(), L"BLACK - setup", MB_OK | MB_ICONWARNING); }

std::wstring check_build(const std::vector<uint8_t> &xbe, const Verify &verify)
{
    std::string hash;
    std::string name = verify(xbe, &hash);
    if (!name.empty()) return L"";
    return L"This copy of default.xbe is not one of the builds the port supports (NTSC-U or PAL Europe).\n\nIts SHA-256 is " +
           std::wstring(hash.begin(), hash.end()) + L".";
}

bool from_folder(const std::wstring &dir, const Verify &verify)
{
    std::vector<uint8_t> xbe;
    if (!read_whole(dir + L"\\default.xbe", xbe)) {
        error_box(L"There is no default.xbe in this folder. Choose the folder that holds the game's extracted files.");
        return false;
    }
    std::wstring bad = check_build(xbe, verify);
    if (!bad.empty()) {
        error_box(bad);
        return false;
    }
    return true;
}

bool extract(const std::wstring &iso_file, const std::wstring &port_dir, const Verify &verify, std::wstring &game_dir)
{
    Iso iso;
    std::wstring err;
    set_status(L"Reading the disc image...");
    if (!iso.open(iso_file, err)) {
        error_box(err);
        return false;
    }
    std::vector<Entry> files;
    if (!iso.list(files)) {
        error_box(L"The disc image's file system could not be read (the image may be damaged).");
        return false;
    }
    const Entry *xe = nullptr;
    uint64_t total = 0;
    for (const Entry &e : files) {
        if (!e.dir) total += e.size;
        if (!e.dir && _stricmp(e.path.c_str(), "default.xbe") == 0) xe = &e;
    }
    if (!xe || xe->size > (64u << 20)) {
        error_box(L"This disc image has no default.xbe: it is not an Xbox game disc.");
        return false;
    }
    std::vector<uint8_t> xbe(xe->size);
    if (!iso.read((uint64_t)xe->sector * kSector, xbe.data(), xe->size)) {
        error_box(L"default.xbe could not be read from the disc image.");
        return false;
    }
    std::wstring bad = check_build(xbe, verify);
    if (!bad.empty()) {
        error_box(bad);
        return false;
    }
    // where to: "game" beside the port folder, unless that already holds something else
    game_dir = parent_dir(port_dir) + L"\\game";
    if (dir_has_files(game_dir)) {
        std::vector<uint8_t> have;
        if (read_whole(game_dir + L"\\default.xbe", have) && have == xbe) {
            if (MessageBoxW(g_ui.wnd, (L"The game is already extracted in\n" + game_dir + L"\n\nUse it? (No extracts it again.)").c_str(),
                            L"BLACK - setup", MB_YESNO | MB_ICONQUESTION) == IDYES)
                return true;
        } else {
            error_box(L"The folder " + game_dir + L" already holds other files. Choose an empty folder for the game.");
            std::wstring other = pick(true);
            if (other.empty()) return false;
            game_dir = other;
            if (dir_has_files(game_dir) &&
                MessageBoxW(g_ui.wnd, L"This folder is not empty. Extract the game into it anyway?", L"BLACK - setup",
                            MB_YESNO | MB_ICONQUESTION) != IDYES)
                return false;
        }
    }
    if (!make_dirs(game_dir)) {
        error_box(L"The folder " + game_dir + L" cannot be created.");
        return false;
    }
    std::vector<uint8_t> buf(4u << 20);
    uint64_t done = 0;
    DWORD last = 0;
    for (const Entry &e : files) {
        std::wstring out = game_dir + L"\\" + widen_latin1(e.path);
        if (e.dir) {
            if (!make_dirs(out)) {
                error_box(L"The folder " + out + L" cannot be created.");
                return false;
            }
            continue;
        }
        HANDLE h = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            error_box(L"The file " + out + L" cannot be written (is the disk full or the folder read-only?).");
            return false;
        }
        bool ok = true;
        for (uint32_t at = 0; ok && at < e.size;) {
            uint32_t n = std::min<uint32_t>((uint32_t)buf.size(), e.size - at);
            DWORD put = 0;
            ok = iso.read((uint64_t)e.sector * kSector + at, buf.data(), n) && WriteFile(h, buf.data(), n, &put, nullptr) && put == n;
            at += n;
            done += n;
            if (GetTickCount() - last > 100) {
                last = GetTickCount();
                wchar_t s[160];
                swprintf(s, 160, L"Extracting the game... %llu of %llu MB", (unsigned long long)(done >> 20),
                         (unsigned long long)(total >> 20));
                set_status(s);
                if (g_ui.closed) ok = false;
            }
        }
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(out.c_str());
            if (!g_ui.closed) error_box(L"Extracting " + widen_latin1(e.path) + L" failed (read or write error).");
            return false;
        }
    }
    return true;
}

} // namespace

std::wstring saved_game_dir(const std::wstring &port_dir)
{
    FILE *f = nullptr;
    if (_wfopen_s(&f, (port_dir + L"\\black.ini").c_str(), L"rb") || !f) return L"";
    char line[1024];
    std::wstring out;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "game_path", 9)) continue;
        const char *v = strchr(line, '=');
        if (!v) continue;
        std::string s = v + 1;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
        size_t start = s.find_first_not_of(" \t");
        s = start == std::string::npos ? "" : s.substr(start);
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        out.assign(n, L'\0');
        if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    }
    fclose(f);
    return out;
}

bool run(const std::wstring &port_dir, const Verify &verify, std::wstring &game_dir)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (!create_window()) return false;
    bool ok = false;
    while (!ok) {
        g_ui.choice = 0;
        enable_buttons(true);
        set_status(L"");
        while (!g_ui.choice) {
            MSG msg;
            if (GetMessageW(&msg, nullptr, 0, 0) <= 0) {
                g_ui.choice = kIdQuit;
                break;
            }
            if (!IsDialogMessageW(g_ui.wnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (g_ui.choice == kIdQuit) break;
        enable_buttons(false);
        if (g_ui.choice == kIdIso) {
            std::wstring iso = pick(false);
            if (!iso.empty()) ok = extract(iso, port_dir, verify, game_dir);
        } else {
            std::wstring dir = pick(true);
            if (!dir.empty() && from_folder(dir, verify)) {
                game_dir = dir;
                ok = true;
            }
        }
        if (g_ui.closed) break;
    }
    if (ok) set_status(L"Done. Starting the game...");
    DestroyWindow(g_ui.wnd);
    if (g_ui.font) DeleteObject(g_ui.font);
    pump();
    CoUninitialize(); // the game's threads set up COM their own way
    return ok;
}

} // namespace setup
