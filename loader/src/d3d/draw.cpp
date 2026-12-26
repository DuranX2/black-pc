// Draw calls and state application. State lives in the Xbox arrays (render_state(), texture_state())
// because game code writes them directly; it is translated to D3D9 at each draw (with a cache of what
// was last sent).
#include "d3d/draw.h"

#include "d3d/blood_tex.h"
#include "d3d/compiler.h"
#include "d3d/device.h"
#include "d3d/dispatch.h"
#include "d3d/host.h"
#include "d3d/nv2a_vsh.h"
#include "d3d/pshader.h"
#include "d3d/pushbuf.h"
#include "d3d/state.h"
#include "d3d/vshader.h"
#include "fov.h"
#include "perf.h"

#include <intrin.h> // _AddressOfReturnAddress (VS 2022 does not bring it in through the other headers)
#include <wincodec.h>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace xd3d {

IDirect3DTexture9 *rt_texture_for(const PixelContainer *tex, uint32_t draw_serial, bool linear); // device.cpp
uint32_t g_draw_serial; // increments per draw (render-target snapshots are shared within a draw)
uint32_t backbuffer_data();
uint32_t depthbuffer_data();
// --debug-frame N[-M]: true while frame N (or any frame up to M) is being built
bool debug_frame_active()
{
    uint32_t f = g_frame_count + 1;
    if (!g_cfg.debug_frame) return false;
    return g_cfg.debug_frame_end ? (f >= g_cfg.debug_frame && f <= g_cfg.debug_frame_end) : f == g_cfg.debug_frame;
}

// ---- enum conversions ----

D3DCMPFUNC conv_cmp(uint32_t v) { return (v >= 0x200 && v <= 0x207) ? (D3DCMPFUNC)(v - 0x200 + 1) : D3DCMP_ALWAYS; }

D3DBLEND conv_blend(uint32_t v)
{
    switch (v) {
    case 0: return D3DBLEND_ZERO;
    case 1: return D3DBLEND_ONE;
    case 0x300: return D3DBLEND_SRCCOLOR;
    case 0x301: return D3DBLEND_INVSRCCOLOR;
    case 0x302: return D3DBLEND_SRCALPHA;
    case 0x303: return D3DBLEND_INVSRCALPHA;
    case 0x304: return D3DBLEND_DESTALPHA;
    case 0x305: return D3DBLEND_INVDESTALPHA;
    case 0x306: return D3DBLEND_DESTCOLOR;
    case 0x307: return D3DBLEND_INVDESTCOLOR;
    case 0x308: return D3DBLEND_SRCALPHASAT;
    case 0x8001: case 0x8003: return D3DBLEND_BLENDFACTOR;
    case 0x8002: case 0x8004: return D3DBLEND_INVBLENDFACTOR;
    default: return D3DBLEND_ONE;
    }
}

D3DBLENDOP conv_blendop(uint32_t v)
{
    switch (v) {
    case 0x800A: return D3DBLENDOP_SUBTRACT;
    case 0x800B: return D3DBLENDOP_REVSUBTRACT;
    case 0x8007: return D3DBLENDOP_MIN;
    case 0x8008: return D3DBLENDOP_MAX;
    default: return D3DBLENDOP_ADD;
    }
}

D3DSTENCILOP conv_stencilop(uint32_t v)
{
    switch (v) {
    case 0: return D3DSTENCILOP_ZERO;
    case 0x1E01: return D3DSTENCILOP_REPLACE;
    case 0x1E02: return D3DSTENCILOP_INCRSAT;
    case 0x1E03: return D3DSTENCILOP_DECRSAT;
    case 0x150A: return D3DSTENCILOP_INVERT;
    case 0x8507: return D3DSTENCILOP_INCR;
    case 0x8508: return D3DSTENCILOP_DECR;
    default: return D3DSTENCILOP_KEEP;
    }
}

D3DTEXTUREOP conv_texop(uint32_t v)
{
    static const D3DTEXTUREOP map[] = {
        D3DTOP_DISABLE, D3DTOP_DISABLE, D3DTOP_SELECTARG1, D3DTOP_SELECTARG2, D3DTOP_MODULATE, D3DTOP_MODULATE2X,
        D3DTOP_MODULATE4X, D3DTOP_ADD, D3DTOP_ADDSIGNED, D3DTOP_ADDSIGNED2X, D3DTOP_SUBTRACT, D3DTOP_ADDSMOOTH,
        D3DTOP_BLENDDIFFUSEALPHA, D3DTOP_BLENDCURRENTALPHA, D3DTOP_BLENDTEXTUREALPHA, D3DTOP_BLENDFACTORALPHA,
        D3DTOP_BLENDTEXTUREALPHAPM, D3DTOP_PREMODULATE, D3DTOP_MODULATEALPHA_ADDCOLOR, D3DTOP_MODULATECOLOR_ADDALPHA,
        D3DTOP_MODULATEINVALPHA_ADDCOLOR, D3DTOP_MODULATEINVCOLOR_ADDALPHA, D3DTOP_DOTPRODUCT3, D3DTOP_MULTIPLYADD,
        D3DTOP_LERP, D3DTOP_BUMPENVMAP, D3DTOP_BUMPENVMAPLUMINANCE};
    return v < sizeof map / sizeof map[0] ? map[v] : D3DTOP_MODULATE;
}

D3DTEXTUREADDRESS conv_address(uint32_t v)
{
    switch (v) {
    case 2: return D3DTADDRESS_MIRROR;
    case 3: case 5: return D3DTADDRESS_CLAMP;
    case 4: return D3DTADDRESS_BORDER;
    default: return D3DTADDRESS_WRAP;
    }
}

DWORD conv_colorwrite(uint32_t v)
{
    DWORD r = 0;
    if (v & 0x00010000) r |= D3DCOLORWRITEENABLE_RED;
    if (v & 0x00000100) r |= D3DCOLORWRITEENABLE_GREEN;
    if (v & 0x00000001) r |= D3DCOLORWRITEENABLE_BLUE;
    if (v & 0x01000000) r |= D3DCOLORWRITEENABLE_ALPHA;
    return r;
}

static D3DCULL conv_cull(uint32_t cull)
{
    if (cull == 0) return D3DCULL_NONE;
    return cull == 0x900 ? D3DCULL_CW : D3DCULL_CCW;
}

// ---- defaults (what the original CreateDevice sets up) ----

static float as_float(uint32_t v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static uint32_t f2u(float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

void init_default_states()
{
    uint32_t *rs = render_state();
    rs[XRS_ZFUNC] = 0x203;
    rs[XRS_ALPHAFUNC] = 0x207;
    rs[XRS_SRCBLEND] = 1;
    rs[XRS_DESTBLEND] = 0;
    rs[XRS_ZWRITEENABLE] = 1;
    rs[XRS_SHADEMODE] = 0x1D01;
    rs[XRS_COLORWRITEENABLE] = 0x01010101;
    rs[XRS_STENCILZFAIL] = rs[XRS_STENCILPASS] = rs[XRS_STENCILFAIL] = 0x1E00;
    rs[XRS_STENCILFUNC] = 0x207;
    rs[XRS_STENCILMASK] = rs[XRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    rs[XRS_BLENDOP] = 0x8006;
    rs[XRS_FOGEND] = f2u(1.0f);
    rs[XRS_FOGDENSITY] = f2u(1.0f);
    rs[XRS_LIGHTING] = 1;
    rs[XRS_LOCALVIEWER] = 1;
    rs[XRS_COLORVERTEX] = 1;
    rs[XRS_SPECULARMATERIALSOURCE] = 2;
    rs[XRS_DIFFUSEMATERIALSOURCE] = 1;
    rs[XRS_POINTSIZE] = f2u(1.0f);
    rs[XRS_FILLMODE] = rs[XRS_BACKFILLMODE] = 0x1B02;
    rs[XRS_ZENABLE] = 1;
    rs[XRS_FRONTFACE] = 0x900;
    rs[XRS_CULLMODE] = 0x901;
    rs[XRS_TEXTUREFACTOR] = 0xFFFFFFFF;
    rs[XRS_MULTISAMPLEMASK] = 0xFFFFFFFF;
    for (int s = 0; s < 4; s++) {
        uint32_t *ts = texture_state(s);
        ts[0] = ts[1] = ts[2] = 1;   // ADDRESSU/V/W = WRAP
        ts[3] = ts[4] = 2;           // MAG/MIN = LINEAR
        ts[5] = 0;                   // MIPFILTER = NONE
        ts[8] = 1;                   // MAXANISOTROPY
        ts[12] = s == 0 ? 4 : 1;     // COLOROP: MODULATE / DISABLE
        ts[14] = 2;                  // COLORARG1 = TEXTURE
        ts[15] = 1;                  // COLORARG2 = CURRENT
        ts[16] = s == 0 ? 2 : 1;     // ALPHAOP: SELECTARG1 / DISABLE
        ts[18] = 2;                  // ALPHAARG1 = TEXTURE
        ts[19] = 1;                  // ALPHAARG2 = CURRENT
        ts[20] = 1;                  // RESULTARG = CURRENT
        ts[28] = (uint32_t)s;        // TEXCOORDINDEX
    }
}

// ---- state application ----

namespace {

uint32_t g_rs_sent[XRS_MAX];
bool g_rs_valid[XRS_MAX];
uint32_t g_ts_sent[4][32];
bool g_ts_valid[4][32];
IDirect3DBaseTexture9 *g_tex_sent[4];

template <typename F> void on_change(uint32_t state, F apply)
{
    uint32_t v = render_state()[state];
    if (g_rs_valid[state] && g_rs_sent[state] == v) return;
    g_rs_valid[state] = true;
    g_rs_sent[state] = v;
    apply(v);
}

void apply_render_states(IDirect3DDevice9 *d)
{
    auto set = [&](D3DRENDERSTATETYPE s, DWORD v) { d->SetRenderState(s, v); };
    on_change(XRS_ZENABLE, [&](uint32_t v) { set(D3DRS_ZENABLE, v); });
    on_change(XRS_ZFUNC, [&](uint32_t v) { set(D3DRS_ZFUNC, conv_cmp(v)); });
    on_change(XRS_ZWRITEENABLE, [&](uint32_t v) { set(D3DRS_ZWRITEENABLE, v != 0); });
    on_change(XRS_ALPHATESTENABLE, [&](uint32_t v) { set(D3DRS_ALPHATESTENABLE, v != 0); });
    on_change(XRS_ALPHAFUNC, [&](uint32_t v) { set(D3DRS_ALPHAFUNC, conv_cmp(v)); });
    on_change(XRS_ALPHAREF, [&](uint32_t v) { set(D3DRS_ALPHAREF, v & 0xFF); });
    on_change(XRS_ALPHABLENDENABLE, [&](uint32_t v) { set(D3DRS_ALPHABLENDENABLE, v != 0); });
    on_change(XRS_SRCBLEND, [&](uint32_t v) { set(D3DRS_SRCBLEND, conv_blend(v)); });
    on_change(XRS_DESTBLEND, [&](uint32_t v) { set(D3DRS_DESTBLEND, conv_blend(v)); });
    on_change(XRS_BLENDOP, [&](uint32_t v) { set(D3DRS_BLENDOP, conv_blendop(v)); });
    on_change(XRS_BLENDCOLOR, [&](uint32_t v) { set(D3DRS_BLENDFACTOR, v); });
    on_change(XRS_DITHERENABLE, [&](uint32_t v) { set(D3DRS_DITHERENABLE, v != 0); });
    on_change(XRS_SHADEMODE, [&](uint32_t v) { set(D3DRS_SHADEMODE, v == 0x1D00 ? D3DSHADE_FLAT : D3DSHADE_GOURAUD); });
    on_change(XRS_COLORWRITEENABLE, [&](uint32_t v) { set(D3DRS_COLORWRITEENABLE, conv_colorwrite(v)); });
    on_change(XRS_STENCILENABLE, [&](uint32_t v) { set(D3DRS_STENCILENABLE, v != 0); });
    on_change(XRS_STENCILFUNC, [&](uint32_t v) { set(D3DRS_STENCILFUNC, conv_cmp(v)); });
    on_change(XRS_STENCILREF, [&](uint32_t v) { set(D3DRS_STENCILREF, v); });
    on_change(XRS_STENCILMASK, [&](uint32_t v) { set(D3DRS_STENCILMASK, v); });
    on_change(XRS_STENCILWRITEMASK, [&](uint32_t v) { set(D3DRS_STENCILWRITEMASK, v); });
    on_change(XRS_STENCILFAIL, [&](uint32_t v) { set(D3DRS_STENCILFAIL, conv_stencilop(v)); });
    on_change(XRS_STENCILZFAIL, [&](uint32_t v) { set(D3DRS_STENCILZFAIL, conv_stencilop(v)); });
    on_change(XRS_STENCILPASS, [&](uint32_t v) { set(D3DRS_STENCILPASS, conv_stencilop(v)); });
    on_change(XRS_CULLMODE, [&](uint32_t v) { set(D3DRS_CULLMODE, conv_cull(v)); });
    on_change(XRS_FILLMODE, [&](uint32_t v) {
        set(D3DRS_FILLMODE, v == 0x1B00 ? D3DFILL_POINT : v == 0x1B01 ? D3DFILL_WIREFRAME : D3DFILL_SOLID);
    });
    on_change(XRS_FOGENABLE, [&](uint32_t v) { set(D3DRS_FOGENABLE, v != 0); });
    on_change(XRS_FOGSTART, [&](uint32_t v) { set(D3DRS_FOGSTART, v); });
    on_change(XRS_FOGEND, [&](uint32_t v) { set(D3DRS_FOGEND, v); });
    on_change(XRS_FOGDENSITY, [&](uint32_t v) { set(D3DRS_FOGDENSITY, v); });
    on_change(XRS_FOGCOLOR, [&](uint32_t v) { set(D3DRS_FOGCOLOR, v); });
    on_change(XRS_RANGEFOGENABLE, [&](uint32_t v) { set(D3DRS_RANGEFOGENABLE, v != 0); });
    on_change(XRS_LIGHTING, [&](uint32_t v) { set(D3DRS_LIGHTING, v != 0); });
    on_change(XRS_SPECULARENABLE, [&](uint32_t v) { set(D3DRS_SPECULARENABLE, v != 0); });
    on_change(XRS_LOCALVIEWER, [&](uint32_t v) { set(D3DRS_LOCALVIEWER, v != 0); });
    on_change(XRS_COLORVERTEX, [&](uint32_t v) { set(D3DRS_COLORVERTEX, v != 0); });
    on_change(XRS_SPECULARMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_SPECULARMATERIALSOURCE, v); });
    on_change(XRS_DIFFUSEMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_DIFFUSEMATERIALSOURCE, v); });
    on_change(XRS_AMBIENTMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_AMBIENTMATERIALSOURCE, v); });
    on_change(XRS_EMISSIVEMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_EMISSIVEMATERIALSOURCE, v); });
    on_change(XRS_AMBIENT, [&](uint32_t v) { set(D3DRS_AMBIENT, v); });
    on_change(XRS_NORMALIZENORMALS, [&](uint32_t v) { set(D3DRS_NORMALIZENORMALS, v != 0); });
    on_change(XRS_TEXTUREFACTOR, [&](uint32_t v) { set(D3DRS_TEXTUREFACTOR, v); });
    on_change(XRS_POINTSIZE, [&](uint32_t v) { set(D3DRS_POINTSIZE, v); });
}

template <typename F> void ts_on_change(int s, int t, F apply)
{
    uint32_t v = texture_state(s)[t];
    if (g_ts_valid[s][t] && g_ts_sent[s][t] == v) return;
    g_ts_valid[s][t] = true;
    g_ts_sent[s][t] = v;
    apply(v);
}

// ---- Texture replacements (port folder fx_textures\<hash>.png, the hash as the F8 log prints it, 16 hex digits;
// any size, with alpha): drawn in place of the game's texture with that top mip level. Re-read when a file in the
// folder is added, removed or changed (checked every 60 frames). For the effect textures (DXT1 / DXT3 / DXT5).
uint64_t texture_hash(const Resource *r);

struct FxTexture {
    std::wstring file;
    IDirect3DTexture9 *tex = nullptr; // loaded on first use; kept when the folder is re-read (stages may hold it)
    bool tried = false;
};
std::unordered_map<uint64_t, FxTexture> g_fx_textures;
// host texture -> its replacement (null: none), so a texture is hashed once, not every draw. Checked against the
// texture's address, format and first bytes: a host texture's pointer can come back for another texture (a new level).
struct FxTextureFor {
    IDirect3DTexture9 *rep;
    uint32_t data, format;
    uint8_t head[32];
};
std::unordered_map<IDirect3DBaseTexture9 *, FxTextureFor> g_fx_texture_for;

// n bytes from p into out; false if the memory cannot be read. No C++ objects here (__try).
bool copy_guest_bytes(const uint8_t *p, uint32_t n, uint8_t *out)
{
    __try {
        memcpy(out, p, n);
        return true;
    } __except (1) {
        return false;
    }
}

// fx_textures\*.png as a signature (names, sizes, times): a change re-reads the folder
std::wstring fx_texture_dir() { return g_cfg.port_dir.empty() ? L"fx_textures" : g_cfg.port_dir + L"\\fx_textures"; }

void fx_textures_rescan()
{
    static uint32_t s_checked = ~0u;
    static std::wstring s_sig = L"?";
    uint32_t f = g_frame_count.load();
    if (s_checked != ~0u && f - s_checked < 60) return;
    s_checked = f;
    std::wstring dir = fx_texture_dir(), sig;
    std::vector<std::pair<uint64_t, std::wstring>> found;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.png").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t buf[96];
            swprintf(buf, 96, L"%ls %u %u %u;", fd.cFileName, fd.nFileSizeLow, fd.ftLastWriteTime.dwLowDateTime,
                     fd.ftLastWriteTime.dwHighDateTime);
            sig += buf;
            unsigned long long hash = 0;
            if (wcslen(fd.cFileName) >= 16 && swscanf(fd.cFileName, L"%16llx", &hash) == 1 && hash)
                found.push_back({hash, dir + L"\\" + fd.cFileName});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (sig == s_sig) return;
    s_sig = sig;
    for (auto &e : g_fx_textures) e.second.tried = true; // old entries stay alive but unused
    std::unordered_map<uint64_t, FxTexture> next;
    for (auto &fh : found) next[fh.first].file = fh.second;
    for (auto &e : g_fx_textures)
        if (e.second.tex) next[0x8000000000000000ull ^ (uintptr_t)e.second.tex].tex = e.second.tex; // keep alive
    g_fx_textures.swap(next);
    g_fx_texture_for.clear();
    logf("[fxtex] fx_textures: %zu replacement textures", found.size());
}

// Pixels (0xAARRGGBB, rows top to bottom) as a managed A8R8G8B8 texture with a full box-filtered mip chain, or null.
IDirect3DTexture9 *texture_from_pixels(IDirect3DDevice9 *d, UINT w, UINT h, std::vector<uint32_t> px)
{
    IDirect3DTexture9 *t = nullptr;
    if (FAILED(d->CreateTexture(w, h, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
    for (DWORD lv = 0; lv < t->GetLevelCount(); lv++) {
        D3DLOCKED_RECT lr;
        if (FAILED(t->LockRect(lv, &lr, nullptr, 0))) break;
        for (UINT y = 0; y < h; y++) memcpy((uint8_t *)lr.pBits + (size_t)y * lr.Pitch, &px[(size_t)y * w], w * 4);
        t->UnlockRect(lv);
        if (w == 1 && h == 1) break;
        UINT nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1; // the next level: 2x2 averages (edges clamped)
        std::vector<uint32_t> n((size_t)nw * nh);
        for (UINT y = 0; y < nh; y++)
            for (UINT x = 0; x < nw; x++) {
                uint32_t sum[4] = {0, 0, 0, 0};
                for (UINT k = 0; k < 4; k++) {
                    UINT sx = std::min(w - 1, 2 * x + (k & 1)), sy = std::min(h - 1, 2 * y + (k >> 1));
                    uint32_t c = px[(size_t)sy * w + sx];
                    for (int b = 0; b < 4; b++) sum[b] += (c >> (8 * b)) & 0xFF;
                }
                uint32_t c = 0;
                for (int b = 0; b < 4; b++) c |= ((sum[b] + 2) / 4) << (8 * b);
                n[(size_t)y * nw + x] = c;
            }
        px.swap(n);
        w = nw;
        h = nh;
    }
    return t;
}

// A PNG as a managed A8R8G8B8 texture with a full box-filtered mip chain, or null.
IDirect3DTexture9 *load_png_texture(IDirect3DDevice9 *d, const std::wstring &file)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory *f = nullptr;
    IWICBitmapDecoder *dec = nullptr;
    IWICBitmapFrameDecode *fr = nullptr;
    IWICFormatConverter *cv = nullptr;
    UINT w = 0, h = 0;
    std::vector<uint32_t> px;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                 WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(cv->GetSize(&w, &h)) && w && h && w <= 4096 && h <= 4096) {
        px.resize((size_t)w * h);
        if (FAILED(cv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE *)px.data()))) px.clear();
    }
    if (cv) cv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    if (px.empty()) {
        logf("[fxtex] could not read %ls", file.c_str());
        return nullptr;
    }
    IDirect3DTexture9 *t = texture_from_pixels(d, w, h, std::move(px));
    if (t) logf("[fxtex] loaded %ls", file.c_str());
    return t;
}

// ---- Blood (PC SETTINGS > BLOOD; black.ini blood_style, blood_amount, blood_colour, blood_stains): the debris of
// bullet hits on enemies (texture clothbits) as blood. A file in fx_textures\ or a line in fx_tint.txt for this hash
// takes the place of the built-in texture or colour.
constexpr uint64_t kBloodTextureHash = 0x8eb857a9d146436cull; // clothbits
IDirect3DTexture9 *g_blood_tex[3]; // the built-in particle textures by style (d3d/blood_tex.cpp), made on first use

