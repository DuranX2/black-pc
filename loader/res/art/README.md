# The port's icon and installer art

Original artwork for the BLACK PC port (not the game's): a heavy letter B with a bullet hole.

- `icon.svg`: 32 px and up; `icon-small.svg`: 20-24 px (no cracks); `icon-tiny.svg`: 16 px (no hole)
- `wizard.svg`: the installer's side image (164 x 314; uses icon-256.png, a 256 px render of icon.svg)

Rebuilding (rsvg-convert and Python with Pillow): render each size to PNG, then pack `../black.ico` (256 px as PNG,
the others as 32-bit images) and the installer's `wizard*.bmp` (1x and 2x). The game window and the shortcuts show
the game's own icon once the setup has found the player's copy (src/game_icon.cpp).
