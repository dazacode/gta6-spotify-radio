"""Draws the mod's image into assets/ (pure Python, no packages): python -I tools/make_assets.py
  spotify_tile.png  the Spotify mark on a near-black square, the size of the game's station tiles
The player panel's icons come from shadcn-vi (../shadcn-vi/tools/make_assets.py)."""
import math, os, struct, zlib

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets')

def png(path, w, h, rows, alpha):
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
    raw = b''.join(b'\0' + bytes(r) for r in rows)
    data = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6 if alpha else 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))
    open(os.path.join(OUT, path), 'wb').write(data)

def render(n, inside, ss=4):
    """Coverage 0..1 per pixel; inside(u, v) with u, v in -1..1 (y down)."""
    cov = []
    for j in range(n):
        row = []
        for i in range(n):
            hit = 0
            for sj in range(ss):
                for si in range(ss):
                    u = ((i + (si + 0.5) / ss) / n) * 2 - 1
                    v = ((j + (sj + 0.5) / ss) / n) * 2 - 1
                    hit += inside(u, v)
            row.append(hit / (ss * ss))
        cov.append(row)
    return cov

def tile(n=256):
    green, bg = (30, 215, 96), (18, 18, 18)
    R = 0.60                                            # mark radius in tile half-widths
    arcs = [(-0.36, 0.64, 0.175), (-0.02, 0.54, 0.145), (0.30, 0.44, 0.120)]   # (y, half width, thickness)
    def arc_hit(x, y):
        for ay, w, t in arcs:
            s = 0.30 * w
            r = (w * w + s * s) / (2 * s)
            cy = ay + r
            a = math.asin(min(1.0, w / r))
            ang = max(-a, min(a, math.atan2(x, -(y - cy))))
            px, py = r * math.sin(ang), cy - r * math.cos(ang)
            if (x - px) ** 2 + (y - py) ** 2 <= (t / 2) ** 2:
                return True
        return False
    circle = render(n, lambda u, v: (u / R) ** 2 + (v / R) ** 2 <= 1.0)
    marks = render(n, lambda u, v: (u / R) ** 2 + (v / R) ** 2 <= 1.0 and arc_hit(u / R, v / R))
    rows = []
    for j in range(n):
        row = []
        for i in range(n):
            c, m = circle[j][i], marks[j][i]
            g = c - m                                    # green coverage; the arcs are black
            row += [int(bg[k] * (1 - c) + green[k] * g + 0.5) for k in range(3)]
        rows.append(row)
    png('spotify_tile.png', n, n, rows, False)

os.makedirs(OUT, exist_ok=True)
tile()
print(sorted(os.listdir(OUT)))