IDirect3DTexture9 *blood_texture(IDirect3DDevice9 *d, int style)
{
    if (style < 1 || style > 2) return nullptr;
    if (!g_blood_tex[style]) g_blood_tex[style] = texture_from_pixels(d, 128, 128, style == 1 ? bloodtex::mist(128) : bloodtex::drops(128));
    return g_blood_tex[style];
}

// The replacement for the game texture r (host copy t), or null.
IDirect3DTexture9 *fx_texture_replacement(IDirect3DDevice9 *d, Resource *r, IDirect3DBaseTexture9 *t)
{
    fx_textures_rescan();
    if (!t) return nullptr;
    static int s_style = -1;
    if (g_cfg.blood_style != s_style) { // BLOOD changed: textures are looked up again
        s_style = g_cfg.blood_style;
        g_fx_texture_for.clear();
    }
    if (g_fx_textures.empty() && !s_style) return nullptr;
    const PixelContainer *pc = (const PixelContainer *)r;
    FxTextureFor key = {nullptr, pc->Data, pc->Format, {}};
    if (!copy_guest_bytes((const uint8_t *)phys_to_virt(pc->Data), sizeof key.head, key.head)) return nullptr;
    auto it = g_fx_texture_for.find(t);
    if (it != g_fx_texture_for.end() && it->second.data == key.data && it->second.format == key.format &&
        !memcmp(it->second.head, key.head, sizeof key.head))
        return it->second.rep;
    IDirect3DTexture9 *rep = nullptr;
    uint64_t hash = texture_hash(r);
    auto e = g_fx_textures.find(hash);
    if (e != g_fx_textures.end() && !e->second.file.empty()) {
        if (!e->second.tried) {
            e->second.tried = true;
            e->second.tex = load_png_texture(d, e->second.file);
        }
        rep = e->second.tex;
    } else if (hash == kBloodTextureHash) {
        rep = blood_texture(d, s_style);
    }
    key.rep = rep;
    g_fx_texture_for[t] = key;
    return rep;
}

void apply_texture_stages(IDirect3DDevice9 *d, bool fixed_function_pixels)
{
    for (int s = 0; s < 4; s++) {
        IDirect3DBaseTexture9 *t = nullptr;
        if (Resource *r = g_st.textures[s]) {
            const uint32_t *ts = texture_state(s); // MAGFILTER 3, MINFILTER 4: 2 = LINEAR and up
            t = rt_texture_for((const PixelContainer *)r, g_draw_serial, ts[3] >= 2 || ts[4] >= 2);
            if (debug_frame_active() && (r->Data == backbuffer_data() || r->Data == depthbuffer_data() || t)) {
                uint32_t w, h, dd, l;
                pixel_container_dims((PixelContainer *)r, &w, &h, &dd, &l);
                logf("[rt] frame %u: stage %d samples %s (texture %p data 0x%08x %ux%u fmt 0x%x)", g_frame_count.load(), s,
                     r->Data == backbuffer_data() ? "the BACK BUFFER" : r->Data == depthbuffer_data() ? "the DEPTH BUFFER" : "a render target",
                     r, r->Data, w, h, (((PixelContainer *)r)->Format >> FMT_FORMAT_SHIFT) & 0xFF);
            }
            if (!t) {
                t = host_texture(r, g_st.palettes[s]);
                if (IDirect3DTexture9 *rep = fx_texture_replacement(d, r, t)) t = rep;
            }
        }
        if (t != g_tex_sent[s]) {
            d->SetTexture(s, t);
            g_tex_sent[s] = t;
        }
        ts_on_change(s, 0, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSU, conv_address(v)); });
        ts_on_change(s, 1, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSV, conv_address(v)); });
        ts_on_change(s, 2, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSW, conv_address(v)); });
        ts_on_change(s, 3, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAGFILTER, v > 3 ? D3DTEXF_LINEAR : v); });
        ts_on_change(s, 4, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MINFILTER, v > 3 ? D3DTEXF_LINEAR : v); });
        ts_on_change(s, 5, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MIPFILTER, v > 2 ? D3DTEXF_LINEAR : v); });
        ts_on_change(s, 6, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, v); });
        ts_on_change(s, 7, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, v); });
        ts_on_change(s, 8, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, v ? v : 1); });
        ts_on_change(s, 29, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_BORDERCOLOR, v); });
        if (!fixed_function_pixels) continue;
        ts_on_change(s, 12, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLOROP, conv_texop(v)); });
        ts_on_change(s, 13, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG0, v); });
        ts_on_change(s, 14, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG1, v); });
        ts_on_change(s, 15, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG2, v); });
        ts_on_change(s, 16, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAOP, conv_texop(v)); });
        ts_on_change(s, 17, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG0, v); });
        ts_on_change(s, 18, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG1, v); });
        ts_on_change(s, 19, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG2, v); });
        ts_on_change(s, 20, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_RESULTARG, v); });
        ts_on_change(s, 21, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, v); });
        ts_on_change(s, 28, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, v); });
    }
}

// A pixel shader that failed to translate: approximate with "texture stage 0 modulated by diffuse".
void apply_pixel_shader_fallback(IDirect3DDevice9 *d)
{
    static bool noted;
    if (!noted) {
        noted = true;
        logf("[d3d] note: untranslatable pixel shader drawn as texture x diffuse");
    }
    bool tex = g_tex_sent[0] != nullptr;
    d->SetTextureStageState(0, D3DTSS_COLOROP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    // the stage-state cache no longer matches what the device has
    for (int s = 0; s < 2; s++)
        for (int t = 12; t < 21; t++) g_ts_valid[s][t] = false;
}

uint32_t fvf_stride(uint32_t fvf)
{
    uint32_t n = 0;
    switch (fvf & D3DFVF_POSITION_MASK) {
    case D3DFVF_XYZ: n = 12; break;
    case D3DFVF_XYZRHW: n = 16; break;
    case D3DFVF_XYZB1: n = 16; break;
    case D3DFVF_XYZB2: n = 20; break;
    case D3DFVF_XYZB3: n = 24; break;
    case D3DFVF_XYZB4: n = 28; break;
    case D3DFVF_XYZB5: n = 32; break;
    }
    if (fvf & D3DFVF_NORMAL) n += 12;
    if (fvf & D3DFVF_PSIZE) n += 4;
    if (fvf & D3DFVF_DIFFUSE) n += 4;
    if (fvf & D3DFVF_SPECULAR) n += 4;
    uint32_t tc = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < tc; i++) {
        static const uint32_t sizes[4] = {8, 12, 16, 4};
        n += sizes[(fvf >> (16 + 2 * i)) & 3];
    }
    return n;
}

struct Prim {
    D3DPRIMITIVETYPE type;
    uint32_t count;     // primitives
    bool quads;         // QUADLIST: needs index expansion
};

Prim conv_prim(uint32_t xprim, uint32_t verts)
{
    switch (xprim) {
    case XPT_POINTLIST: return {D3DPT_POINTLIST, verts, false};
    case XPT_LINELIST: return {D3DPT_LINELIST, verts / 2, false};
    case XPT_LINELOOP: case XPT_LINESTRIP: return {D3DPT_LINESTRIP, verts > 1 ? verts - 1 : 0, false};
    case XPT_TRIANGLELIST: return {D3DPT_TRIANGLELIST, verts / 3, false};
    case XPT_TRIANGLESTRIP: case XPT_QUADSTRIP: return {D3DPT_TRIANGLESTRIP, verts > 2 ? verts - 2 : 0, false};
    case XPT_TRIANGLEFAN: case XPT_POLYGON: return {D3DPT_TRIANGLEFAN, verts > 2 ? verts - 2 : 0, false};
    case XPT_QUADLIST: return {D3DPT_TRIANGLELIST, verts / 4 * 2, true};
    default: return {D3DPT_TRIANGLELIST, 0, false};
    }
}

std::vector<uint16_t> g_quad_indices;
std::vector<uint16_t> g_tmp_indices;

const uint16_t *quad_indices(uint32_t quads)
{
    if (g_quad_indices.size() < quads * 6) {
        g_quad_indices.resize(quads * 6);
        for (uint32_t q = 0; q < quads; q++) {
            uint16_t b = (uint16_t)(q * 4);
            uint16_t *p = &g_quad_indices[q * 6];
            p[0] = b; p[1] = b + 1; p[2] = b + 2; p[3] = b; p[4] = b + 2; p[5] = b + 3;
        }
    }
    return g_quad_indices.data();
}

// ---- programmable vertex path: Xbox elements -> one float4 per register ----

// Decode one Xbox D3DVSDT_* element to float4 (missing components default to 0,0,0,1).
void decode_element(uint8_t t, const uint8_t *p, float *o)
{
    o[0] = o[1] = o[2] = 0.0f;
    o[3] = 1.0f;
    uint32_t n = t >> 4;
    auto sext = [](uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); };
    switch (t & 0xF) {
    case 0x2: // FLOATn (0x72 = FLOAT2H: x, y, w)
        if (t == 0x72) {
            memcpy(o, p, 8);
            memcpy(&o[3], p + 8, 4);
        } else if (n >= 1 && n <= 4) {
            memcpy(o, p, n * 4);
        }
        break;
    case 0x0: // D3DCOLOR (ARGB dword) -> RGBA
        if (t == 0x40) {
            uint32_t c;
            memcpy(&c, p, 4);
            o[0] = ((c >> 16) & 255) / 255.0f;
            o[1] = ((c >> 8) & 255) / 255.0f;
            o[2] = (c & 255) / 255.0f;
            o[3] = (c >> 24) / 255.0f;
        }
        break;
    case 0x5: // SHORTn
        for (uint32_t i = 0; i < n; i++) o[i] = (float)((const int16_t *)p)[i];
        break;
    case 0x1: // NORMSHORTn
        for (uint32_t i = 0; i < n; i++) o[i] = ((const int16_t *)p)[i] / 32767.0f;
        break;
    case 0x4: // PBYTEn (unsigned normalized)
        for (uint32_t i = 0; i < n; i++) o[i] = p[i] / 255.0f;
        break;
    case 0x6: { // NORMPACKED3: 11:11:10 signed normalized
        uint32_t v;
        memcpy(&v, p, 4);
        o[0] = sext(v & 0x7FF, 11) / 1023.0f;
        o[1] = sext((v >> 11) & 0x7FF, 11) / 1023.0f;
        o[2] = sext(v >> 22, 10) / 511.0f;
        break;
    }
    }
}

// Decode `count` elements of one type, `sstride` bytes apart, into float4s `ostride` floats apart.
void decode_run(uint8_t t, const uint8_t *p, uint32_t sstride, float *o, uint32_t ostride, uint32_t count)
{
    switch (t) {
    case 0x12: // FLOAT1
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            o[0] = *(const float *)p;
            o[1] = o[2] = 0.0f;
            o[3] = 1.0f;
        }
        return;
    case 0x22: // FLOAT2
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = 0.0f;
            o[3] = 1.0f;
        }
        return;
    case 0x32: // FLOAT3
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = f[2];
            o[3] = 1.0f;
        }
        return;
    case 0x42: // FLOAT4
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = f[2];
            o[3] = f[3];
        }
        return;
    case 0x40: // D3DCOLOR (ARGB) -> RGBA
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            uint32_t c = *(const uint32_t *)p;
            constexpr float k = 1.0f / 255.0f;
            o[0] = ((c >> 16) & 255) * k;
            o[1] = ((c >> 8) & 255) * k;
            o[2] = (c & 255) * k;
            o[3] = (c >> 24) * k;
        }
        return;
    case 0x16: // NORMPACKED3: 11:11:10 signed normalized
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            uint32_t c = *(const uint32_t *)p;
            o[0] = ((int32_t)(c << 21) >> 21) * (1.0f / 1023.0f);
            o[1] = ((int32_t)(c << 10) >> 21) * (1.0f / 1023.0f);
            o[2] = ((int32_t)c >> 22) * (1.0f / 511.0f);
            o[3] = 1.0f;
        }
        return;
    default:
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) decode_element(t, p, o);
    }
}

std::vector<float> g_conv; // only grows: a resize per draw zero-filled it every time
std::unordered_map<const VertexShader *, IDirect3DVertexDeclaration9 *> g_decls;
IDirect3DVertexDeclaration9 *g_decl_imm16; // immediate mode: all 16 attributes

IDirect3DVertexDeclaration9 *decl_for(const VertexShader *vs)
{
    auto it = g_decls.find(vs);
    if (it != g_decls.end()) return it->second;
    D3DVERTEXELEMENT9 el[33];
    uint32_t n = 0, seen = 0;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        uint8_t reg = vs->elements[i].reg;
        if (seen & (1u << reg)) continue;
        seen |= 1u << reg;
        el[n] = {0, (WORD)(16 * i), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, reg};
        n++;
    }
    el[n] = D3DDECL_END();
    IDirect3DVertexDeclaration9 *d = nullptr;
    if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[d3d] CreateVertexDeclaration failed for shader %p", vs);
    g_decls[vs] = d;
    return d;
}

IDirect3DVertexDeclaration9 *decl_imm16()
{
    if (!g_decl_imm16) {
        D3DVERTEXELEMENT9 el[17];
        for (BYTE i = 0; i < 16; i++) el[i] = {0, (WORD)(16 * i), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, i};
        el[16] = D3DDECL_END();
        host3d::dev()->CreateVertexDeclaration(el, &g_decl_imm16);
    }
    return g_decl_imm16;
}

// Immediate-mode vertices hold all 16 attribute slots as float4 (256 bytes), but D3D9 vertex strides go up to
// 255: Intel's driver overran its vertex buffer with 256 (a laptop crashed at the start of the first level in
// DrawPrimitiveUP). Draws send only the slots the game wrote or the shader declares, with a declaration per set.
std::unordered_map<uint32_t, IDirect3DVertexDeclaration9 *> g_decl_imm;
std::vector<float> g_imm_pack;

IDirect3DVertexDeclaration9 *decl_imm(uint32_t mask)
{
    IDirect3DVertexDeclaration9 *&d = g_decl_imm[mask];
    if (!d) {
        D3DVERTEXELEMENT9 el[17];
        BYTE n = 0;
        for (BYTE i = 0; i < 16; i++)
            if (mask & (1u << i)) {
                el[n] = {0, (WORD)(16 * n), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, i};
                n++;
            }
        el[n] = D3DDECL_END();
        if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[d3d] CreateVertexDeclaration failed for immediate mask 0x%x", mask);
    }
    return d;
}

const uint8_t *stream_data(uint32_t stream);

// Convert vertices [first, first+count) of the current streams (or user data for stream 0) for `vs`.
// Returns the stride of the converted vertices (16 bytes per declaration element).
uint32_t convert_vertices(const VertexShader *vs, uint32_t first, uint32_t count, const uint8_t *up, uint32_t up_stride)
{
    perf::Scope perf_scope(perf::kConvert);
    uint32_t ne = vs->num_elements, stride = 16 * ne;
    if (g_conv.size() < (size_t)count * ne * 4) g_conv.resize((size_t)count * ne * 4);
    for (uint32_t e = 0; e < ne; e++) {
        const VertexElement &el = vs->elements[e];
        const uint8_t *base;
        uint32_t s_stride;
        if (up && el.stream == 0) {
            base = up;
            s_stride = up_stride;
        } else {
            base = stream_data(el.stream);
            s_stride = g_st.streams[el.stream].stride ? g_st.streams[el.stream].stride : vs->stream_stride[el.stream];
        }
        float *o = &g_conv[e * 4];
        if (!base) {
            for (uint32_t v = 0; v < count; v++, o += ne * 4) { o[0] = o[1] = o[2] = 0; o[3] = 1; }
            continue;
        }
        decode_run(el.xtype, base + (size_t)first * s_stride + el.offset, s_stride, o, ne * 4, count);
    }
    return stride;
}

// Linear (pitch) textures are addressed with texel coordinates on the NV2A; D3D9 wants 0..1.
void linear_texture_scale(int stage, float *sx, float *sy)
{
    *sx = *sy = 1.0f;
    Resource *r = g_st.textures[stage];
    if (!r) return;
    auto *pc = (PixelContainer *)r;
    if (resource_type(r) != RTYPE_TEXTURE && resource_type(r) != RTYPE_SURFACE) return;
    if (!pc->Size) return; // swizzled: normalized coordinates
    uint32_t w, h, dd, l;
    pixel_container_dims(pc, &w, &h, &dd, &l);
    *sx = 1.0f / (float)w;
    *sy = 1.0f / (float)h;
}

// All 200 registers on every draw (~1.3 ms a frame in busy scenes). Sending only the registers that changed
// since the last upload broke the picture: the device then held values that were never sent to those
// registers (seen with GetVertexShaderConstantF), not explained by the shaders' def constants; not solved yet.
void upload_vs_constants(IDirect3DDevice9 *d)
{
    d->SetVertexShaderConstantF(0, &g_st.vs_constants[0][0], 192);
    float k[36] = {};
    host_viewport_transform(k, k + 4);
    for (int s = 0; s < 4; s++) {
        linear_texture_scale(s, &k[8 + s * 4], &k[9 + s * 4]);
        k[10 + s * 4] = k[11 + s * 4] = 1.0f;
    }
    // c198 fog start/end/density, c199 fog-mode weights (linear, exp, exp2, none)
    const uint32_t *rs = render_state();
    memcpy(&k[24], &rs[XRS_FOGSTART], 4);
    memcpy(&k[25], &rs[XRS_FOGEND], 4);
    memcpy(&k[26], &rs[XRS_FOGDENSITY], 4);
    switch (rs[XRS_FOGTABLEMODE]) {
    case D3DFOG_LINEAR: k[28] = 1.0f; break;
    case D3DFOG_EXP: k[29] = 1.0f; break;
    case D3DFOG_EXP2: k[30] = 1.0f; break;
    default: k[31] = 1.0f; break;
    }
    k[32] = k[33] = fov_viewmodel_scale(); // c200: the first-person gun keeps the game's FOV
    k[34] = k[35] = 1.0f;
    d->SetVertexShaderConstantF(192, k, 9);
}

// Fixed-function path: express the same scaling as a texture transform (when the game sets none).
void apply_fvf_texture_scale(IDirect3DDevice9 *d)
{
    for (int s = 0; s < 4; s++) {
        float sx, sy;
        linear_texture_scale(s, &sx, &sy);
        bool scaled = sx != 1.0f || sy != 1.0f;
        if (texture_state(s)[21] != 0) continue; // game uses its own texture transform
        D3DMATRIX m = {};
        m._11 = sx;
        m._22 = sy;
        m._33 = m._44 = 1.0f;
        d->SetTransform((D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + s), &m);
        d->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, scaled ? D3DTTFF_COUNT2 : D3DTTFF_DISABLE);
    }
}

enum class Path { None, Fvf, Prog };
struct DrawCtx {
    Path path = Path::None;
    uint32_t fvf = 0;
    VertexShader *vs = nullptr;
    bool remix = false; // drawn fixed-function for RTX Remix (remix_begin)
    bool remix_colour = false; // with vertex colours (blended)
    bool remix2d = false; // a HUD draw for RTX Remix (remix_begin_2d)
    bool remix_skin = false; // a skinned draw for RTX Remix (indexed vertex blending)
    bool remix_particle = false; // a HUD-type sprite rebuilt in 3D (remix_begin_2d)
};

// --debug-draws N: describe the first N draws (vertex data, constants, key states).
std::atomic<int> g_debug_draws{-1};

// The game code above a draw: return addresses into the XBE's game code found on the stack (values right after a
// call instruction), nearest first. A heuristic, like the profiler's: stale values happen.
std::string game_callers(const uint32_t *sp)
{
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    std::string out;
    int found = 0;
    for (const uint32_t *p = sp; p < top && p < sp + 0x800 && found < 5; p++) {
        uint32_t v = *p;
        if (v < 0x00011005 || v >= xbe_va(0x00269000)) continue; // game code (.text and the libraries before D3D)
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        bool call = c[-5] == 0xE8 || (c[-2] == 0xFF && (c[-1] & 0x38) == 0x10) || (c[-3] == 0xFF && (c[-2] & 0x38) == 0x10) ||
                    (c[-6] == 0xFF && (c[-5] & 0x38) == 0x10);
        if (!call) continue;
        out += (found++ ? " < " : "") + sym_name(v);
    }
    return out;
}

// ---- Effect probe (F8 in the game window; F7 for every draw, opaque ones too): for the next 120 frames every
// alpha-blended draw is counted by
// (game callers, texture 0 / 1, pixel shader, blend), then written to the log, so an effect on screen can be tied
// to its texture and code. Texture data is identified by its first bytes (the block data of a texture record
// in the game's files starts the same way), formats and sizes from PixelContainer::Format.
struct ProbeEntry {
    uint32_t draws = 0, frames = 0, last_frame = ~0u;
    std::string tex0, tex1;
    std::string combiner; // the pixel combiner's stage 0 inputs / outputs, constants and final combiner (first draw)
    std::string verts;    // the first vertices of the first draw, as converted (float4 per declared input)
    std::string tmpl;     // a particle draw's emitter template (FUN_0015B380's second argument), its first bytes
};

