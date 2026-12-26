// The port's own blood textures (d3d/blood_tex.cpp): pixels 0xAARRGGBB, rows top to bottom.
#pragma once

#include <cstdint>
#include <vector>

namespace bloodtex {

std::vector<uint32_t> mist(int n);   // n x n: a soft red-haze puff (white; the particle's colour makes it red)
std::vector<uint32_t> drops(int n);  // n x n: a splatter (white)
std::vector<uint32_t> stains(int tile); // 4 x 8 tiles of tile pixels: dark red splats for the stains

} // namespace bloodtex
