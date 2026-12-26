// The game's own icon, taken from the player's default.xbe at run time: the title image the Xbox dashboard shows
// ($$XTIMAGE, an XPR0 resource holding one DXT1/3/5 texture; tools/xbe_images.py does the same offline). It becomes the
// game window's icon, and port\black.ico (written once) for the Start-menu and desktop shortcuts that start this
// black.exe. The release itself carries none of the game's artwork; black.exe's own icon is the port's.
#include "game_icon.h"

#include "common.h"
#include "xbe.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace gameicon {
namespace {

HICON g_big, g_small;

void rgb565(uint16_t c, int *r, int *g, int *b)
{
    *r = (c >> 11) & 31;
    *g = (c >> 5) & 63;
    *b = c & 31;
    *r = *r << 3 | *r >> 2;
    *g = *g << 2 | *g >> 4;
    *b = *b << 3 | *b >> 2;
}

// one 4 x 4 block's colours (0xAARRGGBB); dxt1: the 3-colour + transparent mode applies
void color_block(const uint8_t *blk, bool dxt1, uint32_t out[16])
{
    uint16_t c0, c1;
    memcpy(&c0, blk, 2);
    memcpy(&c1, blk + 2, 2);
    int r[4], g[4], b[4], a[4] = {255, 255, 255, 255};
    rgb565(c0, &r[0], &g[0], &b[0]);
    rgb565(c1, &r[1], &g[1], &b[1]);
    if (c0 > c1 || !dxt1) {
        r[2] = (2 * r[0] + r[1]) / 3, g[2] = (2 * g[0] + g[1]) / 3, b[2] = (2 * b[0] + b[1]) / 3;
        r[3] = (r[0] + 2 * r[1]) / 3, g[3] = (g[0] + 2 * g[1]) / 3, b[3] = (b[0] + 2 * b[1]) / 3;
    } else {
        r[2] = (r[0] + r[1]) / 2, g[2] = (g[0] + g[1]) / 2, b[2] = (b[0] + b[1]) / 2;
        r[3] = g[3] = b[3] = a[3] = 0;
    }
    uint32_t bits;
    memcpy(&bits, blk + 4, 4);
    for (int i = 0; i < 16; i++) {
        int k = (bits >> (2 * i)) & 3;
        out[i] = (uint32_t)a[k] << 24 | (uint32_t)r[k] << 16 | (uint32_t)g[k] << 8 | (uint32_t)b[k];
    }
}

void alpha_block(const uint8_t *blk, bool dxt5, uint8_t out[16])
{
    if (!dxt5) {
        uint64_t bits;
        memcpy(&bits, blk, 8);
        for (int i = 0; i < 16; i++) out[i] = (uint8_t)(((bits >> (4 * i)) & 15) * 17);
        return;
    }
    int a0 = blk[0], a1 = blk[1], pal[8] = {a0, a1};
    if (a0 > a1)
        for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    else {
        for (int i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    memcpy(&bits, blk + 2, 6);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)pal[(bits >> (3 * i)) & 7];
}

// the title image as n x n pixels (0xAARRGGBB, top row first)
bool title_image(const Xbe &x, std::vector<uint32_t> &px, int &n)
{
    const XbeSection *s = x.section_named("$$XTIMAGE");
    if (!s || (size_t)s->raw_addr + s->raw_size > x.data.size() || s->raw_size < 32) return false;
    const uint8_t *xpr = x.data.data() + s->raw_addr;
    if (memcmp(xpr, "XPR0", 4)) return false;
    uint32_t header_size, data_off, fmt_word;
    memcpy(&header_size, xpr + 8, 4);
    memcpy(&data_off, xpr + 16, 4);
    memcpy(&fmt_word, xpr + 24, 4);
    uint32_t fmt = (fmt_word >> 8) & 0xFF, w = 1u << ((fmt_word >> 20) & 15), h = 1u << ((fmt_word >> 24) & 15);
    if ((fmt != 0x0C && fmt != 0x0E && fmt != 0x0F) || w != h || w < 16 || w > 512) return false;
    size_t bsize = fmt == 0x0C ? 8 : 16, need = (size_t)(w / 4) * (h / 4) * bsize;
    if ((size_t)header_size + data_off + need > s->raw_size) return false;
    const uint8_t *d = xpr + header_size + data_off;
    n = (int)w;
    px.assign((size_t)w * h, 0);
    for (uint32_t by = 0; by < h; by += 4)
        for (uint32_t bx = 0; bx < w; bx += 4, d += bsize) {
            uint32_t c[16];
            uint8_t a[16];
            if (fmt == 0x0C) color_block(d, true, c);
            else {
                color_block(d + 8, false, c);
                alpha_block(d, fmt == 0x0F, a);
                for (int i = 0; i < 16; i++) c[i] = (c[i] & 0xFFFFFF) | (uint32_t)a[i] << 24;
            }
            for (int i = 0; i < 16; i++) px[(size_t)(by + i / 4) * w + bx + i % 4] = c[i];
        }
    return true;
}

// area average, alpha-weighted, to s x s (n a multiple of s)
std::vector<uint32_t> downscale(const std::vector<uint32_t> &px, int n, int s)
{
    if (s == n) return px;
    std::vector<uint32_t> out((size_t)s * s);
    int k = n / s;
    for (int y = 0; y < s; y++)
        for (int x = 0; x < s; x++) {
            uint64_t acc[4] = {};
            for (int sy = y * k; sy < y * k + k; sy++)
                for (int sx = x * k; sx < x * k + k; sx++) {
                    uint32_t c = px[(size_t)sy * n + sx], a = c >> 24;
                    acc[0] += ((c >> 16) & 255) * a;
                    acc[1] += ((c >> 8) & 255) * a;
                    acc[2] += (c & 255) * a;
                    acc[3] += a;
                }
            uint32_t a = (uint32_t)acc[3];
            out[(size_t)y * s + x] =
                a ? (uint32_t)(a / (k * k)) << 24 | (uint32_t)(acc[0] / a) << 16 | (uint32_t)(acc[1] / a) << 8 | (uint32_t)(acc[2] / a) : 0;
        }
    return out;
}

// an icon image as in .ico files and icon resources: BITMAPINFOHEADER (height doubled), BGRA rows bottom-up, AND mask
std::vector<uint8_t> icon_blob(const std::vector<uint32_t> &img, int s)
{
    BITMAPINFOHEADER bih = {sizeof bih, s, 2 * s, 1, 32};
    std::vector<uint8_t> b(sizeof bih);
    memcpy(b.data(), &bih, sizeof bih);
    for (int y = s - 1; y >= 0; y--)
        for (int x = 0; x < s; x++) {
            uint32_t c = img[(size_t)y * s + x];
            uint8_t bgra[4] = {(uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16), (uint8_t)(c >> 24)};
            b.insert(b.end(), bgra, bgra + 4);
        }
    b.resize(b.size() + (size_t)((s + 31) / 32) * 4 * s, 0); // all transparent: 32-bit icons use the alpha
    return b;
}

std::wstring lower(std::wstring s)
{
    for (wchar_t &c : s) c = (wchar_t)towlower(c);
    return s;
}

// shortcuts in the Start menu's "BLACK PC port" folder and on the desktop that start this black.exe get the icon
void point_shortcuts(const std::wstring &ico)
{
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring self = lower(std::wstring(exe, n));
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int changed = 0;
    const KNOWNFOLDERID *folders[] = {&FOLDERID_Programs, &FOLDERID_Desktop};
    for (const KNOWNFOLDERID *id : folders) {
        PWSTR base = nullptr;
        if (FAILED(SHGetKnownFolderPath(*id, 0, nullptr, &base))) continue;
        std::wstring dir = base;
        CoTaskMemFree(base);
        if (id == &FOLDERID_Programs) dir += L"\\BLACK PC port"; // the installer's Start-menu folder
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*.lnk").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring lnk = dir + L"\\" + fd.cFileName;
            IShellLinkW *sl = nullptr;
            if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) continue;
            IPersistFile *pf = nullptr;
            wchar_t target[MAX_PATH] = L"";
            if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf))) && SUCCEEDED(pf->Load(lnk.c_str(), STGM_READWRITE)) &&
                SUCCEEDED(sl->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) && lower(target) == self &&
                SUCCEEDED(sl->SetIconLocation(ico.c_str(), 0)) && SUCCEEDED(pf->Save(lnk.c_str(), TRUE)))
                changed++;
            if (pf) pf->Release();
            sl->Release();
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (SUCCEEDED(co)) CoUninitialize();
    logf("icon: %d shortcut(s) now show the game's icon", changed);
}

} // namespace