// A particle draw: FUN_0015B380 (called from 0x175D5F, returning to 0x175D64) draws an emitter's particles and
// calls the sprite flush from 0x15B8F1. Its frame is found by that return address above the flush's; the template
// is its second argument ([ebp + 0xC], ebp = the slot below the return address). 0 if not a particle draw.
uint32_t particle_template(const uint32_t *sp)
{
    static const uint32_t ret_flush = xbe_va(0x0015B8F6), ret_draw = xbe_va(0x00175D64);
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    const uint32_t *p = sp;
    while (p < top && p < sp + 0x400 && *p != ret_flush) p++;
    if (p >= top || p >= sp + 0x400) return 0;
    for (const uint32_t *q = p; q < top && q < p + 0x200; q++)
        if (*q == ret_draw && q + 2 < top) return q[2];
    return 0;
}
ProbeEntry *g_probe_last; // the entry of the current draw (prog_vertices adds its vertices), or null
std::unordered_map<std::string, ProbeEntry> g_probe;
uint32_t g_probe_left, g_probe_number;
bool g_probe_all; // F7: opaque draws too

// 24 bytes at p as hex into out (49 bytes); false if the memory cannot be read. No C++ objects here (__try).
bool probe_bytes(const uint8_t *p, char *out)
{
    static const char kHex[] = "0123456789abcdef";
    __try {
        for (int i = 0; i < 24; i++) {
            out[2 * i] = kHex[p[i] >> 4];
            out[2 * i + 1] = kHex[p[i] & 15];
        }
        out[48] = 0;
        return true;
    } __except (1) {
        return false;
    }
}

uint64_t texture_hash(const Resource *r);

std::string probe_texture(const Resource *r)
{
    if (!r || !r->Data) return "none";
    const PixelContainer *pc = (const PixelContainer *)r;
    uint32_t fmt = (pc->Format >> FMT_FORMAT_SHIFT) & 0xFF;
    uint32_t w = 1u << ((pc->Format >> FMT_USIZE_SHIFT) & 0xF), h = 1u << ((pc->Format >> FMT_VSIZE_SHIFT) & 0xF);
    uint32_t levels = (pc->Format >> FMT_MIPMAP_SHIFT) & 0xF;
    char bytes[49];
    if (!probe_bytes((const uint8_t *)phys_to_virt(pc->Data), bytes)) strcpy(bytes, "(unreadable)");
    char head[160];
    snprintf(head, sizeof head, "data %08x fmt 0x%02x %ux%u lv %u hash %016llx bytes %s", pc->Data, fmt, w, h, levels,
             (unsigned long long)texture_hash(r), bytes);
    return head;
}

// FNV-1a 64 of the n bytes at p into *out; false if the memory cannot be read. No C++ objects here (__try).
bool hash_bytes(const uint8_t *p, uint32_t n, uint64_t *out)
{
    uint64_t h = 14695981039346656037ull;
    __try {
        for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    } __except (1) {
        return false;
    }
    *out = h;
    return true;
}

// A texture's top mip level hashed (DXT1 / DXT3 / DXT5 only: the effect textures), 0 for anything else. The same
// bytes as in the game's files (LevelDat texture records: block data from the name + 0x3C), so a texture is named
// across levels and sessions, unlike its address.
uint64_t texture_hash(const Resource *r)
{
    if (!r || !r->Data) return 0;
    const PixelContainer *pc = (const PixelContainer *)r;
    uint32_t fmt = (pc->Format >> FMT_FORMAT_SHIFT) & 0xFF;
    uint32_t w = 1u << ((pc->Format >> FMT_USIZE_SHIFT) & 0xF), h = 1u << ((pc->Format >> FMT_VSIZE_SHIFT) & 0xF);
    uint32_t blocks = ((w + 3) / 4) * ((h + 3) / 4);
    uint32_t n = fmt == 0x0C ? blocks * 8 : (fmt == 0x0E || fmt == 0x0F) ? blocks * 16 : 0;
    uint64_t v = 0;
    if (!n || !hash_bytes((const uint8_t *)phys_to_virt(pc->Data), n, &v)) return 0;
    return v;
}

// texture_hash, remembered per texture address and checked against its first bytes (a level reloads others there)
uint64_t texture_hash_cached(const Resource *r)
{
    if (!r || !r->Data) return 0;
    struct Entry {
        uint8_t head[32];
        uint64_t hash;
    };
    static std::unordered_map<uint32_t, Entry> cache;
    const PixelContainer *pc = (const PixelContainer *)r;
    uint8_t head[32];
    if (!copy_guest_bytes((const uint8_t *)phys_to_virt(pc->Data), sizeof head, head)) return 0;
    uint32_t key = pc->Data ^ (pc->Format * 2654435761u);
    auto it = cache.find(key);
    if (it != cache.end() && !memcmp(it->second.head, head, sizeof head)) return it->second.hash;
    Entry e;
    memcpy(e.head, head, sizeof head);
    e.hash = texture_hash(r);
    cache[key] = e;
    return e.hash;
}

bool from_particle_code(const uint32_t *sp);

// ---- Particle tints (fx_tint.txt next to black.exe; re-read when it changes): particles whose texture hash is
// listed get their vertex colour replaced (r g b, 0-1) and their opacity scaled. The colour a particle is drawn
// with is texture x the colour the game gives it at spawn (enemy hit debris: black or near black), so recolouring
// the textures alone changed nothing. Lines: <hash, 16 hex digits> <r> <g> <b> [opacity scale] [# comment].
struct FxTint {
    uint64_t hash;
    float rgb[3], alpha;
};
std::vector<FxTint> g_fx_tints;
const FxTint *g_fx_tint_draw; // the tint of the current draw (prog_vertices applies it), or null
uint32_t g_fx_tinted;         // draws tinted, for the probe

void fx_tint_reload()
{
    static uint32_t s_checked = ~0u;
    static __int64 s_mtime = -1;
    uint32_t f = g_frame_count.load();
    if (s_checked != ~0u && f - s_checked < 60) return;
    s_checked = f;
    // In the port folder (the working directory is the game's by now, like black.ini's: settings.cpp)
    std::wstring path = g_cfg.port_dir.empty() ? L"fx_tint.txt" : g_cfg.port_dir + L"\\fx_tint.txt";
    struct _stat64 st;
    __int64 mtime = _wstat64(path.c_str(), &st) == 0 ? st.st_mtime : 0;
    if (mtime == s_mtime) return;
    s_mtime = mtime;
    g_fx_tints.clear();
    FILE *fp = mtime ? _wfopen(path.c_str(), L"r") : nullptr;
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (char *c = strchr(line, '#')) *c = 0;
        FxTint t = {0, {1, 1, 1}, 1.0f};
        unsigned long long h = 0;
        int n = sscanf(line, "%llx %f %f %f %f", &h, &t.rgb[0], &t.rgb[1], &t.rgb[2], &t.alpha);
        if (n < 4) continue;
        t.hash = h;
        g_fx_tints.push_back(t);
    }
    fclose(fp);
    logf("[fxtint] fx_tint.txt: %zu particle tints", g_fx_tints.size());
}

// For begin_draw: the tint for this draw (a blended particle with a listed texture), or null.
FxTint g_blood_tint; // the built-in tint of the blood particles (BLOOD on, no fx_tint.txt line for them)

const FxTint *fx_tint_for_draw(const uint32_t *sp)
{
    fx_tint_reload();
    if ((g_fx_tints.empty() && !g_cfg.blood_style) || !render_state()[XRS_ALPHABLENDENABLE]) return nullptr;
    uint64_t h = texture_hash_cached(g_st.textures[0]);
    if (!h) return nullptr;
    for (const FxTint &t : g_fx_tints)
        if (t.hash == h) return from_particle_code(sp) ? &t : nullptr;
    if (h == kBloodTextureHash && g_cfg.blood_style && from_particle_code(sp)) {
        float c = g_cfg.blood_colour;
        g_blood_tint = {h, {0.40f * c, 0.018f * c, 0.018f * c}, g_cfg.blood_amount};
        return &g_blood_tint;
    }
    return nullptr;
}

const char *g_draw_api = "buffer"; // the probe: "immediate" while draw_immediate runs

void probe_draw(const char *remix)
{
    const uint32_t *rs = render_state();
    g_probe_last = nullptr;
    if (!rs[XRS_ALPHABLENDENABLE] && !g_probe_all) return;
    std::string from = game_callers((const uint32_t *)_AddressOfReturnAddress());
    char key[768];
    uint32_t tmpl = particle_template((const uint32_t *)_AddressOfReturnAddress());
    snprintf(key, sizeof key, "template %08x from %s | tex0 %08x tex1 %08x | ps 0x%x vs 0x%x | blend %u 0x%x/0x%x op 0x%x | z write %u | %s draw, %s",
             tmpl, from.c_str(), g_st.textures[0] ? g_st.textures[0]->Data : 0, g_st.textures[1] ? g_st.textures[1]->Data : 0,
             g_st.pixel_shader, g_st.vertex_shader, rs[XRS_ALPHABLENDENABLE], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND],
             rs[XRS_BLENDOP], rs[XRS_ZWRITEENABLE], g_draw_api, remix);
    ProbeEntry &e = g_probe[key];
    if (!e.draws) {
        e.tex0 = probe_texture(g_st.textures[0]);
        e.tex1 = probe_texture(g_st.textures[1]);
        char cb[256];
        snprintf(cb, sizeof cb, "stages %u, rgb in 0x%08x out 0x%08x, alpha in 0x%08x out 0x%08x, c0 0x%08x c1 0x%08x, "
                 "final 0x%08x 0x%08x (c 0x%08x 0x%08x)", rs[XRS_PSCOMBINERCOUNT] & 0xFF, rs[XRS_PSRGBINPUTS0],
                 rs[XRS_PSRGBOUTPUTS0], rs[XRS_PSALPHAINPUTS0], rs[XRS_PSALPHAOUTPUTS0], rs[XRS_PSCONSTANT0_0],
                 rs[XRS_PSCONSTANT1_0], rs[XRS_PSFINALCOMBINERINPUTSABCD], rs[XRS_PSFINALCOMBINERINPUTSEFG],
                 rs[XRS_PSFINALCOMBINERCONSTANT0], rs[XRS_PSFINALCOMBINERCONSTANT1]);
        e.combiner = cb;
        uint8_t tb[0x100];
        if (tmpl && copy_guest_bytes((const uint8_t *)(uintptr_t)tmpl, sizeof tb, tb)) {
            static const char kHex[] = "0123456789abcdef";
            for (int i = 0; i < (int)sizeof tb; i++) {
                if (i && i % 32 == 0) e.tmpl += " / ";
                e.tmpl += kHex[tb[i] >> 4];
                e.tmpl += kHex[tb[i] & 15];
            }
        }
        g_probe_last = &e;
    }
    e.draws++;
    uint32_t f = g_frame_count.load();
    if (e.last_frame != f) {
        e.frames++;
        e.last_frame = f;
    }
}

void debug_draw(const char *what, const DrawCtx &ctx, uint32_t prim, uint32_t count, const float *verts, uint32_t stride_floats)
{
    if (g_debug_draws < 0) g_debug_draws = (int)g_cfg.debug_draws;
    bool this_frame = debug_frame_active();
    if (g_debug_draws <= 0 && !this_frame) return;
    if (!this_frame) g_debug_draws--;
    // frame ranges trace the 2D/full-screen draws only (fades, post passes, HUD), not the world geometry
    if (this_frame && g_cfg.debug_frame_end && !strcmp(what, "DrawIndexedVertices")) return;
    if (this_frame && g_cfg.debug_frame_end) logf("[draw] --- frame %u", g_frame_count.load() + 1);
    const uint32_t *rs = render_state();
    logf("[draw] %s prim %u count %u, %s 0x%x, ps 0x%x, tex0 %p", what, prim, count, ctx.path == Path::Prog ? "vs" : "fvf",
         g_st.vertex_shader, g_st.pixel_shader, g_st.textures[0]);
    if (this_frame) logf("[draw]   from %s", game_callers((const uint32_t *)_AddressOfReturnAddress()).c_str());
    logf("[draw]   z %u func 0x%x write %u | blend %u 0x%x/0x%x op 0x%x | atest %u func 0x%x ref %u | cull 0x%x | cwrite 0x%x | stencil %u",
         rs[XRS_ZENABLE], rs[XRS_ZFUNC], rs[XRS_ZWRITEENABLE], rs[XRS_ALPHABLENDENABLE], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND],
         rs[XRS_BLENDOP], rs[XRS_ALPHATESTENABLE], rs[XRS_ALPHAFUNC], rs[XRS_ALPHAREF], rs[XRS_CULLMODE], rs[XRS_COLORWRITEENABLE],
         rs[XRS_STENCILENABLE]);
    if (g_st.pixel_shader) { // the combiner program as it is in render states 0-56
        uint32_t n = rs[53] & 0xFF;
        logf("[draw]   psh: combiners 0x%x texmodes 0x%x final 0x%08x 0x%08x c0 0x%08x c1 0x%08x fc0 0x%08x fc1 0x%08x", rs[53],
             rs[XRS_PSTEXTUREMODES], rs[8], rs[9], rs[10], rs[18], rs[43], rs[44]);
        for (uint32_t i = 0; i < n && i < 8; i++)
            logf("[draw]   psh stage %u: rgb in 0x%08x out 0x%08x | alpha in 0x%08x out 0x%08x", i, rs[34 + i], rs[45 + i], rs[i], rs[26 + i]);
    }
    if (!g_st.pixel_shader)
        for (int s = 0; s < 2; s++) {
            const uint32_t *ts = texture_state(s);
            logf("[draw]   stage %d: color op %u args 0x%x 0x%x | alpha op %u args 0x%x 0x%x | tfactor 0x%08x", s, ts[12], ts[14], ts[15],
                 ts[16], ts[18], ts[19], rs[XRS_TEXTUREFACTOR]);
        }
    float vp[8];
    viewport_transform(vp, vp + 4);
    logf("[draw]   viewport scale %g %g %g offset %g %g %g; c58 %g %g %g %g; c59 %g %g %g %g", vp[0], vp[1], vp[2], vp[4], vp[5],
         vp[6], g_st.vs_constants[58][0], g_st.vs_constants[58][1], g_st.vs_constants[58][2], g_st.vs_constants[58][3],
         g_st.vs_constants[59][0], g_st.vs_constants[59][1], g_st.vs_constants[59][2], g_st.vs_constants[59][3]);
    if (ctx.path == Path::Prog) {
        for (int c : {96, 97, 190, 191, 0, 1, 2, 3, 10, 11, 12, 13, 18, 21, 22, 23, 24, 25})
            logf("[draw]   c%d (slot %d) = %g %g %g %g", c - 96, c, g_st.vs_constants[c][0], g_st.vs_constants[c][1],
                 g_st.vs_constants[c][2], g_st.vs_constants[c][3]);
    }
    if (verts && stride_floats == 64) // immediate mode: position and texture coordinates (attributes 0, 9-12)
        for (uint32_t v = 0; v < count && v < 4; v++) {
            const float *a = verts + v * 64;
            logf("[draw]   v%u: pos %g %g %g %g | t0 %g %g %g %g | t1 %g %g %g %g | t2 %g %g %g %g", v, a[0], a[1], a[2], a[3], a[36],
                 a[37], a[38], a[39], a[40], a[41], a[42], a[43], a[44], a[45], a[46], a[47]);
        }
    else if (verts) {
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f; // every vertex's first two floats: the screen box of
        for (uint32_t v = 0; v < count; v++) {                   // pre-transformed (HUD and UI) draws
            const float *a = verts + v * stride_floats;
            x0 = std::min(x0, a[0]), x1 = std::max(x1, a[0]), y0 = std::min(y0, a[1]), y1 = std::max(y1, a[1]);
        }
        if (count) logf("[draw]   box x %g..%g y %g..%g", x0, x1, y0, y1);
    }
    if (verts && stride_floats != 64)
        for (uint32_t v = 0; v < count && v < 3; v++) {
            std::string s;
            for (uint32_t f = 0; f < stride_floats && f < 16; f++) {
                char b[24];
                snprintf(b, sizeof b, "%s%g", (f && f % 4 == 0) ? " | " : (f ? " " : ""), verts[v * stride_floats + f]);
                s += b;
            }
            logf("[draw]   v%u: %s", v, s.c_str());
        }
}

// Set up state for a draw. Returns false (and counts a skipped draw) if it cannot be drawn.
// The shaders and vertex input last sent to the device. Drivers do not all filter repeats, and Intel's spent
// ~2 ms a frame on them. Fullscreen passes change these and restore them with a state block, so these stay valid.
IDirect3DPixelShader9 *g_ps_sent = (IDirect3DPixelShader9 *)~0u;
IDirect3DVertexShader9 *g_vs_sent = (IDirect3DVertexShader9 *)~0u;
IDirect3DVertexDeclaration9 *g_decl_sent; // null after SetFVF
DWORD g_fvf_sent = ~0u;                   // ~0 after SetVertexDeclaration
DWORD g_fog_table_sent = ~0u;

void set_ps(IDirect3DDevice9 *d, IDirect3DPixelShader9 *ps)
{
    if (ps != g_ps_sent) d->SetPixelShader(g_ps_sent = ps);
}

void set_vs(IDirect3DDevice9 *d, IDirect3DVertexShader9 *vs)
{
    if (vs != g_vs_sent) d->SetVertexShader(g_vs_sent = vs);
}

void set_fvf(IDirect3DDevice9 *d, DWORD fvf)
{
    if (fvf == g_fvf_sent && !g_decl_sent) return;
    d->SetFVF(g_fvf_sent = fvf);
    g_decl_sent = nullptr;
}

void set_decl(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 *decl)
{
    if (decl == g_decl_sent) return;
    d->SetVertexDeclaration(g_decl_sent = decl);
    g_fvf_sent = ~0u;
}

} // namespace

// Once per presented frame (device.cpp): F8 starts an effect probe; at its end, the counts go to the log, the
// effects drawn in fewer frames first (a short burst like a hit stands out from what is on screen all the time).
void fxprobe_frame_end()
{
    static bool s_was_down;
    bool front = host3d::window() && GetForegroundWindow() == host3d::window();
    bool f8 = front && (GetAsyncKeyState(VK_F8) & 0x8000), f7 = front && (GetAsyncKeyState(VK_F7) & 0x8000);
    bool down = f7 || f8;
    if (down && !s_was_down && !g_probe_left) {
        g_probe.clear();
        g_probe_last = nullptr;
        g_probe_left = 120;
        g_probe_all = f7;
        logf("[fxprobe] capture %u started: %u frames, %s", ++g_probe_number, g_probe_left,
             g_probe_all ? "every draw" : "blended draws");
    }
    s_was_down = down;
    if (!g_probe_left || --g_probe_left) return;
    std::vector<std::pair<std::string, ProbeEntry>> all(g_probe.begin(), g_probe.end());
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
        return a.second.frames != b.second.frames ? a.second.frames < b.second.frames : a.second.draws > b.second.draws;
    });
    logf("[fxprobe] capture %u: %zu kinds of %s", g_probe_number, all.size(), g_probe_all ? "draw" : "blended draw");
    for (const auto &[key, e] : all) {
        logf("[fxprobe]   %u frames, %u draws: %s", e.frames, e.draws, key.c_str());
        logf("[fxprobe]       tex0 %s", e.tex0.c_str());
        if (e.tex1 != "none") logf("[fxprobe]       tex1 %s", e.tex1.c_str());
        logf("[fxprobe]       combiner %s", e.combiner.c_str());
        if (!e.verts.empty()) logf("[fxprobe]       vertices %s", e.verts.c_str());
        if (!e.tmpl.empty()) logf("[fxprobe]       template bytes %s", e.tmpl.c_str());
    }
    logf("[fxprobe] capture %u done", g_probe_number);
    g_probe.clear();
    g_probe_last = nullptr;
}

// After a fullscreen pass: set everything again at the next draw instead of trusting the state block's restore
// (a laptop with Intel graphics crashed in a vertex copy inside D3D9 after the cache was added).
void forget_sent_shaders()
{
    g_ps_sent = (IDirect3DPixelShader9 *)~0u;
    g_vs_sent = (IDirect3DVertexShader9 *)~0u;
    g_decl_sent = nullptr;
    g_fvf_sent = ~0u;
}

void forget_sent_state()
{
    forget_sent_shaders();
    memset(g_rs_valid, 0, sizeof g_rs_valid);
    memset(g_ts_valid, 0, sizeof g_ts_valid);
    for (IDirect3DBaseTexture9 *&t : g_tex_sent) t = nullptr; // Reset unbinds every texture
    g_fog_table_sent = ~0u;
}

namespace {

// ---- RTX Remix mode (remix_mode = 1, --remix) ----
// Remix path-traces only fixed-function draws: it needs world / view / projection transforms and vertex
// declarations with standard usages. The game draws everything with vertex programs, so Remix rasterised it all.
// Programs whose position is just v0 times the matrix at c-86..c-83 (the world sectors and rigid objects: 17 of
// the 27 the game makes) are drawn here without shaders. That matrix is world x VIEW x PROJECTION
// (FUN_0016f770 builds VIEW x PROJECTION from the device copies the game sets with SetTransform, which the host
// device also has), so world = WVP x inverse(VIEW x PROJECTION) (remix_world), and world x VIEW x PROJECTION on the device gives
// back the same positions. Skinned, morphed and offset programs, 2D, and the first-person gun (its FOV
// scaling) stay on their shaders. NOTES.md "RTX Remix" has the census.
struct M4d {
    double m[4][4];
};

M4d mul(const M4d &a, const M4d &b)
{
    M4d r{};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            for (int k = 0; k < 4; k++) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}

M4d from_d3d(const D3DMATRIX &x)
{
    M4d r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r.m[i][j] = x.m[i][j];
    return r;
}

// Gauss-Jordan with partial pivoting; false if singular.
bool invert(const M4d &in, M4d &out)
{
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            a[i][j] = in.m[i][j];
            a[i][j + 4] = i == j ? 1.0 : 0.0;
        }
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return false;
        if (p != c)
            for (int j = 0; j < 8; j++) std::swap(a[p][j], a[c][j]);
        double inv = 1.0 / a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] *= inv;
        for (int r = 0; r < 4; r++) {
            if (r == c || a[r][c] == 0.0) continue;
            double f = a[r][c];
            for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) out.m[i][j] = a[i][j + 4];
    return true;
}

