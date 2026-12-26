// The blood textures, drawn by the port (no files needed): the enemy-hit particle as a red mist or a splatter, and
// the 4 x 8 atlas of splats the stains use. Pixels are 0xAARRGGBB (D3DFMT_A8R8G8B8). A file in fx_textures\ (the
// particle's texture hash, or stains.png) is used in their place. Shapes: a blob is a disc whose radius wobbles with
// the angle (a few sines), soft at the edge; splats add streaks (blobs shrinking outward) and loose droplets.
#include "d3d/blood_tex.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace bloodtex {
namespace {

struct Rng {
    uint32_t s;
    float next() // 0..1
    {
        s = s * 1664525u + 1013904223u;
        return (s >> 8) * (1.0f / 16777216.0f);
    }
    float range(float a, float b) { return a + (b - a) * next(); }
};

// coverage of a wobbly disc at (x, y): 1 inside, 0 outside, a soft edge `soft` pixels wide
struct Blob {
    float cx, cy, r, wob;
    float phase[5];
    int waves;
    float at(float x, float y, float soft) const
    {
        float dx = x - cx, dy = y - cy, d = std::sqrt(dx * dx + dy * dy);
        if (d > r * (1 + wob * 2.3f) + soft) return 0;
        float a = std::atan2(dy, dx), rr = r;
        for (int i = 0; i < waves; i++) rr += r * wob / (i + 1) * std::sin((i + 2) * a + phase[i]);
        return std::clamp((rr - d) / soft + 0.5f, 0.0f, 1.0f);
    }
};

Blob blob(Rng &g, float cx, float cy, float r, float wob, int waves)
{
    Blob b{cx, cy, r, wob, {}, waves};
    for (float &p : b.phase) p = g.range(0, 6.2831853f);
    return b;
}

// A splat of size n centred in the square: alpha in a[], 0-1. main: the central blob's radius as a share of n.
void splat(std::vector<float> &a, int n, Rng &g, float main, int streaks, int drops, float soft)
{
    a.assign((size_t)n * n, 0.0f);
    std::vector<Blob> bs;
    float c = n * 0.5f;
    bs.push_back(blob(g, c, c, n * main, 0.3f, 5));
    for (int s = 0; s < streaks; s++) {
        float ang = g.range(0, 6.2831853f), len = g.range(0.1f, 0.22f) * n, start = n * main * 0.75f;
        for (int k = 0; k <= 9; k++) {
            float t = k / 9.0f;
            bs.push_back(blob(g, c + std::cos(ang) * (start + len * t), c + std::sin(ang) * (start + len * t),
                              ((1 - t) * 0.055f + 0.015f) * n, 0.1f, 2));
        }
    }
    for (int k = 0; k < drops; k++) {
        float ang = g.range(0, 6.2831853f), d = g.range(0.27f, 0.44f) * n;
        bs.push_back(blob(g, c + std::cos(ang) * d, c + std::sin(ang) * d, g.range(0.012f, 0.035f) * n, 0.15f, 2));
    }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float v = 0;
            for (const Blob &b : bs) v = std::max(v, b.at(x + 0.5f, y + 0.5f, soft));
            float edge = std::clamp(std::min(std::min(x, y), std::min(n - 1 - x, n - 1 - y)) / 3.0f, 0.0f, 1.0f);
            a[(size_t)y * n + x] = v * edge;
        }
}

uint32_t argb(float a, float r, float g, float b)
{
    auto q = [](float v) { return (uint32_t)std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f); };
    return q(a) << 24 | q(r) << 16 | q(g) << 8 | q(b);
}

// smooth value noise in 0..1, period `cells` across n pixels
float noise(const std::vector<float> &grid, int cells, float x, float y)
{
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    float fx = x - x0, fy = y - y0;
    fx = fx * fx * (3 - 2 * fx);
    fy = fy * fy * (3 - 2 * fy);
    auto at = [&](int i, int j) { return grid[(size_t)((j % cells + cells) % cells) * cells + (i % cells + cells) % cells]; };
    float a = at(x0, y0) + (at(x0 + 1, y0) - at(x0, y0)) * fx, b = at(x0, y0 + 1) + (at(x0 + 1, y0 + 1) - at(x0, y0 + 1)) * fx;
    return a + (b - a) * fy;
}

} // namespace

std::vector<uint32_t> mist(int n)
{
    Rng g{11};
    std::vector<float> octave[4];
    const int cells[4] = {4, 8, 16, 32};
    for (int o = 0; o < 4; o++) {
        octave[o].resize((size_t)cells[o] * cells[o]);
        for (float &v : octave[o]) v = g.next();
    }
    std::vector<uint32_t> px((size_t)n * n);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float nz = 0, w = 0.5f;
            for (int o = 0; o < 4; o++, w *= 0.5f) nz += w * noise(octave[o], cells[o], x * cells[o] / (float)n, y * cells[o] / (float)n);
            nz /= 0.9375f;
            float r = std::sqrt((x - n * 0.5f + 0.5f) * (x - n * 0.5f + 0.5f) + (y - n * 0.5f + 0.5f) * (y - n * 0.5f + 0.5f)) / (n * 0.5f);
            float fall = std::pow(std::clamp(1 - r, 0.0f, 1.0f), 1.6f);
            float a = std::clamp((fall * (0.35f + 0.9f * nz) - 0.08f) / 0.92f, 0.0f, 1.0f);
            float v = 0.85f + 0.15f * nz;
            px[(size_t)y * n + x] = argb(a, v, v, v);
        }
    return px;
}

std::vector<uint32_t> drops(int n)
{
    Rng g{7};
    std::vector<float> a;
    splat(a, n, g, 0.21f, 8, 16, 2.0f);
    std::vector<uint32_t> px((size_t)n * n);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float d = std::sqrt((x - n * 0.5f) * (x - n * 0.5f) + (y - n * 0.5f) * (y - n * 0.5f)) / (n * 0.5f);
            float hx = x - n * 0.41f, hy = y - n * 0.39f;
            float hl = a[(size_t)y * n + x] > 0.5f ? 0.3f * std::exp(-(hx * hx + hy * hy) / (n * n * 0.0043f)) : 0;
            float v = std::clamp(0.75f + 0.25f * std::min(d, 1.0f) + hl, 0.0f, 1.0f);
            px[(size_t)y * n + x] = argb(a[(size_t)y * n + x], v, v, v);
        }
    return px;
}

std::vector<uint32_t> stains(int tile)
{
    const int w = 4 * tile, h = 8 * tile;
    std::vector<uint32_t> px((size_t)w * h, 0);
    std::vector<float> a;
    for (int k = 0; k < 32; k++) {
        Rng g{100u + (uint32_t)k * 7919u};
        splat(a, tile, g, g.range(0.17f, 0.23f), 4 + (int)(g.next() * 5), 6 + (int)(g.next() * 8), 1.5f);
        int ox = (k & 3) * tile, oy = (k >> 2) * tile;
        for (int y = 0; y < tile; y++)
            for (int x = 0; x < tile; x++) {
                float d = std::sqrt((x - tile * 0.5f) * (x - tile * 0.5f) + (y - tile * 0.5f) * (y - tile * 0.5f)) / (tile * 0.5f);
                float v = 0.6f + 0.4f * std::min(d, 1.0f); // thicker, so darker, in the middle
                px[(size_t)(oy + y) * w + ox + x] = argb(a[(size_t)y * tile + x] * 0.92f, 0.30f * v, 0.02f * v, 0.02f * v);
            }
    }
    return px;
}

} // namespace bloodtex