void prepare(const Xbe &x, const std::wstring &port_dir)
{
    std::vector<uint32_t> px;
    int n = 0;
    if (!title_image(x, px, n)) {
        logf("icon: no title image in default.xbe");
        return;
    }
    const int sizes[] = {16, 24, 32, 48, 64, 128, 256};
    std::vector<std::pair<int, std::vector<uint8_t>>> blobs;
    for (int s : sizes)
        if (s <= n && n % s == 0) blobs.push_back({s, icon_blob(downscale(px, n, s), s)});
    for (auto &[s, b] : blobs) {
        if (s == 16) g_small = CreateIconFromResourceEx(b.data(), (DWORD)b.size(), TRUE, 0x00030000, 16, 16, 0);
        if (s == 32 || (s == 48 && !g_big)) g_big = CreateIconFromResourceEx(b.data(), (DWORD)b.size(), TRUE, 0x00030000, s, s, 0);
    }
    std::wstring ico = port_dir + L"\\black.ico";
    if (GetFileAttributesW(ico.c_str()) != INVALID_FILE_ATTRIBUTES) return; // written before (shortcuts pointed then)
    std::vector<uint8_t> f(6 + 16 * blobs.size());
    uint16_t head[3] = {0, 1, (uint16_t)blobs.size()};
    memcpy(f.data(), head, 6);
    uint32_t offset = (uint32_t)f.size();
    for (size_t i = 0; i < blobs.size(); i++) {
        int s = blobs[i].first;
        uint8_t e[16] = {(uint8_t)(s % 256), (uint8_t)(s % 256), 0, 0, 1, 0, 32, 0};
        uint32_t len = (uint32_t)blobs[i].second.size();
        memcpy(e + 8, &len, 4);
        memcpy(e + 12, &offset, 4);
        memcpy(&f[6 + 16 * i], e, 16);
        offset += len;
    }
    for (auto &[s, b] : blobs) f.insert(f.end(), b.begin(), b.end());
    HANDLE h = CreateFileW(ico.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = WriteFile(h, f.data(), (DWORD)f.size(), &put, nullptr) && put == f.size();
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(ico.c_str());
        return;
    }
    logf("icon: the game's title image (%dx%d) written to black.ico", n, n);
    point_shortcuts(ico);
}

HICON icon(bool big) { return big ? g_big : g_small; }

} // namespace gameicon