bool g_remix_world_dirty;  // the device's WORLD holds a remix draw's matrix, not the game's
uint32_t g_remix_draws, g_remix_shader_draws, g_remix_frame_logged = ~0u;
D3DMATRIX g_remix_vp_key[2];
M4d g_remix_vp_inv, g_remix_vp;
double g_remix_cam[3]; // camera position: inverse VIEW's translation
bool g_remix_sky_viewport; // the host viewport has the sky's depth range (set_viewport_depth)
uint32_t g_remix_sky_draws;
uint32_t g_remix_mismatch;
bool g_remix_vp_ok, g_remix_vp_valid;

// The instanced program (6FF0 in a level-0 run: per-instance offsets, possibly particles or foliage): v4.x selects
// an instance, position p = v0 + c[v4.x - 36].xyz, then p += ((p . c-93) + c-96.y) x (c-96.x - v3.w) x c-92.xyz,
// colour = (v3.xyz x c[v4.x - 36].w, (c-94.x - v4.x) x c-94.y), then p times c-86. Matched instruction by
// instruction; remix_pack computes p and the colour on the CPU (kind 5).
bool remix_classify_instanced(const std::string &dis)
{
    static const char *const lines[] = {
        "arl a0.x, v4.x", "add r3.xyz, v0.xyzz, c[a0.x-36].xyzz", "mul oD0.xyz, v3.xyzz, c[a0.x-36].w", "dp3 r5.x, r3, c-93",
        "add r8.x, c-94.x, -v4.x", "add r6.x, r5.x, c-96.y", "mul oD0.w, r8.x, c-94.y", "add r4.w, c-96.x, -v3.w",
        "mul r7.x, r6.x, r4.w", "mad r2.xyz, r7.x, c-92, r3.xyzz", "dp4 oPos.x, r2, c-86", "dp4 oPos.y, r2, c-85",
        "dp4 oPos.z, r2, c-84", "dp4 oPos.w, r2, c-83", "mov oT0, v9"};
    for (const char *l : lines)
        if (dis.find(l) == std::string::npos) return false;
    return dis.find("arl a0.x, v4.y") == std::string::npos;
}

// Skinned programs (characters, the first-person hands and gun): up to four bones per vertex, indices in v4 (row
// offsets, through arl a0.x), weights in v1, each bone three float4 rows at c[a0.x + base .. + 2]; the blended
// position (dp4 rN.x..z, v0, ...) then times c-86 like a rigid program. Fixed-function indexed vertex blending does
// the same with WORLDMATRIX(i) = bone_i x world (remix_skin_matrices); the lighting the program computes is the
// game's, which Remix replaces.
bool remix_classify_skin(VertexShader *vs, const std::string &dis)
{
    int bones = 0, base = 1000, posreg = -1;
    bool skinned_from_v0 = false, uv_computed = false, offsets_ok = true;
    size_t at = 0;
    while (at < dis.size()) {
        size_t nl = dis.find('\n', at);
        std::string line = dis.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? dis.size() : nl + 1;
        size_t colon = line.find(": ");
        if (colon == std::string::npos) continue;
        line = line.substr(colon + 2);
        size_t fin = line.find("   (final)");
        if (fin != std::string::npos) line.erase(fin);
        for (size_t part = 0; part != std::string::npos;) {
            size_t plus = line.find("  +  ", part);
            std::string ins = line.substr(part, plus == std::string::npos ? std::string::npos : plus - part);
            part = plus == std::string::npos ? std::string::npos : plus + 5;
            size_t sp = ins.find(' '), comma = ins.find(',');
            if (sp == std::string::npos || comma == std::string::npos || comma < sp) continue;
            std::string op = ins.substr(0, sp), dst = ins.substr(sp + 1, comma - sp - 1), srcs = ins.substr(comma + 1);
            while (!srcs.empty() && srcs[0] == ' ') srcs.erase(0, 1);
            if (op == "arl") {
                if (dst != "a0.x" || (srcs != "v4" && srcs != "v4.x" && srcs != "v4.y" && srcs != "v4.z" && srcs != "v4.w")) return false;
                bones++;
                continue;
            }
            for (size_t c = srcs.find("c[a0.x"); c != std::string::npos; c = srcs.find("c[a0.x", c + 1)) {
                int off = 0;
                if (sscanf(srcs.c_str() + c, "c[a0.x%d]", &off) != 1) off = 0;
                if (base == 1000) base = off;
                if (off < base || off > base + 2) offsets_ok = false;
            }
            int r = -1;
            if (op == "dp4" && sscanf(dst.c_str(), "r%d.x", &r) == 1 && srcs.compare(0, 4, "v0, ") == 0) skinned_from_v0 = true;
            if (op == "dp4" && dst == "oPos.x" && sscanf(srcs.c_str(), "r%d, c-86", &r) == 1) posreg = r;
            if (dst.compare(0, 3, "oT0") == 0 && dst != "oT0.zw" && !(op == "mov" && srcs == "v9")) uv_computed = true;
        }
    }
    if (bones < 1 || bones > 4 || base == 1000 || !offsets_ok || posreg < 0 || !skinned_from_v0 || uv_computed) return false;
    const char comp[3] = {'y', 'z', 'w'};
    for (int k = 0; k < 3; k++) {
        char want[40];
        snprintf(want, sizeof want, "dp4 oPos.%c, r%d, c%d", comp[k], posreg, -85 + k);
        if (dis.find(want) == std::string::npos) return false;
    }
    bool v0 = false, v1 = false, v4 = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        v0 = v0 || vs->elements[i].reg == 0;
        v1 = v1 || vs->elements[i].reg == 1;
        v4 = v4 || vs->elements[i].reg == 4;
    }
    if (!v0 || !v4 || (bones > 1 && !v1)) return false;
    vs->remix_row = -86;
    vs->remix_skin_base = (int8_t)base;
    vs->remix_skin_bones = (uint8_t)bones;
    return true;
}

// Screen-space programs (HUD, menus, text; also full-screen post-processing passes): position = v0 times and plus
// constants, already in Xbox screen pixels, and colours / texture coordinates copied from inputs. Seen forms:
//   mad oPos.xyz, v0.xyzz, cA.xyzz, r0.xyzz (mov r0.xyz, cB; rcp oPos.w, v0.w)   menus and text
//   add oPos.xyz, v0.xyzz, cB.xyzz (mov oPos.w, cB.w)                           HUD
//   mul r2, v0, cA + add oPos, r2, cB                                           HUD
//   mov oPos, v0                                                                full-screen passes
// Remix draws a fixed-function draw with an orthographic projection (PROJECTION._44 == 1) and no depth write as UI,
// rasterised over the path-traced picture; remix_begin_2d builds that projection from these constants.
bool remix_classify_2d(VertexShader *vs, const std::string &dis)
{
    int a = 127, b = 127, r0c = 127, r2a = 127;
    bool pos = false;
    uint8_t src[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    size_t at = 0;
    while (at < dis.size()) {
        size_t nl = dis.find('\n', at);
        std::string line = dis.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? dis.size() : nl + 1;
        size_t colon = line.find(": ");
        if (colon == std::string::npos) continue;
        line = line.substr(colon + 2);
        size_t fin = line.find("   (final)");
        if (fin != std::string::npos) line.erase(fin);
        for (size_t part = 0; part != std::string::npos;) {
            size_t plus = line.find("  +  ", part);
            std::string ins = line.substr(part, plus == std::string::npos ? std::string::npos : plus - part);
            part = plus == std::string::npos ? std::string::npos : plus + 5;
            size_t sp = ins.find(' '), comma = ins.find(',');
            if (sp == std::string::npos || comma == std::string::npos || comma < sp) continue;
            std::string op = ins.substr(0, sp), dst = ins.substr(sp + 1, comma - sp - 1), srcs = ins.substr(comma + 1);
            while (!srcs.empty() && srcs[0] == ' ') srcs.erase(0, 1);
            int n = 0;
            if (op == "mov" && dst == "r0.xyz" && sscanf(srcs.c_str(), "c%d", &n) == 1) r0c = n;
            else if (op == "mul" && dst == "r2" && sscanf(srcs.c_str(), "v0, c%d", &n) == 1) r2a = n;
            if (dst.compare(0, 4, "oPos") == 0) {
                pos = true;
                if (dst == "oPos.w" && (op == "rcp" || op == "mov")) continue; // w only feeds interpolation
                if (op == "mad" && dst == "oPos.xyz" && sscanf(srcs.c_str(), "v0.xyzz, c%d.xyzz, r0.xyzz", &n) == 1 && r0c != 127) a = n, b = r0c;
                else if (op == "add" && dst == "oPos.xyz" && sscanf(srcs.c_str(), "v0.xyzz, c%d.xyzz", &n) == 1) b = n;
                else if (op == "add" && dst == "oPos" && sscanf(srcs.c_str(), "r2, c%d", &n) == 1 && r2a != 127) a = r2a, b = n;
                else if (op == "mov" && dst == "oPos" && srcs == "v0") {
                } else
                    return false;
                continue;
            }
            if (dst[0] == 'o') { // outputs other than the position: plain copies of inputs only
                int slot = dst.compare(0, 3, "oD0") == 0 ? 0 : dst.compare(0, 2, "oT") == 0 && dst.size() >= 3 && dst[2] >= '0' && dst[2] <= '3' ? 1 + dst[2] - '0' : -1;
                int reg = 0;
                if (slot < 0 || op != "mov" || sscanf(srcs.c_str(), "v%d", &reg) != 1 || srcs.find(',') != std::string::npos) return false;
                src[slot] = (uint8_t)reg;
            }
        }
    }
    if (!pos) return false;
    bool v0 = false;
    for (uint32_t i = 0; i < vs->num_elements; i++)
        if (vs->elements[i].reg == 0 && vs->elements[i].stream == 0) v0 = true;
    if (!v0) return false;
    vs->remix2d_a = (int8_t)a;
    vs->remix2d_b = (int8_t)b;
    memcpy(vs->remix2d_src, src, 5);
    return true;
}

// Classify a program from its disassembly: position = v0 times four consecutive constants (any slot: c-86 for the
// world, c16 for others), no address register (skinning, instancing), and texture coordinate 0 not computed (from
// v9 or not written; an environment-mapped program computes it and stays on its shader). Flags: colour from v3, oT0 = v9 + c-70.
bool remix_rigid(VertexShader *vs)
{
    if (!vs->remix_kind) {
        bool rigid = false;
        int row = 0;
        std::string dis = vs->program ? vsh_disasm(vs->program, vs->program_insts) : std::string();
        size_t at = dis.find("dp4 oPos.x, v0, c");
        if (at != std::string::npos && dis.find("arl ") == std::string::npos) {
            row = atoi(dis.c_str() + at + 17);
            rigid = row >= -96 && row <= 92;
            const char comp[3] = {'y', 'z', 'w'};
            for (int k = 0; k < 3 && rigid; k++) {
                char want[40];
                snprintf(want, sizeof want, "dp4 oPos.%c, v0, c%d", comp[k], row + 1 + k);
                rigid = dis.find(want) != std::string::npos;
            }
        }
        bool uv = false, uv_computed = false;
        uint8_t flags = 0;
        size_t pos = 0;
        while (rigid && pos < dis.size()) { // lines "N: op dst, src, src  +  op dst, src  (final)"
            size_t nl = dis.find('\n', pos);
            std::string line = dis.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = nl == std::string::npos ? dis.size() : nl + 1;
            size_t colon = line.find(": ");
            if (colon == std::string::npos) continue;
            line = line.substr(colon + 2);
            size_t fin = line.find("   (final)");
            if (fin != std::string::npos) line.erase(fin);
            for (size_t part = 0; part != std::string::npos;) { // the two paired units
                size_t plus = line.find("  +  ", part);
                std::string ins = line.substr(part, plus == std::string::npos ? std::string::npos : plus - part);
                part = plus == std::string::npos ? std::string::npos : plus + 5;
                size_t sp = ins.find(' '), comma = ins.find(',');
                if (sp == std::string::npos || comma == std::string::npos || comma < sp) continue;
                std::string op = ins.substr(0, sp), dst = ins.substr(sp + 1, comma - sp - 1), src = ins.substr(comma + 1);
                while (!src.empty() && src[0] == ' ') src.erase(0, 1);
                if (dst.compare(0, 3, "oT0") == 0 && dst != "oT0.zw") {
                    if (op == "mov" && src == "v9") uv = true;
                    else if (op == "add" && src == "v9, c-70") { uv = true; flags |= 2; }
                    else uv_computed = true;
                }
                if (dst.compare(0, 3, "oD0") == 0 && src.find("v3") != std::string::npos) flags |= 1;
                if (op == "mov" && dst == "oD0" && src.size() > 1 && src[0] == 'c') {
                    flags |= 4;
                    vs->remix_d0row = (int8_t)atoi(src.c_str() + 1);
                }
            }
        }
        uv = !uv_computed; // from v9, or not written (untextured): either way the declaration's v9 is right
        bool pos3 = false;
        for (uint32_t i = 0; i < vs->num_elements; i++)
            if (vs->elements[i].reg == 0 && vs->elements[i].stream == 0) pos3 = true;
        rigid = rigid && pos3 && uv;
        vs->remix_kind = rigid ? 2 : 1;
        bool v3 = false, v4 = false;
        for (uint32_t i = 0; i < vs->num_elements; i++) {
            v3 = v3 || vs->elements[i].reg == 3;
            v4 = v4 || vs->elements[i].reg == 4;
        }
        if (!rigid && v3 && v4 && pos3 && remix_classify_instanced(dis)) {
            vs->remix_kind = 5;
            vs->remix_row = -86;
            vs->remix_flags = 1;
            logf("[remix] shader %p: instanced (per-instance offset c[v4.x-36] and sway): positions on the CPU", vs);
            return true;
        }
        if (!rigid && remix_classify_skin(vs, dis)) {
            vs->remix_kind = 4;
            vs->remix_flags = 0;
            logf("[remix] shader %p: skinned (%d bones a vertex, rows c[a0.x%+d]) as indexed vertex blending", vs, vs->remix_skin_bones,
                 vs->remix_skin_base);
            return true;
        }
        if (!rigid && remix_classify_2d(vs, dis)) {
            vs->remix_kind = 3;
            logf("[remix] shader %p: screen space (HUD) as orthographic fixed-function, oPos = v0 * c%d + c%d; oD0 v%d, oT0 v%d, oT1 v%d",
                 vs, vs->remix2d_a, vs->remix2d_b, vs->remix2d_src[0] == 0xFF ? -1 : vs->remix2d_src[0],
                 vs->remix2d_src[1] == 0xFF ? -1 : vs->remix2d_src[1], vs->remix2d_src[2] == 0xFF ? -1 : vs->remix2d_src[2]);
            return false;
        }
        vs->remix_row = (int8_t)row;
        vs->remix_flags = flags;
        if (rigid)
            logf("[remix] shader %p: fixed-function, matrix c%d%s%s", vs, row, flags & 1 ? ", colour v3" : "", flags & 2 ? ", scrolling uv" : "");
        else
            logf("[remix] shader %p: stays on its shader", vs);
    }
    return vs->remix_kind == 2 || vs->remix_kind == 4 || vs->remix_kind == 5;
}

// The fixed-function vertex: position, normal (v2), colour (v3, D3DCOLOR: what Remix reads), uv0 (v9), uv1 (v10),
// repacked from convert_vertices' float4 per element. Colour only for blended draws: on the world it is the
// game's baked lighting, which Remix would multiply into the albedo.
struct RemixLayout {
    int src[5] = {-1, -1, -1, -1, -1}; // element index in the converted vertex: pos, normal, colour, uv0, uv1
    int off[5] = {-1, -1, -1, -1, -1};
    uint32_t stride = 0;
};

RemixLayout remix_layout(const VertexShader *vs, bool colour)
{
    RemixLayout l;
    const uint8_t regs[5] = {0, 2, 3, 9, 10};
    const uint32_t size[5] = {12, 12, 4, 8, 8};
    for (int k = 0; k < 5; k++) {
        if (k == 2 && !colour) continue;
        for (uint32_t i = 0; i < vs->num_elements; i++)
            if (vs->elements[i].reg == regs[k]) {
                l.src[k] = (int)i;
                break;
            }
        if (l.src[k] >= 0 || k == 2) { // a colour without v3 is a constant (g_remix_const_colour)
            l.off[k] = (int)l.stride;
            l.stride += size[k];
        }
    }
    return l;
}

std::unordered_map<uintptr_t, IDirect3DVertexDeclaration9 *> g_remix_decls;
std::vector<uint8_t> g_remix_pack;
// The colour written for every vertex of a remix draw instead of v3 (when g_remix_colour_v3 is false): the sky's
// constant tint. Remix 1.6 draws sky meshes with its own shader as texture x vertex colour, so a sky without a
// colour (it reads whatever is at the colour's offset) came out black.
DWORD g_remix_const_colour = 0xFFFFFFFF;
int g_remix_sky_reports; // sky draws described in the log so far (remix_sky_report), up to 3
bool g_remix_sky_report_verts; // prog_vertices: describe the packed vertices of this (sky) draw
// This draw is the sky: draw_up / draw_indexed_up give it real vertex and index buffers. Remix 1.6.1 draws a sky
// draw again into its sky matte and probe (rasterizeSky) with the vertex buffer bound at that point; a
// DrawPrimitiveUP's data is not bound there, and the sky came out black (ray tracing copies the geometry, so the
// world was unaffected).
bool g_remix_sky_buffers;
uint32_t g_sky_uploads; // sky buffer rewrites (sky_buffer_draw), in the frame log line
uint32_t g_sky_slot; // sky draws so far this frame (sky_buffer_draw; reset by remix_count_frame)
bool g_remix_colour_v3 = true;
// Opaque world draws: how much of the vertex colour (the game's painted-in shading) goes into Remix's albedo
// (g_cfg.remix_world_colour; 0 for every other draw, which takes its colour as it is).
float g_remix_world_mix = 0.0f;

IDirect3DVertexDeclaration9 *remix_decl(const VertexShader *vs, bool colour)
{
    IDirect3DVertexDeclaration9 *&d = g_remix_decls[(uintptr_t)vs * 2 + (colour ? 1 : 0)];
    if (d) return d;
    RemixLayout l = remix_layout(vs, colour);
    const BYTE type[5] = {D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_D3DCOLOR, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT2};
    const BYTE usage[5] = {D3DDECLUSAGE_POSITION, D3DDECLUSAGE_NORMAL, D3DDECLUSAGE_COLOR, D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD};
    const BYTE index[5] = {0, 0, 0, 0, 1};
    D3DVERTEXELEMENT9 el[6];
    int n = 0;
    for (int k = 0; k < 5; k++)
        if (l.off[k] >= 0) el[n++] = {0, (WORD)l.off[k], type[k], D3DDECLMETHOD_DEFAULT, usage[k], index[k]};
    el[n] = D3DDECL_END();
    if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[remix] CreateVertexDeclaration failed for shader %p", vs);
    return d;
}

// Repack `count` converted vertices (g_conv, conv_stride bytes each) for a remix draw; returns the data, *stride set.
const uint8_t *remix_pack(const VertexShader *vs, bool colour, uint32_t count, uint32_t conv_stride, uint32_t *stride)
{
    RemixLayout l = remix_layout(vs, colour);
    *stride = l.stride;
    if (g_remix_pack.size() < (size_t)count * l.stride) g_remix_pack.resize((size_t)count * l.stride);
    const uint8_t *src = (const uint8_t *)g_conv.data();
    uint8_t *dst = g_remix_pack.data();
    int e3 = -1, e4 = -1; // the instanced program's v3 and v4
    if (vs->remix_kind == 5)
        for (uint32_t i = 0; i < vs->num_elements; i++) {
            if (vs->elements[i].reg == 3) e3 = (int)i;
            if (vs->elements[i].reg == 4) e4 = (int)i;
        }
    const float(*c)[4] = g_st.vs_constants;
    for (uint32_t v = 0; v < count; v++, src += conv_stride, dst += l.stride) {
        float ipos[4], icol[4];
        if (vs->remix_kind == 5 && e3 >= 0 && e4 >= 0) { // the program's arithmetic (remix_classify_instanced)
            const float *p0 = (const float *)(src + 16 * l.src[0]), *v3 = (const float *)(src + 16 * e3),
                        *v4 = (const float *)(src + 16 * e4);
            int slot = 96 - 36 + (int)lroundf(v4[0]);
            if (slot < 0 || slot >= 192) slot = 96 - 36;
            float r3[3] = {p0[0] + c[slot][0], p0[1] + c[slot][1], p0[2] + c[slot][2]};
            float r5 = r3[0] * c[96 - 93][0] + r3[1] * c[96 - 93][1] + r3[2] * c[96 - 93][2];
            float r7 = (r5 + c[0][1]) * (c[0][0] - v3[3]);
            for (int i = 0; i < 3; i++) ipos[i] = r7 * c[96 - 92][i] + r3[i];
            ipos[3] = 1.0f;
            for (int i = 0; i < 3; i++) icol[i] = v3[i] * c[slot][3];
            icol[3] = (c[96 - 94][0] - v4[0]) * c[96 - 94][1];
        }
        for (int k = 0; k < 5; k++) {
            if (l.off[k] < 0) continue;
            const float *f = l.src[k] >= 0 ? (const float *)(src + 16 * l.src[k]) : nullptr;
            if (vs->remix_kind == 5 && e3 >= 0 && e4 >= 0) {
                if (k == 0) f = ipos;
                if (k == 2) f = icol;
            }
            if (k == 2 && (l.src[k] < 0 || !g_remix_colour_v3)) {
                memcpy(dst + l.off[k], &g_remix_const_colour, 4);
            } else if (k == 2) {
                auto b = [](float x) { return (uint32_t)lroundf((x < 0 ? 0 : x > 1 ? 1 : x) * 255.0f); };
                float m = g_remix_world_mix, rgb[3];
                for (int i = 0; i < 3; i++) rgb[i] = m > 0 ? 1.0f - m * (1.0f - (f[i] > 1 ? 1 : f[i])) : f[i];
                uint32_t c = b(f[3]) << 24 | b(rgb[0]) << 16 | b(rgb[1]) << 8 | b(rgb[2]);
                memcpy(dst + l.off[k], &c, 4);
            } else {
                memcpy(dst + l.off[k], f, k < 2 ? 12 : 8);
            }
        }
    }
    return g_remix_pack.data();
}

// The world matrix of the current draw, or false (then the draw stays on its shader).
bool remix_world(const VertexShader *vs, D3DMATRIX &out)
{
    const D3DMATRIX &v = g_st.transforms[0], &p = g_st.transforms[1];
    if (!g_remix_vp_valid || memcmp(&g_remix_vp_key[0], &v, sizeof v) || memcmp(&g_remix_vp_key[1], &p, sizeof p)) {
        g_remix_vp_key[0] = v;
        g_remix_vp_key[1] = p;
        g_remix_vp_valid = true;
        // The projection's z column (depth) is nearly w scaled and offset by near-plane terms: inverting through it
        // magnified the float rounding of the game's matrix ~20000 times (tested: world translations off by
        // 0.4 units). World and VIEW are affine, so x, y and w with the homogeneous column (V's last, 0 0 0 1)
        // recover world exactly as well; the same columns are taken from WVP below.
        g_remix_vp = mul(from_d3d(v), from_d3d(p));
        M4d vq = g_remix_vp;
        for (int i = 0; i < 4; i++) vq.m[i][2] = v.m[i][3];
        g_remix_vp_ok = invert(vq, g_remix_vp_inv);
        M4d vi;
        if (invert(from_d3d(v), vi))
            for (int k = 0; k < 3; k++) g_remix_cam[k] = vi.m[3][k];
        static int noted;
        if (!g_remix_vp_ok && noted++ < 5) logf("[remix] VIEW x PROJECTION cannot be inverted (not set by the game yet?)");
    }
    if (!g_remix_vp_ok) return false;
    // dp4 oPos.j, v0, c[-86 + j]: row vector v times a matrix whose column j is that constant.
    M4d wvp;
    const float(*c)[4] = &g_st.vs_constants[96 + vs->remix_row];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) wvp.m[i][j] = j == 2 ? (i == 3 ? 1.0 : 0.0) : c[j][i];
    M4d w = mul(wvp, g_remix_vp_inv);
    // Check: world x VIEW x PROJECTION must give the game's matrix back, depth column included. A pass with a
    // camera the game did not set with SetTransform (shadows, reflections, effect buffers) fails here and stays
    // on its shader.
    M4d back = mul(w, g_remix_vp);
    double scale = 0, err = 0;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            scale = std::max(scale, fabs((double)c[j][i]));
            err = std::max(err, fabs(back.m[i][j] - c[j][i]));
        }
    if (!(err <= 1e-3 * scale)) {
        if (g_remix_mismatch++ < 10)
            logf("[remix] shader %p draw left on its shader: c%d is not world x VIEW x PROJECTION (error %.3g of %.3g)", vs, vs->remix_row, err, scale);
        return false;
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            if (!std::isfinite(w.m[i][j])) return false;
            out.m[i][j] = (float)w.m[i][j];
        }
    return true;
}

