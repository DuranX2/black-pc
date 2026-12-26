// First-run setup (setup.cpp): the player's own disc image or extracted folder, when no game is found.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace setup {

// The build's name ("NTSC-U", "PAL Europe") for a supported default.xbe, or empty; *hash gets its SHA-256.
using Verify = std::function<std::string(const std::vector<uint8_t> &xbe, std::string *hash)>;

// black.ini's game_path (the folder with default.xbe), or empty
std::wstring saved_game_dir(const std::wstring &port_dir);

// The setup window. True with game_dir = the folder holding a supported default.xbe; false if the player quit.
bool run(const std::wstring &port_dir, const Verify &verify, std::wstring &game_dir);

} // namespace setup
