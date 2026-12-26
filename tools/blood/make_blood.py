# Builds a blood mod folder: every level's LevelDat.bin with the enemy hit debris (texture clothbits) behaving like
# blood. The game folder is untouched; run the port with --game-override <out>. Edit the values and run again:
#   python make_blood.py <game folder> <out folder>   (defaults: ..\game and .\blood next to this script)
# The files it writes are the game's data: keep them local (CLAUDE.md).
# The emitter template (0xE0 bytes, the same in every level) as the particle code FUN_0015B380 reads it:
#   distance along the particle's direction = BURST_SPEED*a + BURST_DECEL*a^2 + DRIFT*t - 0.05, a = min(t, 0.1)
#   plus (0, GRAVITY*t^2, 0); sizes in metres go SIZE_START -> SIZE_MID by 25% of LIFETIME, then -> SIZE_END.
import os, struct, sys

STYLE = 'mist'   # 'mist' (a red haze that spreads and hangs) or 'drops' (droplets that fall)
if STYLE == 'mist':
    LIFETIME    = 0.9    # seconds (game: 1.0)
    GRAVITY     = -0.6   # half the downward acceleration, m/s^2 (game: -1.0)
    BURST_SPEED = 6.0    # initial speed (game: 14.0)
    DRIFT       = 0.3    # speed after the burst (game: 0.5)
    SIZE_START  = 0.12   # metres (game: 0.10)
    SIZE_MID    = 0.35   # (game: 0.02)
    SIZE_END    = 0.55   # (game: 0.00)
else:
    LIFETIME    = 1.2
    GRAVITY     = -5.0   # real gravity would be -4.9
    BURST_SPEED = 10.0
    DRIFT       = 0.5
    SIZE_START  = 0.16
    SIZE_MID    = 0.12
    SIZE_END    = 0.05
COUNT       = 8      # template +0xD4, probably particles per hit (game: 8); untested

here = os.path.dirname(os.path.abspath(__file__))
game = os.path.join(sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', 'game'), 'levels')
out = os.path.join(sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, 'blood'), 'levels')
ref = open(os.path.join(game, 'level_00', 'LevelDat.bin'), 'rb').read()[0x56E30:0x56E30 + 0xE0]
head, tail = ref[:0x60], ref[0x64:0xD8]  # +0x60 is the texture reference, different per level
for lv in sorted(os.listdir(game)):
    src = os.path.join(game, lv, 'LevelDat.bin')
    if not os.path.exists(src): continue
    d = bytearray(open(src, 'rb').read())
    i, n = 0, 0
    while True:
        i = d.find(head, i)
        if i < 0: break
        if d[i + 0x64:i + 0xD8] == tail:
            struct.pack_into('<f', d, i + 0x70, LIFETIME)
            struct.pack_into('<f', d, i + 0x78, GRAVITY)
            struct.pack_into('<f', d, i + 0x7C, BURST_SPEED)
            struct.pack_into('<f', d, i + 0x80, DRIFT)
            struct.pack_into('<fff', d, i + 0xA4, SIZE_START, SIZE_MID, SIZE_END)
            struct.pack_into('<I', d, i + 0xD4, COUNT)
            n += 1
        i += 1
    os.makedirs(os.path.join(out, lv), exist_ok=True)
    open(os.path.join(out, lv, 'LevelDat.bin'), 'wb').write(d)
    print(lv, 'blood templates changed:', n)