// Skinned draws: position, blend weights (bones - 1 of them: the last is 1 - their sum), blend indices (UBYTE4: the
// raw v4 values, so fixed-function matrix n is the bone whose rows start at c[n + base]), normal, uv0, uv1.
struct RemixSkinLayout {
    int src[6] = {-1, -1, -1, -1, -1, -1}; // pos v0, weights v1, indices v4, normal v2, uv0 v9, uv1 v10
    int off[6] = {-1, -1, -1, -1, -1, -1};
    uint32_t stride = 0;
};

RemixSkinLayout remix_skin_layout(const VertexShader *vs)
{
    RemixSkinLayout l;
    const uint8_t regs[6] = {0, 1, 4, 2, 9, 10};
    const uint32_t size[6] = {12, 4u * (vs->remix_skin_bones > 1 ? vs->remix_skin_bones - 1u : 0u), 4, 12, 8, 8};
    for (int k = 0; k < 6; k++) {
        if (size[k] == 0) continue;
        for (uint32_t i = 0; i < vs->num_elements; i++)
            if (vs->elements[i].reg == regs[k]) l.src[k] = (int)i;
        if (l.src[k] < 0) continue;
        l.off[k] = (int)l.stride;
        l.stride += size[k];
    }
    return l;
}

std::unordered_map<const VertexShader *, IDirect3DVertexDeclaration9 *> g_remix_skin_decls;

IDirect3DVertexDeclaration9 *remix_skin_decl(const VertexShader *vs)
{
    IDirect3DVertexDeclaration9 *&d = g_remix_skin_decls[vs];
    if (d) return d;
    RemixSkinLayout l = remix_skin_layout(vs);
    const BYTE wtype[4] = {0, D3DDECLTYPE_FLOAT1, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3};
    const BYTE type[6] = {D3DDECLTYPE_FLOAT3, wtype[vs->remix_skin_bones > 1 ? vs->remix_skin_bones - 1 : 0], D3DDECLTYPE_UBYTE4,
                          D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT2};
    const BYTE usage[6] = {D3DDECLUSAGE_POSITION, D3DDECLUSAGE_BLENDWEIGHT, D3DDECLUSAGE_BLENDINDICES, D3DDECLUSAGE_NORMAL,
                           D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD};
    const BYTE index[6] = {0, 0, 0, 0, 0, 1};
    D3DVERTEXELEMENT9 el[7];
    int n = 0;
    for (int k = 0; k < 6; k++)
        if (l.off[k] >= 0) el[n++] = {0, (WORD)l.off[k], type[k], D3DDECLMETHOD_DEFAULT, usage[k], index[k]};
    el[n] = D3DDECL_END();
    if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[remix] CreateVertexDeclaration failed for skinned shader %p", vs);
    return d;
}

D3DMATRIX g_remix_skin_world; // the draw's world (remix_world), for the bones
uint8_t g_remix_bone_used[256];

const uint8_t *remix_skin_pack(const VertexShader *vs, uint32_t count, uint32_t conv_stride, uint32_t *stride)
{
    RemixSkinLayout l = remix_skin_layout(vs);
    *stride = l.stride;
    if (g_remix_pack.size() < (size_t)count * l.stride) g_remix_pack.resize((size_t)count * l.stride);
    memset(g_remix_bone_used, 0, sizeof g_remix_bone_used);
    const uint8_t *src = (const uint8_t *)g_conv.data();
    uint8_t *dst = g_remix_pack.data();
    const int bones = vs->remix_skin_bones;
    for (uint32_t v = 0; v < count; v++, src += conv_stride, dst += l.stride) {
        memcpy(dst + l.off[0], src + 16 * l.src[0], 12);
        if (l.off[1] >= 0) memcpy(dst + l.off[1], src + 16 * l.src[1], 4 * (bones - 1));
        const float *ix = (const float *)(src + 16 * l.src[2]);
        const float *wt = l.src[1] >= 0 ? (const float *)(src + 16 * l.src[1]) : nullptr;
        // Fixed-function blending takes bones - 1 weights and gives the last bone 1 - their sum; the program weights
        // all four. The game's byte weights do not always add up to 1, and an unused slot's index is anything: the
        // remainder went to a bone that is not the vertex's (spikes on bodies). A zero-weight slot gets the vertex's
        // main bone, so a remainder stays on a bone of its own.
        int main_k = 0;
        for (int k = 1; k < bones && wt; k++)
            if (wt[k] > wt[main_k]) main_k = k;
        uint8_t b[4] = {0, 0, 0, 0};
        for (int k = 0; k < bones; k++) {
            int kk = wt && bones > 1 && wt[k] <= 0.0f ? main_k : k;
            long n = lroundf(ix[kk]);
            b[k] = (uint8_t)(n < 0 ? 0 : n > 255 ? 255 : n);
            g_remix_bone_used[b[k]] = 1;
        }
        memcpy(dst + l.off[2], b, 4);
        if (l.off[3] >= 0) memcpy(dst + l.off[3], src + 16 * l.src[3], 12);
        if (l.off[4] >= 0) memcpy(dst + l.off[4], src + 16 * l.src[4], 8);
        if (l.off[5] >= 0) memcpy(dst + l.off[5], src + 16 * l.src[5], 8);
    }
    return g_remix_pack.data();
}

// WORLDMATRIX(n) = bone n x world for every bone the draw's vertices use. Bone n: the program's skinned position
// is (dot(v, c[n + base]), dot(v, c[n + base + 1]), dot(v, c[n + base + 2]), v.w), a row-vector matrix whose
// column k is row k.
void remix_skin_matrices(IDirect3DDevice9 *d, const VertexShader *vs)
{
    M4d w = from_d3d(g_remix_skin_world);
    int used = 0;
    for (int n = 0; n < 256; n++) {
        if (!g_remix_bone_used[n]) continue;
        int slot = 96 + vs->remix_skin_base + n;
        if (slot < 0 || slot + 2 >= 192) continue;
        M4d bone{};
        for (int i = 0; i < 4; i++) {
            for (int k = 0; k < 3; k++) bone.m[i][k] = g_st.vs_constants[slot + k][i];
            bone.m[i][3] = i == 3 ? 1.0 : 0.0;
        }
        M4d m = mul(bone, w);
        D3DMATRIX out;
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) out.m[i][j] = (float)m.m[i][j];
        d->SetTransform(D3DTS_WORLDMATRIX(n), &out);
        used++;
    }
    static int noted;
    if (noted++ < 3) logf("[remix] skinned draw: %d bones set (shader %p)", used, vs);
}

bool g_remix_blend_dirty; // the device has vertex blending on (a skinned draw)
uint32_t g_remix_skin_draws;

// HUD draws: position (v0, Xbox screen pixels), colour 0 (D3DCOLOR) and texture coordinates 0-3 (float4: projective
// texture modes read w) copied from the registers the program copies to oD0 / oT0-oT3.
struct Remix2DLayout {
    int src[5] = {-1, -1, -1, -1, -1}, off[6] = {-1, -1, -1, -1, -1, -1}; // [5] = position
    int pos_src = -1;
    uint32_t stride = 0;
};

Remix2DLayout remix2d_layout(const VertexShader *vs)
{
    Remix2DLayout l;
    for (uint32_t i = 0; i < vs->num_elements; i++)
        if (vs->elements[i].reg == 0) l.pos_src = (int)i;
    l.off[5] = 0;
    l.stride = 12;
    for (int k = 0; k < 5; k++) {
        if (vs->remix2d_src[k] == 0xFF) continue;
        for (uint32_t i = 0; i < vs->num_elements; i++)
            if (vs->elements[i].reg == vs->remix2d_src[k]) l.src[k] = (int)i;
        l.off[k] = (int)l.stride; // an input the declaration lacks reads as 0 0 0 1 (as on the Xbox)
        l.stride += k == 0 ? 4 : 16;
    }
    return l;
}

std::unordered_map<const VertexShader *, IDirect3DVertexDeclaration9 *> g_remix2d_decls;

IDirect3DVertexDeclaration9 *remix2d_decl(const VertexShader *vs)
{
    IDirect3DVertexDeclaration9 *&d = g_remix2d_decls[vs];
    if (d) return d;
    Remix2DLayout l = remix2d_layout(vs);
    D3DVERTEXELEMENT9 el[7];
    int n = 0;
    el[n++] = {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
    for (int k = 0; k < 5; k++)
        if (l.off[k] >= 0)
            el[n++] = {0, (WORD)l.off[k], (BYTE)(k == 0 ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_FLOAT4), D3DDECLMETHOD_DEFAULT,
                       (BYTE)(k == 0 ? D3DDECLUSAGE_COLOR : D3DDECLUSAGE_TEXCOORD), (BYTE)(k == 0 ? 0 : k - 1)};
    el[n] = D3DDECL_END();
    if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[remix] CreateVertexDeclaration failed for HUD shader %p", vs);
    return d;
}

// Particles: the game projects its particles to the screen on the CPU and draws them as screen-space sprites (the
// sprite renderer, 0x2AC1E < 0x15B8F6, like the HUD). Under Remix that made them flat UI over the picture. A sprite
// drawn by the particle code (from_particle_code) is put back in the world: screen position and depth -> the
// normalised device coordinates the HUD projection gives (pos x a + b - vpOffset) / vpScale -> times inverse(VIEW x
// PROJECTION), divided by w. Drawn with WORLD = identity and the game's camera, Remix path-traces them (translucent,
// alpha-blended).
struct SpriteUnproject {
    float a[3], b[3], k[3], o[3];
    M4d inv; // inverse(VIEW x PROJECTION), full (the z column matters here: the depth is the input)
} g_sprite;
D3DMATRIX g_sprite_key[2];
bool g_sprite_key_valid, g_sprite_inv_ok;
uint32_t g_remix_particle_draws;

// Whether the game's particle code (the call returning to 0x15B8F6, under the sprite flush 0x2AC1E) is on the stack:
// the HUD (0xD4CA1) and the menus use the same screen-space programs and are depth-tested too (a first version took
// every depth-tested sprite: the HUD vanished into the world and the menus were zoomed in).
bool from_particle_code(const uint32_t *sp)
{
    static const uint32_t ret = xbe_va(0x0015B8F6);
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    for (const uint32_t *p = sp; p < top && p < sp + 0x400; p++)
        if (*p == ret) return true;
    return false;
}

bool sprite_inverse()
{
    const D3DMATRIX &v = g_st.transforms[0], &p = g_st.transforms[1];
    if (!g_sprite_key_valid || memcmp(&g_sprite_key[0], &v, sizeof v) || memcmp(&g_sprite_key[1], &p, sizeof p)) {
        g_sprite_key[0] = v;
        g_sprite_key[1] = p;
        g_sprite_key_valid = true;
        g_sprite_inv_ok = invert(mul(from_d3d(v), from_d3d(p)), g_sprite.inv);
    }
    return g_sprite_inv_ok;
}

const uint8_t *remix2d_pack(const VertexShader *vs, uint32_t count, uint32_t conv_stride, uint32_t *stride, bool unproject)
{
    Remix2DLayout l = remix2d_layout(vs);
    *stride = l.stride;
    if (g_remix_pack.size() < (size_t)count * l.stride) g_remix_pack.resize((size_t)count * l.stride);
    const uint8_t *src = (const uint8_t *)g_conv.data();
    uint8_t *dst = g_remix_pack.data();
    static const float unit[4] = {0, 0, 0, 1};
    for (uint32_t v = 0; v < count; v++, src += conv_stride, dst += l.stride) {
        const float *pos = l.pos_src >= 0 ? (const float *)(src + 16 * l.pos_src) : unit;
        if (unproject) {
            double n[4] = {0, 0, 0, 1}, w[4] = {0, 0, 0, 0};
            for (int i = 0; i < 3; i++) {
                double sp = (double)pos[i] * g_sprite.a[i] + g_sprite.b[i];
                n[i] = g_sprite.k[i] != 0.0f ? (sp - g_sprite.o[i]) / g_sprite.k[i] : 0.0;
            }
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) w[j] += n[i] * g_sprite.inv.m[i][j];
            float out[3] = {0, 0, 0};
            if (fabs(w[3]) > 1e-12)
                for (int i = 0; i < 3; i++) out[i] = (float)(w[i] / w[3]);
            memcpy(dst, out, 12);
        } else {
            memcpy(dst, pos, 12);
        }
        for (int k = 0; k < 5; k++) {
            if (l.off[k] < 0) continue;
            const float *f = l.src[k] >= 0 ? (const float *)(src + 16 * l.src[k]) : unit;
            if (k == 0) {
                auto b = [](float x) { return (uint32_t)lroundf((x < 0 ? 0 : x > 1 ? 1 : x) * 255.0f); };
                float rgb[3] = {f[0], f[1], f[2]};
                if (unproject) // particles: the game's colours are dark (lit by its own shading); as Remix albedo smoke went black
                    for (float &x : rgb) x = g_cfg.remix_particle_lift + (1.0f - g_cfg.remix_particle_lift) * x;
                // and their opacity scaled (remix_particle_alpha): stacked as path-traced layers, smoke was a solid cloud
                float a = unproject ? f[3] * g_cfg.remix_particle_alpha : f[3];
                uint32_t c = b(a) << 24 | b(rgb[0]) << 16 | b(rgb[1]) << 8 | b(rgb[2]);
                memcpy(dst + l.off[k], &c, 4);
            } else {
                memcpy(dst + l.off[k], f, 16);
            }
        }
    }
    return g_remix_pack.data();
}

bool g_remix_2d_dirty; // the device's WORLD / VIEW / PROJECTION hold a HUD draw's, not the game's
uint32_t g_remix_2d_draws, g_remix_2d_skipped;

// Set up a HUD draw: no vertex shader, WORLD = VIEW = identity and an orthographic PROJECTION that does the
// program's position arithmetic and the translated shaders' screen-to-clip step (nv2a_vsh.cpp: (pos - vpOffset) /
// vpScale; w cancels), no depth write. The game's pixel shader stays. False: draw it with its shader.
bool remix_begin_2d(IDirect3DDevice9 *d, VertexShader *vs, bool *particle)
{
    *particle = false;
    // Not for immediate mode: its screen-space draws include full-screen quads early in the frame, and Remix puts the
    // path-traced picture in at the first UI draw (as with rtx.preTransformedVerticesIsUI, the level was covered).
    if (vs->remix_kind != 3 || !g_cfg.remix_hud || !strcmp(g_draw_api, "immediate")) return false;
    for (int s = 0; s < 4; s++)
        if (is_render_target_texture(g_tex_sent[s])) { // a pass over the rendered frame, not HUD
            g_remix_2d_skipped++;
            return false;
        }
    float k[4], o[4];
    host_viewport_transform(k, o);
    if (g_cfg.remix_particles && from_particle_code((const uint32_t *)_AddressOfReturnAddress()) && sprite_inverse()) {
        // A particle: rebuilt in 3D by remix2d_pack, drawn with the game's camera.
        for (int i = 0; i < 3; i++) {
            g_sprite.a[i] = vs->remix2d_a == 127 ? 1.0f : g_st.vs_constants[96 + vs->remix2d_a][i];
            g_sprite.b[i] = vs->remix2d_b == 127 ? 0.0f : g_st.vs_constants[96 + vs->remix2d_b][i];
            g_sprite.k[i] = k[i];
            g_sprite.o[i] = o[i];
        }
        D3DMATRIX ident = {};
        ident._11 = ident._22 = ident._33 = ident._44 = 1.0f;
        set_vs(d, nullptr);
        set_ps(d, nullptr);
        d->SetTransform(D3DTS_WORLD, &ident);
        g_remix_world_dirty = true;
        d->SetRenderState(D3DRS_LIGHTING, FALSE);
        d->SetRenderState(D3DRS_FOGENABLE, FALSE);
        g_rs_valid[XRS_LIGHTING] = g_rs_valid[XRS_FOGENABLE] = false;
        apply_fvf_texture_scale(d);
        // texture x the particle's colour and alpha (the game sets its colour per particle)
        bool tex = g_tex_sent[0] != nullptr;
        DWORD op = tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2;
        d->SetTextureStageState(0, D3DTSS_COLOROP, op);
        d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_ALPHAOP, op);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        for (int s = 0; s < 2; s++) {
            for (int t = 12; t < 22; t++) g_ts_valid[s][t] = false;
            g_ts_valid[s][28] = false;
        }
        *particle = true;
        g_remix_particle_draws++;
        return true;
    }
    D3DMATRIX proj = {};
    for (int i = 0; i < 3; i++) {
        float a = vs->remix2d_a == 127 ? 1.0f : g_st.vs_constants[96 + vs->remix2d_a][i];
        float b = vs->remix2d_b == 127 ? 0.0f : g_st.vs_constants[96 + vs->remix2d_b][i];
        if (k[i] == 0.0f) continue; // a zero depth range: z = 0
        proj.m[i][i] = a / k[i];
        proj.m[3][i] = (b - o[i]) / k[i];
    }
    proj.m[3][3] = 1.0f;
    D3DMATRIX ident = {};
    ident._11 = ident._22 = ident._33 = ident._44 = 1.0f;
    set_vs(d, nullptr);
    d->SetTransform(D3DTS_WORLD, &ident);
    d->SetTransform(D3DTS_VIEW, &ident);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    g_remix_2d_dirty = true;
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    g_rs_valid[XRS_LIGHTING] = g_rs_valid[XRS_FOGENABLE] = g_rs_valid[XRS_ZWRITEENABLE] = false;
    apply_fvf_texture_scale(d);
    for (int s = 0; s < 4; s++) { // stage s reads texture coordinate set s (TEXCOORDs), as oTs fed it
        d->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, s);
        g_ts_valid[s][28] = false;
    }
    g_remix_2d_draws++;
    return true;
}

