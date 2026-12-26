// The game's own icon from the player's default.xbe (game_icon.cpp).
#pragma once

#include <windows.h>

#include <string>

class Xbe;

namespace gameicon {

// Reads the XBE's title image: the window icons, and port\black.ico for the port's shortcuts (written once).
void prepare(const Xbe &xbe, const std::wstring &port_dir);
HICON icon(bool big); // null if the XBE has no usable title image

} // namespace gameicon
