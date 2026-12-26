# Blood effects for the PC port

BLACK is bloodless: bullet hits on enemies throw dark cloth scraps (texture `clothbits`). These files turn them
into blood. None of them contain game data.

- `fx_tint.txt` -> next to black.exe: the enemy-hit particles' colour (dark red) and opacity.
- `fx_textures\8eb857a9d146436c.png` -> `fx_textures\` next to black.exe: the particle texture (a red mist);
  `droplets_8eb857a9d146436c.png` is the droplet version (rename it to use it).
- `fx_textures\stains.png` -> `fx_textures\`: 4 x 8 splats for the stains sprayed onto surfaces behind hits
  (black.ini `blood_stains`).
- `make_blood.py <game folder> <out folder>`: writes every level's LevelDat.bin with the particles' motion changed
  (STYLE 'mist' or 'drops' at the top); run the port with `--game-override <out folder>`. The output is game data:
  keep it local.

NOTES.md "Blood (2026-12-25 / 26)" has how each part works.