// Diagnostics: what a sky draw hands Remix (textures, combiner, colour). The vertices follow from prog_vertices.
void remix_sky_report(const VertexShader *vs, int stage, DWORD op, bool tint)
{
    const uint32_t *rs = render_state();
    logf("[remix] sky report %d (frame %u): shader %p, ps 0x%x, rgb inputs 0x%08x out 0x%08x, combiners 0x%x, texmodes 0x%x",
         g_remix_sky_reports, g_frame_count.load(), vs, g_st.pixel_shader, rs[XRS_PSRGBINPUTS0], rs[XRS_PSRGBOUTPUTS0],
         rs[XRS_PSCOMBINERCOUNT], rs[XRS_PSTEXTUREMODES]);
    for (int s = 0; s < 4; s++) {
        IDirect3DBaseTexture9 *t = g_tex_sent[s];
        if (!t) {
            logf("[remix]   stage %d: no texture", s);
            continue;
        }
        D3DSURFACE_DESC desc = {};
        if (t->GetType() == D3DRTYPE_TEXTURE) ((IDirect3DTexture9 *)t)->GetLevelDesc(0, &desc);
        logf("[remix]   stage %d: texture %p type %d, %ux%u format %d, %lu levels", s, t, (int)t->GetType(), desc.Width,
             desc.Height, (int)desc.Format, t->GetLevelCount());
    }
    logf("[remix]   albedo stage %d, op %lu, tint %d, colour from %s 0x%08lx, d0 c%d = %g %g %g %g", stage, op, tint ? 1 : 0,
         g_remix_colour_v3 ? "v3" : "constant", g_remix_const_colour, vs->remix_d0row,
         g_st.vs_constants[96 + vs->remix_d0row][0], g_st.vs_constants[96 + vs->remix_d0row][1],
         g_st.vs_constants[96 + vs->remix_d0row][2], g_st.vs_constants[96 + vs->remix_d0row][3]);
    logf("[remix]   z %u func 0x%x write %u | blend %u 0x%x/0x%x | atest %u func 0x%x ref %u | cull 0x%x | cwrite 0x%x", rs[XRS_ZENABLE],
         rs[XRS_ZFUNC], rs[XRS_ZWRITEENABLE], rs[XRS_ALPHABLENDENABLE], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND],
         rs[XRS_ALPHATESTENABLE], rs[XRS_ALPHAFUNC], rs[XRS_ALPHAREF], rs[XRS_CULLMODE], rs[XRS_COLORWRITEENABLE]);
    std::string el;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        char b[32];
        snprintf(b, sizeof b, " v%u:%02x", vs->elements[i].reg, vs->elements[i].xtype);
        el += b;
    }
    logf("[remix]   declared elements:%s", el.c_str());
}

