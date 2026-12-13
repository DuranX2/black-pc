// Typing on the name-entry page (fe/name_typing.cpp).
#pragma once

namespace apt {
class Movie;
}

// The FEMain page virtualkeyboard: its Update also takes a key typed on the keyboard (after the ring report's
// wrapper, so fe/pages.cpp calls it after ring_reports). Throws apt::Error.
void name_typing_patch(apt::Movie &mv);
// Once per front-end update (fe/calls.cpp): the typed keys to the page, one at a time.
void name_typing_update();
