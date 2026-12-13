// Point and click in the game's menus (fe/menu_mouse.cpp).
#pragma once

#include <cstddef>

namespace apt {
class Movie;
}

// Adds the mouse to a front-end movie that uses the menus' BkMenuList: at frame 0, the first page to define the class
// wraps BkMenuList.prototype.ProcessInput (called by every page's Update once per frame). Throws apt::Error.
void menu_mouse_patch(apt::Movie &mv);
// true if the movie's data mentions BkMenuList (a page with a menu)
bool menu_mouse_wanted(const void *data, size_t size);
// Once per front-end update (fe/calls.cpp): the cursor to the pages, clicks and wheel notches to menu inputs.
void menu_mouse_update();