// Set up a fixed-function draw for `vs` (after the shader path's own setup in begin_draw). False: draw it with
// the shader as usual.
bool remix_begin(IDirect3DDevice9 *d, VertexShader *vs, bool game_ps, bool *colour)
{
    if (!remix_rigid(vs) || fov_viewmodel_scale() != 1.0f) return false;
    // Blended draws (light beams, smoke, glass) need their vertex colours: without them a light beam came out as a
    // solid white sheet. They get texture x vertex colour (remix_effects = 0: they stay on their shaders).
    bool blended = render_state()[XRS_ALPHABLENDENABLE] != 0;
    if (blended && !g_cfg.remix_effects) return false;
    *colour = blended && (vs->remix_flags & 1);
    g_remix_colour_v3 = true;
    g_remix_world_mix = 0.0f;
    // Opaque world: BLACK darkens its pale textures with shading painted into the vertex colours; without it sunlit
    // concrete was nearly white under Remix's sun. The colour goes into the albedo (vertexColorIsBakedLighting off).
    if (!blended && (vs->remix_flags & 1) && g_cfg.remix_world_colour > 0.0f) {
        *colour = true;
        g_remix_world_mix = g_cfg.remix_world_colour;
    }
    D3DMATRIX world;
    if (!remix_world(vs, world)) return false;
    set_vs(d, nullptr);
    set_ps(d, nullptr);
    d->SetTransform(D3DTS_WORLD, &world);
    if (vs->remix_kind == 4) {
        static const DWORD blend[5] = {0, D3DVBF_0WEIGHTS, D3DVBF_1WEIGHTS, D3DVBF_2WEIGHTS, D3DVBF_3WEIGHTS};
        g_remix_skin_world = world;
        d->SetRenderState(D3DRS_VERTEXBLEND, blend[vs->remix_skin_bones]);
        d->SetRenderState(D3DRS_INDEXEDVERTEXBLENDENABLE, TRUE);
        g_remix_blend_dirty = true;
        g_remix_skin_draws++;
    }
    // The sky dome is placed at the camera every frame (no level geometry is). Path-traced as geometry it is a
    // shell round the level that no sunlight gets through. With the viewport's depth range at 1-1 (the far plane:
    // behind everything, as a sky is anyway; 0.99 would be ~10 m away with this depth) Remix takes it as sky
    // (MinZ >= rtx.skyMinZThreshold, default 1) and draws it as the backdrop and sky light. Its depth test
    // passes at 1 (LESSEQUAL), so it still shows with raytracing off.
    double dx = world._41 - g_remix_cam[0], dy = world._42 - g_remix_cam[1], dz = world._43 - g_remix_cam[2];
    // Only an unskinned draw without depth writes: the first-person hands and gun are placed at the camera too
    // (standing still they matched exactly, went to Remix as sky and vanished; moving, the bob moved them off it).
    bool sky = vs->remix_kind == 2 && !render_state()[XRS_ZWRITEENABLE] && dx * dx + dy * dy + dz * dz < 0.01 * 0.01;
    g_remix_sky_buffers = sky;
    if (sky) {
        // Remix's sky shader multiplies by the vertex colour: v3, the program's constant oD0 (the tint), or white.
        *colour = true;
        g_remix_world_mix = 0.0f;
        g_remix_colour_v3 = (vs->remix_flags & 1) != 0;
        g_remix_const_colour = 0xFFFFFFFF;
        if (!g_remix_colour_v3 && (vs->remix_flags & 4)) {
            const float *c = g_st.vs_constants[96 + vs->remix_d0row];
            auto b = [](float x) { return (DWORD)lroundf((x < 0 ? 0 : x > 1 ? 1 : x) * 255.0f); };
            g_remix_const_colour = 0xFF000000u | b(c[0]) << 16 | b(c[1]) << 8 | b(c[2]);
        }
        set_viewport_depth(1.0f, 1.0f);
        d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        g_rs_valid[XRS_ZFUNC] = false;
        g_remix_sky_viewport = true;
        g_remix_sky_draws++;
        if (!(vs->remix_flags & 0x80)) {
            vs->remix_flags |= 0x80;
            logf("[remix] shader %p: sky (placed at the camera)", vs);
        }
    }
    g_remix_world_dirty = true;
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    g_rs_valid[XRS_LIGHTING] = g_rs_valid[XRS_FOGENABLE] = false; // the next draw sends the game's values again
    apply_fvf_texture_scale(d);
    if (vs->remix_flags & 2) { // oT0 = v9 + c-70 (scrolling textures), times the linear-texture scale
        float sx, sy;
        linear_texture_scale(0, &sx, &sy);
        const float *o = g_st.vs_constants[96 - 70];
        D3DMATRIX m = {};
        m._11 = sx;
        m._22 = sy;
        m._31 = o[0] * sx;
        m._32 = o[1] * sy;
        m._33 = m._44 = 1.0f;
        d->SetTransform(D3DTS_TEXTURE0, &m);
        d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
    }
    if (game_ps) {
        // The game's pixel shader (register combiners) is replaced by its colour texture, the material's albedo for
        // Remix, times the vertex colour on blended draws (without colours and lighting diffuse is white). The
        // texture is the first t0-t3 that combiner stage 0's RGB inputs (A B C D, one byte each) read: t0 for the
        // world, t1 for the sky (its clouds, with oT1 from v10). Remix takes the first stage that samples a texture
        // and reads the texture coordinate set its TEXCOORDINDEX names, so for t1 stage 0 only passes the colour on
        // and stage 1 samples with set 1 (v10, the declaration's TEXCOORD1).
        const uint32_t *rs = render_state();
        uint32_t in = rs[XRS_PSRGBINPUTS0];
        int tex_reg = -1;
        bool uses_v0 = false;
        for (int k = 3; k >= 0; k--) {
            uint32_t reg = (in >> (8 * k)) & 0xF;
            if (reg >= 8 && reg <= 11 && tex_reg < 0) tex_reg = (int)reg - 8;
            if (reg == 4) uses_v0 = true;
        }
        int stage = tex_reg == 1 ? 1 : 0; // t2 / t3 (not seen in the world programs) are treated as t0
        // A constant oD0 goes in the texture factor (the sky has it as its vertex colour instead).
        bool tint = uses_v0 && (vs->remix_flags & 4) && !sky;
        if (tint) {
            const float *c = g_st.vs_constants[96 + vs->remix_d0row];
            auto b = [](float x) { return (DWORD)lroundf((x < 0 ? 0 : x > 1 ? 1 : x) * 255.0f); };
            d->SetRenderState(D3DRS_TEXTUREFACTOR, b(c[3]) << 24 | b(c[0]) << 16 | b(c[1]) << 8 | b(c[2]));
            g_rs_valid[XRS_TEXTUREFACTOR] = false;
        }
        DWORD base = tint ? D3DTA_TFACTOR : D3DTA_DIFFUSE; // the colour without the texture
        bool tex = g_tex_sent[stage] != nullptr;
        DWORD op = !tex ? D3DTOP_SELECTARG2 : (*colour || tint) ? D3DTOP_MODULATE : D3DTOP_SELECTARG1;
        if (stage == 1) {
            d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            d->SetTextureStageState(0, D3DTSS_COLORARG1, base);
            d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            d->SetTextureStageState(0, D3DTSS_ALPHAARG1, base);
            d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            base = D3DTA_CURRENT;
        }
        d->SetTextureStageState(stage, D3DTSS_COLOROP, op);
        d->SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(stage, D3DTSS_COLORARG2, base);
        // The world's vertex alpha is not opacity (alpha-tested geometry would have gone missing): texture alpha only.
        d->SetTextureStageState(stage, D3DTSS_ALPHAOP, g_remix_world_mix > 0 && tex ? D3DTOP_SELECTARG1 : op);
        d->SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(stage, D3DTSS_ALPHAARG2, base);
        d->SetTextureStageState(stage, D3DTSS_TEXCOORDINDEX, stage);
        d->SetTextureStageState(stage + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d->SetTextureStageState(stage + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        for (int s = 0; s <= stage + 1; s++) {
            for (int t = 12; t < 22; t++) g_ts_valid[s][t] = false;
            g_ts_valid[s][28] = false;
        }
        if (sky && g_remix_sky_reports < 3 && (g_remix_sky_reports == 0 || g_frame_count.load() % 600 == 0)) {
            remix_sky_report(vs, stage, op, tint);
            g_remix_sky_reports++;
            g_remix_sky_report_verts = true;
        }
    }
    g_remix_draws++;
    return true;
}

uint32_t g_remix_post_skipped; // draws that read a rendered frame, not drawn (remix_postfx = 0)

// Once a frame (begin_draw notices a new frame): how many draws went fixed-function, every 10 seconds or so.
void remix_count_frame()
{
    uint32_t f = g_frame_count.load();
    if (f == g_remix_frame_logged) return;
    g_sky_slot = 0;
    if (g_remix_frame_logged != ~0u && f % 600 == 0 && (g_remix_draws || g_remix_shader_draws))
        logf("[remix] frame %u: %u draws fixed-function (%u sky, sky buffers rewritten %u times since the last line), %u HUD (%u "
             "passes over the frame left on shaders), %u particles in 3D, %u skinned, %u on shaders, %u reading a rendered "
             "frame not drawn",
             f, g_remix_draws, g_remix_sky_draws, g_sky_uploads, g_remix_2d_draws, g_remix_2d_skipped, g_remix_particle_draws,
             g_remix_skin_draws, g_remix_shader_draws, g_remix_post_skipped);
    if (f % 600 == 0) g_sky_uploads = 0;
    g_remix_frame_logged = f;
    g_remix_draws = g_remix_shader_draws = g_remix_sky_draws = g_remix_2d_draws = g_remix_2d_skipped = g_remix_skin_draws = g_remix_particle_draws = 0;
    g_remix_post_skipped = 0;
}

// remix_ok: false where the vertices cannot be handed to the remix packing
// ---- Soft particles (black.ini soft_particles, metres): a particle fades out where it nears the surface behind it
// instead of cutting it in a hard line. For the particle code's sprites drawn with the particle combiner (texture
// x diffuse, colour and alpha): the same combiner as a pixel shader that also reads the scene depth (copied once a
// frame, device.cpp scene_depth_copy) at the pixel, both depths made linear with the game's projection (row
// vector: ndc z = (z _33 + _43) / (z _34 + _44)), the alpha scaled by their distance / soft_particles.
const char kSoftPS[] =
    "sampler2D tex0 : register(s0);\n"
    "sampler2D scene : register(s3);\n"
    "float4 proj : register(c28);\n" // _33 _43 _34 _44
    "float4 zr : register(c29);\n"   // MinZ, 1 / (MaxZ - MinZ), 1 / fade distance, 0
    "float4 uvm : register(c30);\n"  // ndc -> uv of the depth copy: scale x y, offset x y
    "struct PSIn { float4 d0 : COLOR0; float4 t0 : TEXCOORD0; float4 t3 : TEXCOORD3; };\n"
    "float lin(float z) { return (proj.y - z * proj.w) / (z * proj.z - proj.x); }\n"
    "float4 main(PSIn I) : COLOR0 {\n"
    "  float4 c = saturate(tex2D(tex0, I.t0.xy) * I.d0);\n"
    "  float2 ndc = I.t3.xy / I.t3.w;\n"
    "  float zs = (tex2D(scene, ndc * uvm.xy + uvm.zw).r - zr.x) * zr.y;\n"
    "  float zf = I.t3.z / I.t3.w;\n"
    "  c.a *= saturate((lin(zs) - lin(zf)) * zr.z);\n"
    "  return c;\n"
    "}\n";
IDirect3DPixelShader9 *g_soft_ps;
bool g_soft_ps_failed;
uint32_t g_soft_draws; // particle draws softened so far

// For begin_draw on the shader path: a particle draw to soften gets the soft vertex shader (*hv), the soft pixel
// shader, the depth copy in stage 3 and its constants. False (nothing changed) for any other draw.
bool soft_particle_draw(IDirect3DDevice9 *d, VertexShader *vs, IDirect3DPixelShader9 *hps, const uint32_t *sp,
                        IDirect3DVertexShader9 **hv)
{
    if (g_cfg.soft_particles <= 0.0f || !hps || g_soft_ps_failed) return false;
    const uint32_t *rs = render_state();
    // the particle combiner exactly (r0 = t0 x v0, colour and alpha; no final combiner), blended, no depth writes
    if (!rs[XRS_ALPHABLENDENABLE] || rs[XRS_ZWRITEENABLE] || (rs[XRS_PSCOMBINERCOUNT] & 0xFF) != 1 ||
        rs[XRS_PSRGBINPUTS0] != 0xC8C40000 || rs[XRS_PSRGBOUTPUTS0] != 0xC0 || rs[XRS_PSALPHAINPUTS0] != 0xD8D41010 ||
        rs[XRS_PSALPHAOUTPUTS0] != 0xC0 || rs[XRS_PSFINALCOMBINERINPUTSABCD] || rs[XRS_PSFINALCOMBINERINPUTSEFG])
        return false;
    const D3DMATRIX &p = g_st.transforms[1];
    if (p._34 == 0.0f || !from_particle_code(sp)) return false; // a perspective camera, and the particle code
    IDirect3DVertexShader9 *sv = vs_host_shader_soft(vs);
    if (!sv) return false;
    if (!g_soft_ps) {
        ID3DBlob *code = nullptr, *errors = nullptr;
        if (SUCCEEDED(xd3d::compile(kSoftPS, sizeof kSoftPS - 1, "softps", nullptr, nullptr, "main", "ps_2_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL2, 0, &code, &errors)))
            d->CreatePixelShader((const DWORD *)code->GetBufferPointer(), &g_soft_ps);
        else
            logf("[soft] pixel shader: %s", errors ? (const char *)errors->GetBufferPointer() : "?");
        if (code) code->Release();
        if (errors) errors->Release();
        if (!g_soft_ps) {
            g_soft_ps_failed = true;
            return false;
        }
        logf("[soft] soft particles on: fade within %.2f of the surface behind; projection _33 %g _43 %g _34 %g _44 %g",
             g_cfg.soft_particles, p._33, p._43, p._34, p._44);
    }
    IDirect3DTexture9 *depth = scene_depth_copy(); // a full-screen pass the first time in a frame (state restored)
    if (!depth) return false;
    D3DSURFACE_DESC dd;
    depth->GetLevelDesc(0, &dd);
    D3DVIEWPORT9 v;
    d->GetViewport(&v);
    float span = v.MaxZ - v.MinZ;
    float c[12] = {p._33, p._43, p._34, p._44,
                   v.MinZ, span > 1e-6f ? 1.0f / span : 1.0f, 1.0f / g_cfg.soft_particles, 0.0f,
                   v.Width * 0.5f / dd.Width, -(v.Height * 0.5f) / dd.Height, (v.X + v.Width * 0.5f) / dd.Width,
                   (v.Y + v.Height * 0.5f) / dd.Height};
    d->SetPixelShaderConstantF(28, c, 3);
    set_ps(d, g_soft_ps);
    d->SetTexture(3, depth);
    g_tex_sent[3] = depth; // the stage cache: the next draw puts its own texture back
    d->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(3, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    for (int t : {0, 1, 3, 4, 5}) g_ts_valid[3][t] = false; // sampler states the stage cache sends again
    *hv = sv;
    g_soft_draws++;
    return true;
}


// ---- Blood stains (black.ini blood_stains): when an enemy-hit particle (texture clothbits) spawns, a projector box is
// placed behind the hit point along the line from the camera, in world space; every frame (at the first particle
// draw, after the opaque scene) each box is drawn as a deferred decal: each pixel's world position is rebuilt from
// the scene depth, and where it falls inside a box the surface is multiplied by a splat from fx_textures\stains.png
// (4 x 8 tiles). So the spray lands on whatever wall or floor is behind the enemy, even one hidden by the enemy when
// it was hit, follows corners and steps, and is lit like the surface. Kept up to 96, the oldest replaced.

struct Stain {
    double w2d[4][4]; // world (row vector) -> box space, the box -1..1
    float tile[4];    // atlas uv scale and offset
    float strength;
};
std::vector<Stain> g_stains;
size_t g_stain_next;
struct RecentHit {
    float p[3], t;
};
std::vector<RecentHit> g_recent_hits;
IDirect3DPixelShader9 *g_stain_ps;
IDirect3DTexture9 *g_stain_tex;
bool g_stain_tried;
uint32_t g_stains_frame = ~0u;
uint32_t g_stain_seed = 12345;

float stain_rand() // 0..1
{
    g_stain_seed = g_stain_seed * 1664525u + 1013904223u;
    return (g_stain_seed >> 8) * (1.0f / 16777216.0f);
}

const char kStainPS[] =
    "sampler2D scene : register(s0);\n"
    "sampler2D atlas : register(s1);\n"
    "float4x4 M : register(c0);\n"   // ndc (x, y, z, 1) -> box space (row vector)
    "float4 zr : register(c4);\n"    // MinZ, 1 / (MaxZ - MinZ)
    "float4 uvm : register(c5);\n"   // ndc -> uv of the depth copy
    "float4 tile : register(c6);\n"  // atlas uv scale xy, offset zw
    "float4 col : register(c7);\n"   // w: strength
    "float4 main(float2 ndc : TEXCOORD0) : COLOR0 {\n"
    "  float z = (tex2D(scene, ndc * uvm.xy + uvm.zw).r - zr.x) * zr.y;\n"
    "  float4 q = mul(float4(ndc, z, 1), M);\n"
    "  q.xyz /= q.w;\n"
    "  clip(1 - abs(q.xyz));\n"
    "  float4 s = tex2D(atlas, (q.xy * float2(0.5, -0.5) + 0.5) * tile.xy + tile.zw);\n"
    "  float a = s.a * col.a * saturate((1 - abs(q.z)) * 3);\n"
    "  return float4(lerp(float3(1, 1, 1), saturate(s.rgb * col.rgb), a), 1);\n"
    "}\n";

// The particle code's frame (see particle_template): the slot of its return address, or null.
const uint32_t *particle_frame(const uint32_t *sp)
{
    static const uint32_t ret_flush = xbe_va(0x0015B8F6), ret_draw = xbe_va(0x00175D64);
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    const uint32_t *p = sp;
    while (p < top && p < sp + 0x400 && *p != ret_flush) p++;
    if (p >= top || p >= sp + 0x400) return nullptr;
    for (const uint32_t *q = p; q < top && q < p + 0x200; q++)
        if (*q == ret_draw && q + 3 < top) return q;
    return nullptr;
}

// The camera position (inverse VIEW's translation), false without a usable VIEW.
bool camera_position(double c[3])
{
    M4d vi;
    if (!invert(from_d3d(g_st.transforms[0]), vi)) return false;
    for (int k = 0; k < 3; k++) c[k] = vi.m[3][k];
    return true;
}

void add_stain(const float hit[3])
{
    double cam[3];
    if (!camera_position(cam)) return;
    double dir[3], len = 0;
    for (int k = 0; k < 3; k++) len += (dir[k] = hit[k] - cam[k]) * dir[k];
    len = sqrt(len);
    if (len < 0.5) return;
    for (double &x : dir) x /= len;
    // axes: z along the shot, x and y across it, turned at random about it
    double up[3] = {0, 1, 0};
    if (fabs(dir[1]) > 0.9) up[0] = 1, up[1] = 0;
    double ax[3] = {up[1] * dir[2] - up[2] * dir[1], up[2] * dir[0] - up[0] * dir[2], up[0] * dir[1] - up[1] * dir[0]};
    double al = sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    for (double &x : ax) x /= al;
    double ay[3] = {dir[1] * ax[2] - dir[2] * ax[1], dir[2] * ax[0] - dir[0] * ax[2], dir[0] * ax[1] - dir[1] * ax[0]};
    double r = stain_rand() * 6.2831853, cr = cos(r), sr = sin(r), bx[3], by[3];
    for (int k = 0; k < 3; k++) {
        bx[k] = ax[k] * cr + ay[k] * sr;
        by[k] = ay[k] * cr - ax[k] * sr;
    }
    static const double kSize[4] = {0, 0.7, 1.0, 1.4}; // STAINS: small, medium, large
    double half_w = (0.30 + 0.25 * stain_rand()) * kSize[std::clamp(g_cfg.blood_stains, 0, 3)], near_gap = 0.35, half_len = 1.0;
    double centre[3];
    for (int k = 0; k < 3; k++) centre[k] = hit[k] + dir[k] * (near_gap + half_len);
    Stain s{};
    // world -> box: ((p - centre) . axis) / half size, as a row-vector matrix (axes in columns)
    const double *axes[3] = {bx, by, dir};
    double halves[3] = {half_w, half_w, half_len};
    for (int j = 0; j < 3; j++) {
        for (int i = 0; i < 3; i++) s.w2d[i][j] = axes[j][i] / halves[j];
        s.w2d[3][j] = -(centre[0] * axes[j][0] + centre[1] * axes[j][1] + centre[2] * axes[j][2]) / halves[j];
    }
    s.w2d[3][3] = 1;
    int t = (int)(stain_rand() * 32) & 31;
    s.tile[0] = 0.25f;
    s.tile[1] = 0.125f;
    s.tile[2] = (t & 3) * 0.25f;
    s.tile[3] = (t >> 2) * 0.125f;
    s.strength = 0.85f + 0.15f * stain_rand();
    if (g_stains.size() < 96) g_stains.push_back(s);
    else g_stains[g_stain_next++ % g_stains.size()] = s;
    static int logged;
    if (logged++ < 5) logf("[stain] stain %zu at %.2f %.2f %.2f (shot from %.2f m)", g_stains.size(), hit[0], hit[1], hit[2], len);
}

// The blood particles' motion (BLOOD): written into their emitter template (FUN_0015B380's second argument, the
// same LevelDat record in every level; NOTES.md "Blood") at their draws, so it changes live and BLOOD OFF puts the
// game's values back. Checked first: blend index 7 at +0x64 and 8 at +0xD4, as the game's record has.
struct BloodMotion {
    float lifetime, gravity, burst, drift, size[3]; // +0x70, +0x78, +0x7C, +0x80, +0xA4..+0xAC
};
const BloodMotion kBloodMotion[3] = {
    {1.0f, -1.0f, 14.0f, 0.5f, {0.10f, 0.02f, 0.0f}},   // the game's: cloth scraps that float and vanish
    {0.9f, -0.6f, 6.0f, 0.3f, {0.12f, 0.35f, 0.55f}},   // mist: a slow burst that spreads and hangs
    {1.2f, -5.0f, 10.0f, 0.5f, {0.16f, 0.12f, 0.05f}},  // drops: real gravity, sizes that last
};

bool write_guest_bytes(uint8_t *p, const void *src, uint32_t n)
{
    __try {
        memcpy(p, src, n);
        return true;
    } __except (1) {
        return false;
    }
}

void blood_motion_apply(uint32_t tmpl)
{
    uint8_t t[0xE0];
    if (!tmpl || !copy_guest_bytes((const uint8_t *)(uintptr_t)tmpl, sizeof t, t)) return;
    uint32_t blend, count;
    memcpy(&blend, t + 0x64, 4);
    memcpy(&count, t + 0xD4, 4);
    if (blend != 7 || count != 8) return;
    const BloodMotion &m = kBloodMotion[std::clamp(g_cfg.blood_style, 0, 2)];
    float now[7], want[7] = {m.lifetime, m.gravity, m.burst, m.drift, m.size[0], m.size[1], m.size[2]};
    const int at[7] = {0x70, 0x78, 0x7C, 0x80, 0xA4, 0xA8, 0xAC};
    bool same = true;
    for (int i = 0; i < 7; i++) {
        memcpy(&now[i], t + at[i], 4);
        same = same && now[i] == want[i];
    }
    if (same) return;
    for (int i = 0; i < 7; i++) write_guest_bytes((uint8_t *)(uintptr_t)tmpl + at[i], &want[i], 4);
    static int logged;
    if (logged++ < 5) logf("[blood] particle motion: %s (template %08x)", g_cfg.blood_style == 1 ? "mist" : g_cfg.blood_style == 2 ? "drops" : "the game's", tmpl);
}

// For a particle draw: the enemy-hit particles just spawned (age under 2 frames) become stains, one per hit
// (particles within 0.3 m and 0.3 s of a hit already taken are the same hit).
void stain_scan_particles(const uint32_t *sp)
{
    if (texture_hash_cached(g_st.textures[0]) != kBloodTextureHash) return;
    const uint32_t *q = particle_frame(sp);
    if (!q) return;
    blood_motion_apply(q[2]);
    if (!g_cfg.blood_stains) return;
    uint8_t obj[16], ctx[4];
    if (!copy_guest_bytes((const uint8_t *)(uintptr_t)q[1], 16, obj) ||
        !copy_guest_bytes((const uint8_t *)(uintptr_t)q[3] + 0x140, 4, ctx))
        return;
    uint32_t count, arr;
    float now;
    memcpy(&count, obj + 8, 4);
    memcpy(&arr, obj + 12, 4);
    memcpy(&now, ctx, 4);
    if (!arr || count > 4096) return;
    g_recent_hits.erase(std::remove_if(g_recent_hits.begin(), g_recent_hits.end(),
                                       [&](const RecentHit &h) { return now - h.t > 0.3f || now < h.t; }),
                        g_recent_hits.end());
    for (uint32_t i = 0; i < count; i++) {
        float p[4];
        if (!copy_guest_bytes((const uint8_t *)(uintptr_t)(arr + i * 0x30), 16, (uint8_t *)p)) return;
        float age = now - p[3];
        if (age < 0 || age > 0.035f) continue;
        bool seen = false;
        for (const RecentHit &h : g_recent_hits) {
            float d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (p[k] - h.p[k]) * (p[k] - h.p[k]);
            if (d2 < 0.09f) seen = true;
        }
        if (seen) continue;
        g_recent_hits.push_back({{p[0], p[1], p[2]}, now});
        add_stain(p);
    }
}

// Draws every stain over the scene once a frame (first particle draw: the opaque scene is in the depth buffer).
// A full-screen pass per stain, limited to its box's screen rectangle; device state saved and restored.
void draw_stains(IDirect3DDevice9 *d)
{
    if (!g_cfg.blood_stains || g_stains.empty()) return;
    uint32_t f = g_frame_count.load();
    if (f == g_stains_frame) return;
    g_stains_frame = f;
    if (!g_stain_tried) {
        g_stain_tried = true;
        std::wstring file = fx_texture_dir() + L"\\stains.png"; // or the port's own splats
        g_stain_tex = GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES ? load_png_texture(d, file) : nullptr;
        if (!g_stain_tex) g_stain_tex = texture_from_pixels(d, 256, 512, bloodtex::stains(64));
        ID3DBlob *code = nullptr, *errors = nullptr;
        if (SUCCEEDED(xd3d::compile(kStainPS, sizeof kStainPS - 1, "stainps", nullptr, nullptr, "main", "ps_2_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL2, 0, &code, &errors)))
            d->CreatePixelShader((const DWORD *)code->GetBufferPointer(), &g_stain_ps);
        else
            logf("[stain] pixel shader: %s", errors ? (const char *)errors->GetBufferPointer() : "?");
        if (code) code->Release();
        if (errors) errors->Release();
        logf("[stain] blood stains %s", g_stain_ps && g_stain_tex ? "ready" : "off (no shader)");
    }
    if (!g_stain_ps || !g_stain_tex) return;
    IDirect3DTexture9 *depth = scene_depth_copy();
    if (!depth) return;
    M4d vp = mul(from_d3d(g_st.transforms[0]), from_d3d(g_st.transforms[1])), ivp;
    if (!invert(vp, ivp)) return;
    D3DSURFACE_DESC dd;
    depth->GetLevelDesc(0, &dd);
    D3DVIEWPORT9 v;
    d->GetViewport(&v);
    float span = v.MaxZ - v.MinZ;
    IDirect3DStateBlock9 *sb = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    d->SetVertexShader(nullptr);
    d->SetPixelShader(g_stain_ps);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetTexture(0, depth);
    d->SetTexture(1, g_stain_tex);
    for (DWORD s = 0; s < 2; s++) {
        D3DTEXTUREFILTERTYPE filt = s ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        d->SetSamplerState(s, D3DSAMP_MINFILTER, filt);
        d->SetSamplerState(s, D3DSAMP_MAGFILTER, filt);
        d->SetSamplerState(s, D3DSAMP_MIPFILTER, s ? D3DTEXF_LINEAR : D3DTEXF_NONE);
        d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 7);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR); // the surface times the stain
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
    float c[8][4] = {};
    c[4][0] = v.MinZ;
    c[4][1] = span > 1e-6f ? 1.0f / span : 1.0f;
    c[5][0] = v.Width * 0.5f / dd.Width;
    c[5][1] = -(v.Height * 0.5f) / dd.Height;
    c[5][2] = (v.X + v.Width * 0.5f) / dd.Width;
    c[5][3] = (v.Y + v.Height * 0.5f) / dd.Height;
    host3d::begin_scene();
    for (const Stain &s : g_stains) {
        M4d w2d;
        memcpy(w2d.m, s.w2d, sizeof w2d.m);
        // the box's screen rectangle (the whole viewport if a corner is behind the camera)
        float x0 = 1, y0 = 1, x1 = -1, y1 = -1;
        bool behind = false;
        M4d d2w;
        if (!invert(w2d, d2w)) continue;
        for (int i = 0; i < 8 && !behind; i++) {
            double b[4] = {i & 1 ? 1.0 : -1.0, i & 2 ? 1.0 : -1.0, i & 4 ? 1.0 : -1.0, 1}, w[4] = {}, h[4] = {};
            for (int j = 0; j < 4; j++)
                for (int k = 0; k < 4; k++) w[j] += b[k] * d2w.m[k][j];
            for (int j = 0; j < 4; j++)
                for (int k = 0; k < 4; k++) h[j] += w[k] * vp.m[k][j];
            if (h[3] < 0.05) {
                behind = true;
                break;
            }
            float nx = (float)(h[0] / h[3]), ny = (float)(h[1] / h[3]);
            x0 = std::min(x0, nx); x1 = std::max(x1, nx); y0 = std::min(y0, ny); y1 = std::max(y1, ny);
        }
        if (behind) x0 = y0 = -1, x1 = y1 = 1;
        x0 = std::max(x0, -1.0f); y0 = std::max(y0, -1.0f); x1 = std::min(x1, 1.0f); y1 = std::min(y1, 1.0f);
        if (x0 >= x1 || y0 >= y1) continue;
        M4d m = mul(ivp, w2d);
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) c[j][i] = (float)m.m[i][j]; // float4x4 registers hold columns
        memcpy(c[6], s.tile, 16);
        // the texture's colour x 2.5 (the splats are drawn dark), scaled with BLOOD COLOUR (0.56: as drawn)
        c[7][0] = c[7][1] = c[7][2] = 2.5f * g_cfg.blood_colour / 0.56f;
        c[7][3] = s.strength;
        d->SetPixelShaderConstantF(0, &c[0][0], 8);
        auto px = [&](float n) { return v.X + (n * 0.5f + 0.5f) * v.Width - 0.5f; };
        auto py = [&](float n) { return v.Y + (0.5f - n * 0.5f) * v.Height - 0.5f; };
        struct V {
            float x, y, z, rhw, u, v;
        } q[4] = {{px(x0), py(y1), 0, 1, x0, y1}, {px(x1), py(y1), 0, 1, x1, y1}, {px(x0), py(y0), 0, 1, x0, y0},
                  {px(x1), py(y0), 0, 1, x1, y0}};
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
    }
    sb->Apply();
    sb->Release();
}

bool begin_draw(DrawCtx &ctx, bool remix_ok = true)
{
    IDirect3DDevice9 *d = host3d::dev();
    if (!d) return false;
    g_draw_serial++;
    g_fx_tint_draw = nullptr;
    apply_render_states(d);
    bool ps = g_st.pixel_shader != 0;
    apply_texture_stages(d, !ps); // may copy a render target (outside the scene) first
    host3d::begin_scene();
    IDirect3DPixelShader9 *hps = ps ? ps_host_shader() : nullptr;
    set_ps(d, hps);
    if (hps) upload_ps_constants(d);
    else if (ps) apply_pixel_shader_fallback(d);
    uint32_t h = g_st.vertex_shader;
    if (g_cfg.remix_mode) remix_count_frame();
    g_remix_sky_buffers = false;
    if (g_remix_blend_dirty) { // the previous draw was skinned
        d->SetRenderState(D3DRS_VERTEXBLEND, D3DVBF_DISABLE);
        d->SetRenderState(D3DRS_INDEXEDVERTEXBLENDENABLE, FALSE);
        g_remix_blend_dirty = false;
    }
    if (g_remix_2d_dirty) { // the previous draw was HUD: the game's transforms back (Remix's camera reads them)
        d->SetTransform(D3DTS_WORLD, &g_st.transforms[6]);
        d->SetTransform(D3DTS_VIEW, &g_st.transforms[0]);
        d->SetTransform(D3DTS_PROJECTION, &g_st.transforms[1]);
        g_remix_2d_dirty = false;
    }
    if (g_remix_sky_viewport) { // the previous draw was the sky
        set_viewport_depth(-1, -1);
        g_remix_sky_viewport = false;
    }
    // The game's full-screen effects (glare / bloom, colour passes) read its own rasterized frame: under Remix that
    // frame is the unlit, overbright one, so its glow went over the path-traced picture whatever the exposure.
    if (g_cfg.remix_mode && !g_cfg.remix_postfx)
        for (int s = 0; s < 4; s++)
            if (is_render_target_texture(g_tex_sent[s])) {
                g_remix_post_skipped++;
                g_st.draws_skipped++;
                return false;
            }
    if (vs_is_fvf(h)) {
        if (h) {
            if (g_remix_world_dirty) { // the game's own fixed-function draws use its WORLD
                d->SetTransform(D3DTS_WORLD, &g_st.transforms[6]);
                g_remix_world_dirty = false;
            }
            set_vs(d, nullptr);
            set_fvf(d, h);
            apply_fvf_texture_scale(d);
            ctx.path = Path::Fvf;
            ctx.fvf = h;
        }
    } else if (VertexShader *vs = vs_from_handle(h)) {
        if (g_cfg.remix_mode && remix_ok && remix_begin(d, vs, ps, &ctx.remix_colour)) {
            ctx.path = Path::Prog;
            ctx.vs = vs;
            ctx.remix = true;
            ctx.remix_skin = vs->remix_kind == 4;
        } else if (g_cfg.remix_mode && remix_ok && remix_begin_2d(d, vs, &ctx.remix_particle)) {
            ctx.path = Path::Prog;
            ctx.vs = vs;
            ctx.remix2d = true;
        } else if (IDirect3DVertexShader9 *hv = vs_host_shader(vs)) {
            const uint32_t *sp = (const uint32_t *)_AddressOfReturnAddress();
            g_fx_tint_draw = fx_tint_for_draw(sp);
            if (render_state()[XRS_ALPHABLENDENABLE] && !g_cfg.remix_mode && from_particle_code(sp)) {
                stain_scan_particles(sp);
                draw_stains(d); // once a frame, before the first particle
            }
            soft_particle_draw(d, vs, hps, sp, &hv);
            set_vs(d, hv);
            upload_vs_constants(d);
            ctx.path = Path::Prog;
            ctx.vs = vs;
            if (g_cfg.remix_mode) g_remix_shader_draws++;
        }
    }
    if (ctx.path == Path::None) {
        g_st.draws_skipped++;
        return false;
    }
    // Vertex shaders compute the fog factor themselves (oFog -> table function): D3D9 vertex fog.
    DWORD fog_table = ctx.path == Path::Prog ? D3DFOG_NONE : render_state()[XRS_FOGTABLEMODE];
    if (fog_table != g_fog_table_sent) {
        d->SetRenderState(D3DRS_FOGTABLEMODE, fog_table);
        g_fog_table_sent = fog_table;
    }
    g_st.draws++;
    if (g_probe_left)
        probe_draw(!g_cfg.remix_mode ? "no remix mode"
                   : ctx.remix_skin   ? "remix: skinned"
                   : ctx.remix_particle ? "remix: particle rebuilt in 3D"
                   : ctx.remix2d      ? "remix: HUD"
                   : ctx.remix        ? (ctx.remix_colour ? "remix: fixed-function with colour" : "remix: fixed-function")
                   : ctx.path == Path::Prog ? "remix: left on its shader (Remix does not see it)"
                                            : "remix: game fixed-function");
    return true;
}

// A vertex-program draw's converted vertices (g_conv, *stride bytes each) and declaration: as they are for the
// translated shader, or repacked with standard usages for a remix draw (*stride updated).
const uint8_t *prog_vertices(const DrawCtx &ctx, uint32_t count, uint32_t *stride)
{
    if (ctx.remix_skin) {
        set_decl(host3d::dev(), remix_skin_decl(ctx.vs));
        const uint8_t *data = remix_skin_pack(ctx.vs, count, *stride, stride);
        remix_skin_matrices(host3d::dev(), ctx.vs);
        return data;
    }
    if (ctx.remix2d) {
        set_decl(host3d::dev(), remix2d_decl(ctx.vs));
        return remix2d_pack(ctx.vs, count, *stride, stride, ctx.remix_particle);
    }
    if (!ctx.remix) {
        set_decl(host3d::dev(), decl_for(ctx.vs));
        if (const FxTint *t = g_fx_tint_draw) { // fx_tint.txt: the particle's colour (v3) replaced, opacity scaled
            g_fx_tint_draw = nullptr;
            int e = -1;
            for (uint32_t i = 0; i < ctx.vs->num_elements; i++)
                if (ctx.vs->elements[i].reg == 3) e = (int)i;
            if (e >= 0) {
                uint8_t *v = (uint8_t *)g_conv.data() + 16 * e;
                for (uint32_t i = 0; i < count; i++, v += *stride) {
                    float *c = (float *)v;
                    for (int k = 0; k < 3; k++) c[k] = t->rgb[k];
                    c[3] = std::min(1.0f, c[3] * t->alpha);
                }
                g_fx_tinted++;
            }
        }
        if (g_probe_last && g_probe_last->verts.empty() && count) { // the probe: what the first vertices carry
            const float *v = (const float *)g_conv.data();
            uint32_t n = *stride / 4, shown = count < 2 ? count : 2;
            char buf[48];
            for (uint32_t i = 0; i < shown; i++) {
                g_probe_last->verts += i ? " / " : "";
                for (uint32_t j = 0; j < n && j < 40; j++) {
                    snprintf(buf, sizeof buf, "%s%s%.3g", j && j % 4 == 0 ? " |" : "", j ? " " : "", v[i * n + j]);
                    g_probe_last->verts += buf;
                }
            }
            g_probe_last = nullptr;
        }
        return (const uint8_t *)g_conv.data();
    }
    set_decl(host3d::dev(), remix_decl(ctx.vs, ctx.remix_colour));
    const uint8_t *data = remix_pack(ctx.vs, ctx.remix_colour, count, *stride, stride);
    if (g_remix_sky_report_verts) {
        g_remix_sky_report_verts = false;
        RemixLayout l = remix_layout(ctx.vs, ctx.remix_colour);
        logf("[remix]   %u vertices, stride %u, offsets pos %d normal %d colour %d uv0 %d uv1 %d", count, *stride, l.off[0], l.off[1],
             l.off[2], l.off[3], l.off[4]);
        for (uint32_t v = 0; v < count && v < 3; v++) {
            const uint8_t *p = data + (size_t)v * *stride;
            float pos[3] = {}, uv0[2] = {}, uv1[2] = {};
            uint32_t col = 0;
            if (l.off[0] >= 0) memcpy(pos, p + l.off[0], 12);
            if (l.off[2] >= 0) memcpy(&col, p + l.off[2], 4);
            if (l.off[3] >= 0) memcpy(uv0, p + l.off[3], 8);
            if (l.off[4] >= 0) memcpy(uv1, p + l.off[4], 8);
            logf("[remix]   vertex %u: pos %g %g %g colour 0x%08x uv0 %g %g uv1 %g %g", v, pos[0], pos[1], pos[2], col, uv0[0], uv0[1],
                 uv1[0], uv1[1]);
        }
    }
    return data;
}

// A remix sky draw (g_remix_sky_buffers) from managed vertex / index buffers (they survive device resets) instead of
// the UP calls; stream 0 and the indices are unbound afterwards, as the UP calls leave them.
// One set of buffers per sky draw of the frame (the n-th sky draw uses set n): the sky's vertices do not change from
// frame to frame, but there can be several sky draws (3 in level 0) and with one shared set each draw rewrote it.
// Rewriting a buffer the GPU may still be reading made the CPU wait for it every frame (60 -> ~25 fps under Remix).
struct SkyBuffers {
    IDirect3DVertexBuffer9 *vb = nullptr;
    IDirect3DIndexBuffer9 *ib = nullptr;
    UINT vb_size = 0, ib_size = 0;
    std::vector<uint8_t> vb_data, ib_data;
};
SkyBuffers g_sky_sets[8];

bool sky_buffer_draw(D3DPRIMITIVETYPE type, UINT prims, UINT nverts, const void *verts, UINT stride, const uint16_t *idx, UINT nidx)
{
    IDirect3DDevice9 *d = host3d::dev();
    SkyBuffers &sb = g_sky_sets[g_sky_slot < 8 ? g_sky_slot : 7];
    g_sky_slot++;
    UINT vbytes = nverts * stride, ibytes = nidx * 2;
    if (vbytes > sb.vb_size) {
        if (sb.vb) sb.vb->Release();
        sb.vb = nullptr;
        sb.vb_size = 0;
        sb.vb_data.clear();
        if (FAILED(d->CreateVertexBuffer(vbytes, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &sb.vb, nullptr))) return false;
        sb.vb_size = vbytes;
    }
    if (ibytes > sb.ib_size) {
        if (sb.ib) sb.ib->Release();
        sb.ib = nullptr;
        sb.ib_size = 0;
        sb.ib_data.clear();
        if (FAILED(d->CreateIndexBuffer(ibytes, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &sb.ib, nullptr))) return false;
        sb.ib_size = ibytes;
    }
    void *p = nullptr;
    if (sb.vb_data.size() != vbytes || memcmp(sb.vb_data.data(), verts, vbytes)) {
        if (FAILED(sb.vb->Lock(0, vbytes, &p, 0))) return false;
        memcpy(p, verts, vbytes);
        sb.vb->Unlock();
        sb.vb_data.assign((const uint8_t *)verts, (const uint8_t *)verts + vbytes);
        g_sky_uploads++;
    }
    if (nidx && (sb.ib_data.size() != ibytes || memcmp(sb.ib_data.data(), idx, ibytes))) {
        if (FAILED(sb.ib->Lock(0, ibytes, &p, 0))) return false;
        memcpy(p, idx, ibytes);
        sb.ib->Unlock();
        sb.ib_data.assign((const uint8_t *)idx, (const uint8_t *)idx + ibytes);
        g_sky_uploads++;
    }
    d->SetStreamSource(0, sb.vb, 0, stride);
    if (nidx) {
        d->SetIndices(sb.ib);
        d->DrawIndexedPrimitive(type, 0, 0, nverts, 0, prims);
        d->SetIndices(nullptr);
    } else {
        d->DrawPrimitive(type, 0, prims);
    }
    d->SetStreamSource(0, nullptr, 0, 0);
    static bool noted;
    if (!noted) {
        noted = true;
        logf("[remix] sky drawn from vertex buffers (%u vertices, %u indices)", nverts, nidx);
    }
    return true;
}

void draw_up(uint32_t xprim, uint32_t verts, const void *data, uint32_t stride)
{
    Prim p = conv_prim(xprim, verts);
    if (!p.count) return;
    if (g_remix_sky_buffers &&
        sky_buffer_draw(p.type, p.count, verts, data, stride, p.quads ? quad_indices(verts / 4) : nullptr, p.quads ? p.count * 3 : 0))
        return;
    perf::add_draw(verts, verts * stride);
    IDirect3DDevice9 *d = host3d::dev();
    if (p.quads)
        d->DrawIndexedPrimitiveUP(p.type, 0, verts, p.count, quad_indices(verts / 4), D3DFMT_INDEX16, data, stride);
    else
        d->DrawPrimitiveUP(p.type, p.count, data, stride);
}

void draw_indexed_up(uint32_t xprim, uint32_t nidx, const uint16_t *idx, const void *verts, uint32_t stride)
{
    if (!nidx) return;
    uint32_t mn = 0xFFFF, mx = 0;
    for (uint32_t i = 0; i < nidx; i++) {
        if (idx[i] < mn) mn = idx[i];
        if (idx[i] > mx) mx = idx[i];
    }
    Prim p = conv_prim(xprim, nidx);
    if (!p.count) return;
    perf::add_draw(mx - mn + 1, (mx - mn + 1) * stride);
    // Indices are rebased to the first vertex used and the data pointer moved to it, so MinVertexIndex is 0.
    // Microsoft's D3D9 reads only from MinVertexIndex on, but DXVK copies from vertex 0, and verts may point
    // before valid memory (DrawIndexedVertices passes the converted block minus mn vertices).
    const uint16_t base = (uint16_t)mn;
    if (p.quads) {
        g_tmp_indices.resize(p.count * 3);
        for (uint32_t q = 0; q < nidx / 4; q++) {
            const uint16_t *s = idx + q * 4;
            uint16_t *o = &g_tmp_indices[q * 6];
            o[0] = s[0] - base; o[1] = s[1] - base; o[2] = s[2] - base;
            o[3] = s[0] - base; o[4] = s[2] - base; o[5] = s[3] - base;
        }
        idx = g_tmp_indices.data();
    } else if (base) {
        g_tmp_indices.resize(nidx);
        for (uint32_t i = 0; i < nidx; i++) g_tmp_indices[i] = idx[i] - base;
        idx = g_tmp_indices.data();
    }
    if (g_remix_sky_buffers && sky_buffer_draw(p.type, p.count, mx - mn + 1, (const uint8_t *)verts + (size_t)mn * stride, stride, idx,
                                               p.quads ? p.count * 3 : nidx))
        return;
    host3d::dev()->DrawIndexedPrimitiveUP(p.type, 0, mx - mn + 1, p.count, idx, D3DFMT_INDEX16,
                                          (const uint8_t *)verts + (size_t)mn * stride, stride);
}

const uint8_t *stream_data(uint32_t stream)
{
    VertexBuffer *vb = g_st.streams[stream].vb;
    return vb ? (const uint8_t *)phys_to_virt(vb->Data) : nullptr;
}

} // namespace

// Pre-transformed (XYZRHW) vertices carry Xbox screen pixels, but host render targets are scale_x/y() times
// larger: copy vertices [first, first+count) with x/y scaled. Returns a pointer usable with the original
// indices (the copy offset by -first vertices); other paths get `data` back unchanged.
std::vector<uint8_t> g_rhw;
const uint8_t *scale_rhw(const DrawCtx &ctx, const void *data, uint32_t first, uint32_t count, uint32_t stride)
{
    auto *src = (const uint8_t *)data;
    float sx = target_scale_x(), sy = target_scale_y();
    if (ctx.path != Path::Fvf || (ctx.fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW || (sx == 1 && sy == 1) || !src) return src;
    perf::Scope perf_scope(perf::kConvert);
    g_rhw.assign(src + (size_t)first * stride, src + (size_t)(first + count) * stride);
    for (uint32_t v = 0; v < count; v++) {
        float *p = (float *)&g_rhw[(size_t)v * stride];
        p[0] *= sx;
        p[1] *= sy;
    }
    return g_rhw.data() - (size_t)first * stride;
}

// ---- HLE draw functions ----

void __stdcall D3DDevice_DrawVerticesUP(uint32_t PrimitiveType, uint32_t VertexCount, const void *pVertexStreamZeroData,
                                        uint32_t VertexStreamZeroStride)
{
    DTRACE("%u, %u, %p, %u", PrimitiveType, VertexCount, pVertexStreamZeroData, VertexStreamZeroStride);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) {
        uint32_t stride = convert_vertices(ctx.vs, 0, VertexCount, (const uint8_t *)pVertexStreamZeroData, VertexStreamZeroStride);
        debug_draw("DrawVerticesUP", ctx, PrimitiveType, VertexCount, g_conv.data(), stride / 4);
        const uint8_t *data = prog_vertices(ctx, VertexCount, &stride);
        draw_up(PrimitiveType, VertexCount, data, stride);
        return;
    }
    debug_draw("DrawVerticesUP", ctx, PrimitiveType, VertexCount, (const float *)pVertexStreamZeroData, VertexStreamZeroStride / 4);
    draw_up(PrimitiveType, VertexCount, scale_rhw(ctx, pVertexStreamZeroData, 0, VertexCount, VertexStreamZeroStride),
            VertexStreamZeroStride);
}

void __stdcall D3DDevice_DrawVertices(uint32_t PrimitiveType, uint32_t StartVertex, uint32_t VertexCount)
{
    DTRACE("%u, %u, %u", PrimitiveType, StartVertex, VertexCount);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) {
        uint32_t stride = convert_vertices(ctx.vs, StartVertex, VertexCount, nullptr, 0);
        debug_draw("DrawVertices", ctx, PrimitiveType, VertexCount, g_conv.data(), stride / 4);
        const uint8_t *data = prog_vertices(ctx, VertexCount, &stride);
        draw_up(PrimitiveType, VertexCount, data, stride);
        return;
    }
    debug_draw("DrawVertices", ctx, PrimitiveType, VertexCount, nullptr, 0);
    const uint8_t *base = stream_data(0);
    uint32_t stride = g_st.streams[0].stride;
    if (!base || !stride) return;
    draw_up(PrimitiveType, VertexCount, scale_rhw(ctx, base, StartVertex, VertexCount, stride) + (size_t)StartVertex * stride, stride);
}

// --debug-frame: for indexed draws whose declaration has a packed normal (NORMPACKED3), write indices,
// positions and the raw normal dwords to a CSV, to check the normal decoding against the geometry.
void dump_packed_normal_geometry(const VertexShader *vs, uint32_t prim, uint32_t count, const uint16_t *idx, uint32_t mn, uint32_t mx)
{
    const VertexElement *pos = nullptr, *nrm = nullptr;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        if (vs->elements[i].reg == 0) pos = &vs->elements[i];
        if (vs->elements[i].xtype == 0x16) nrm = &vs->elements[i];
    }
    if (!pos || !nrm || pos->xtype != 0x32 || g_cfg.screenshot_dir.empty()) return;
    char name[64];
    snprintf(name, sizeof name, "\\f%u_d%u_geom.csv", g_frame_count.load() + 1, g_draw_serial);
    FILE *f = _wfopen((g_cfg.screenshot_dir + widen(name)).c_str(), L"w");
    if (!f) return;
    fprintf(f, "prim,%u\n", prim);
    for (uint32_t i = 0; i < count && i < 3000; i++) fprintf(f, "i,%u\n", idx[i]);
    auto data = [&](const VertexElement *e) {
        const uint8_t *b = stream_data(e->stream);
        uint32_t st = g_st.streams[e->stream].stride ? g_st.streams[e->stream].stride : vs->stream_stride[e->stream];
        return std::make_pair(b, st);
    };
    auto [pb, ps] = data(pos);
    auto [nb, ns] = data(nrm);
    if (pb && nb)
        for (uint32_t v = mn; v <= mx && v < mn + 4000; v++) {
            float p[3];
            uint32_t n;
            memcpy(p, pb + (size_t)v * ps + pos->offset, 12);
            memcpy(&n, nb + (size_t)v * ns + nrm->offset, 4);
            fprintf(f, "v,%u,%g,%g,%g,0x%08x\n", v, p[0], p[1], p[2], n);
        }
    fclose(f);
}

void __stdcall D3DDevice_DrawIndexedVertices(uint32_t PrimitiveType, uint32_t VertexCount, const uint16_t *pIndexData)
{
    DTRACE("%u, %u, %p", PrimitiveType, VertexCount, pIndexData);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx) || !pIndexData || !VertexCount) return;
    if (ctx.path == Path::Prog) {
        uint32_t mn = 0xFFFF, mx = 0;
        for (uint32_t i = 0; i < VertexCount; i++) {
            if (pIndexData[i] < mn) mn = pIndexData[i];
            if (pIndexData[i] > mx) mx = pIndexData[i];
        }
        uint32_t stride = convert_vertices(ctx.vs, mn, mx - mn + 1, nullptr, 0);
        debug_draw("DrawIndexedVertices", ctx, PrimitiveType, VertexCount, g_conv.data(), stride / 4);
        if (debug_frame_active() && !g_cfg.debug_frame_end) // single debug frames only (ranges stay fast)
            dump_packed_normal_geometry(ctx.vs, PrimitiveType, VertexCount, pIndexData, mn, mx);
        const uint8_t *data = prog_vertices(ctx, mx - mn + 1, &stride);
        // indices refer to vertex 0: point the data "mn vertices before" the converted block
        draw_indexed_up(PrimitiveType, VertexCount, pIndexData, data - (size_t)mn * stride, stride);
        return;
    }
    const uint8_t *base = stream_data(0);
    uint32_t stride = g_st.streams[0].stride;
    if (!base || !stride) return;
    if (ctx.path == Path::Fvf && (ctx.fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) {
        uint32_t mn = 0xFFFF, mx = 0;
        for (uint32_t i = 0; i < VertexCount; i++) {
            mn = pIndexData[i] < mn ? pIndexData[i] : mn;
            mx = pIndexData[i] > mx ? pIndexData[i] : mx;
        }
        base = scale_rhw(ctx, base, mn, mx - mn + 1, stride);
    }
    draw_indexed_up(PrimitiveType, VertexCount, pIndexData, base, stride);
}

// ---- push-buffer draws (immediate mode / inline arrays) ----

void draw_immediate(uint32_t prim, const float *verts, uint32_t count, uint32_t attr_mask)
{
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    g_draw_api = "immediate";
    bool ok = begin_draw(ctx, true);
    g_draw_api = "buffer";
    if (!ok) return;
    if (ctx.path == Path::Prog && ctx.remix) {
        // Remix mode: the per-element block the remix packing reads (convert_vertices' layout: a float4 per declared
        // element, in declaration order), from the 16 attribute slots (slot n = register vn). RenderWare draws its
        // effects (particles, hit debris) in immediate mode.
        uint32_t ne = ctx.vs->num_elements;
        if (g_conv.size() < (size_t)count * ne * 4) g_conv.resize((size_t)count * ne * 4);
        for (uint32_t v = 0; v < count; v++)
            for (uint32_t i = 0; i < ne; i++) memcpy(&g_conv[((size_t)v * ne + i) * 4], verts + v * 64 + (ctx.vs->elements[i].reg & 15) * 4, 16);
        uint32_t stride = ne * 16;
        const uint8_t *data = prog_vertices(ctx, count, &stride);
        draw_up(prim, count, data, stride);
        static bool noted;
        if (!noted) {
            noted = true;
            logf("[remix] immediate-mode draws go to Remix too (first: shader %p, %u vertices)", ctx.vs, count);
        }
        return;
    }
    if (ctx.path == Path::Prog) { // the 16 attribute slots are exactly the shader's v0-v15
        debug_draw("immediate", ctx, prim, count, verts, 64);
        uint32_t mask = (attr_mask | vs_input_mask(ctx.vs) | 1u) & 0xFFFF, n = 0;
        uint8_t slot[16];
        for (uint32_t i = 0; i < 16; i++)
            if (mask & (1u << i)) slot[n++] = (uint8_t)i;
        if (n == 16) { // every slot: no smaller layout (not seen so far)
            KNOTE_ONCE("immediate-mode draw with all 16 attributes (256-byte vertices)");
            set_decl(host3d::dev(), decl_imm16());
            draw_up(prim, count, verts, 256);
            return;
        }
        KNOTE_ONCE("immediate-mode draws send %u of 16 attributes (mask 0x%x, %u-byte vertices)", n, mask, n * 16);
        if (g_imm_pack.size() < (size_t)count * n * 4) g_imm_pack.resize((size_t)count * n * 4);
        float *o = g_imm_pack.data();
        for (uint32_t v = 0; v < count; v++)
            for (uint32_t k = 0; k < n; k++, o += 4) memcpy(o, verts + v * 64 + slot[k] * 4, 16);
        set_decl(host3d::dev(), decl_imm(mask));
        draw_up(prim, count, g_imm_pack.data(), n * 16);
        return;
    }
    uint32_t fvf = ctx.fvf;
    // Rebuild the vertices in the current FVF layout from the 16 attribute slots
    // (0 position, 2 normal, 3 diffuse, 4 specular, 9.. texture coordinates).
    uint32_t stride = fvf_stride(fvf);
    std::vector<uint8_t> buf(stride * count);
    for (uint32_t v = 0; v < count; v++) {
        const float(*a)[4] = (const float(*)[4])(verts + v * 64);
        uint8_t *o = &buf[v * stride];
        auto putf = [&](float f) { memcpy(o, &f, 4); o += 4; };
        auto putc = [&](const float *c) {
            auto b = [](float x) { int i = (int)(x * 255.0f + 0.5f); return (uint32_t)(i < 0 ? 0 : i > 255 ? 255 : i); };
            uint32_t col = b(c[3]) << 24 | b(c[0]) << 16 | b(c[1]) << 8 | b(c[2]);
            memcpy(o, &col, 4);
            o += 4;
        };
        switch (fvf & D3DFVF_POSITION_MASK) {
        case D3DFVF_XYZRHW: // Xbox screen pixels -> render scale
            putf(a[0][0] * target_scale_x()); putf(a[0][1] * target_scale_y()); putf(a[0][2]); putf(a[0][3]);
            break;
        default: putf(a[0][0]); putf(a[0][1]); putf(a[0][2]); break;
        }
        if (fvf & D3DFVF_NORMAL) { putf(a[2][0]); putf(a[2][1]); putf(a[2][2]); }
        if (fvf & D3DFVF_DIFFUSE) putc(a[3]);
        if (fvf & D3DFVF_SPECULAR) putc(a[4]);
        uint32_t tc = (fvf >> 8) & 0xF;
        for (uint32_t i = 0; i < tc; i++) {
            static const uint32_t n[4] = {2, 3, 4, 1};
            uint32_t k = n[(fvf >> (16 + 2 * i)) & 3];
            for (uint32_t c = 0; c < k; c++) putf(a[9 + i][c]);
        }
    }
    draw_up(prim, count, buf.data(), stride);
}

void draw_inline_array(uint32_t prim, const uint32_t *data, uint32_t dwords)
{
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) { // inline data uses the stream-0 layout of the declaration
        uint32_t in_stride = ctx.vs->stream_stride[0];
        if (!in_stride) return;
        uint32_t count = dwords * 4 / in_stride;
        uint32_t stride = convert_vertices(ctx.vs, 0, count, (const uint8_t *)data, in_stride);
        const uint8_t *verts = prog_vertices(ctx, count, &stride);
        draw_up(prim, count, verts, stride);
        return;
    }
    uint32_t stride = fvf_stride(ctx.fvf);
    if (!stride) return;
    draw_up(prim, dwords * 4 / stride, scale_rhw(ctx, data, 0, dwords * 4 / stride, stride), stride);
}

// ---- screenshots ----

void screenshot_now(const char *tag)
{
    if (g_cfg.screenshot_dir.empty() || !host3d::dev()) return;
    CreateDirectoryW(g_cfg.screenshot_dir.c_str(), nullptr);
    std::wstring path = g_cfg.screenshot_dir + L"\\" + widen(tag) + L".png";
    bool ok = save_screenshot(path.c_str());
    logf("screenshot %s: %s", narrow(path).c_str(), ok ? "saved" : "FAILED");
}

bool save_screenshot(const wchar_t *path)
{
    IDirect3DDevice9 *d = host3d::dev();
    if (!d) return false;
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    RECT frame, pic; // the picture as shown in the window, without black bars
    host3d::frame_layout(&frame, &pic);
    bool ok = save_surface_png(bb, path, false, &pic);
    bb->Release();
    return ok;
}

// A render target surface (32-bit) as PNG: colour (opaque), or with alpha_as_gray its alpha channel;
// only the `crop` rectangle when given.
bool save_surface_png(IDirect3DSurface9 *src, const wchar_t *path, bool alpha_as_gray, const RECT *crop)
{
    IDirect3DDevice9 *d = host3d::dev();
    IDirect3DSurface9 *sys = nullptr;
    D3DSURFACE_DESC desc;
    src->GetDesc(&desc);
    D3DFORMAT format = desc.Format;
    UINT full_w = desc.Width, full_h = desc.Height;
    if (crop) {
        desc.Width = crop->right - crop->left;
        desc.Height = crop->bottom - crop->top;
    }
    bool ok = false;
    if (SUCCEEDED(d->CreateOffscreenPlainSurface(full_w, full_h, format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(d->GetRenderTargetData(src, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, crop, D3DLOCK_READONLY))) {
            std::vector<uint8_t> px(desc.Width * desc.Height * 4);
            for (UINT y = 0; y < desc.Height; y++) {
                memcpy(&px[y * desc.Width * 4], (uint8_t *)lr.pBits + y * lr.Pitch, desc.Width * 4);
                for (UINT x = 0; x < desc.Width; x++) {
                    uint8_t *p = &px[(y * desc.Width + x) * 4];
                    if (alpha_as_gray) p[0] = p[1] = p[2] = p[3];
                    p[3] = 0xFF;
                }
            }
            sys->UnlockRect();
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IWICImagingFactory *f = nullptr;
            IWICStream *st = nullptr;
            IWICBitmapEncoder *enc = nullptr;
            IWICBitmapFrameEncode *fr = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
                SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
                SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
                SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(desc.Width, desc.Height))) {
                WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
                fr->SetPixelFormat(&pf);
                ok = SUCCEEDED(fr->WritePixels(desc.Height, desc.Width * 4, (UINT)px.size(), px.data())) &&
                     SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
            }
            if (fr) fr->Release();
            if (enc) enc->Release();
            if (st) st->Release();
            if (f) f->Release();
        }
    }
    if (sys) sys->Release();
    return ok;
}

// ---- table ----

#define H(addr, fn, params, ret) {addr, #fn, (void *)&fn, params, ret}

static const Hle kTable[] = {
    H(0x00269c90, D3DDevice_DrawVerticesUP, "s s s s", false),
    H(0x00269e40, D3DDevice_DrawVertices, "s s s", false),
    H(0x00269f10, D3DDevice_DrawIndexedVertices, "s s s", false),
};

const Hle *hle_draw_table(size_t *count)
{
    *count = sizeof kTable / sizeof kTable[0];
    return kTable;
}

} // namespace xd3d
