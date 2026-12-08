#!/usr/bin/env python3
"""Reference implementation of the 16-tile Life demo (128x128, dead borders).

Every tile starts from its OWN random seed, drawn on the guest side from the
host RNG (RDRAND). The control prints them all on one "SEEDS ..." line when the
run ends, so a run stays reproducible: this script reads that line out of the log,
rebuilds the same 32x32 blocks with the same LCG, evolves the same rules on a
finite grid with dead borders and compares the result with the P6 PPM written by
DAVM_DISPLAY_DUMP.

usage: life16_ref.py <gens> <frame.ppm> <run.log> [out.ppm]
"""
import re
import sys

W = H = 128

# The tile's generator (life16_tile.dasic): a 16-bit LCG over the seed, one draw
# per cell in row-major order, alive when the low 10 bits are below DENSITY.
LCG_MUL = 25173
LCG_ADD = 13849
LCG_MASK = 0xFFFF
DENSITY = 256          # ~25% of the cells start alive


def seeds_from_log(path):
    """(tx, ty) -> seed, from the control VM's single "SEEDS a,b,..." line.

    The control prints it after the last generation, when no tile is writing to
    the console any more: a line printed while the tiles run arrives interleaved
    with their single-letter progress marks and cannot be parsed.
    """
    with open(path, 'rb') as f:
        text = f.read().decode('latin-1')
    m = re.search(r'SEEDS ([\d,]+)', text)
    if not m:
        return {}
    values = [int(v) for v in m.group(1).split(',') if v]
    return {(i % 4, i // 4): v for i, v in enumerate(values)}


def seed(seeds):
    """Same grid the tiles build: one LCG stream per 32x32 block."""
    g = [[0] * W for _ in range(H)]
    for (tx, ty), s in seeds.items():
        r = s
        for y in range(32):
            for x in range(32):
                r = (r * LCG_MUL + LCG_ADD) & LCG_MASK
                g[ty * 32 + y][tx * 32 + x] = 1 if (r & 0x3FF) < DENSITY else 0
    return g


def step(g):
    n = [[0] * W for _ in range(H)]
    for y in range(H):
        for x in range(W):
            c = 0
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    if dx == 0 and dy == 0:
                        continue
                    nx, ny = x + dx, y + dy
                    if 0 <= nx < W and 0 <= ny < H:
                        c += g[ny][nx]
            alive = g[y][x] == 1
            n[y][x] = 1 if (c == 3 or (alive and c == 2)) else 0
    return n


def read_ppm(path):
    with open(path, 'rb') as f:
        data = f.read()
    parts = data.split(b'\n', 3)
    if parts[0] != b'P6':
        raise SystemExit('%s: not a P6 PPM' % path)
    if len(parts) < 4:
        raise SystemExit('%s: truncated PPM' % path)
    pix = parts[3]
    return pix


def main():
    if len(sys.argv) < 4:
        raise SystemExit('usage: life16_ref.py <gens> <frame.ppm> <run.log> [out.ppm]')
    gens = int(sys.argv[1])
    ppm = sys.argv[2]
    log = sys.argv[3]

    seeds = seeds_from_log(log)
    missing = [(tx, ty) for ty in range(4) for tx in range(4) if (tx, ty) not in seeds]
    if missing:
        raise SystemExit('no seed for tile(s) %s in %s (%d of 16 seen)'
                         % (missing[:4], log, len(seeds)))
    print('seeds: %d tiles, e.g. (0,0)=%d (3,3)=%d'
          % (len(seeds), seeds[(0, 0)], seeds[(3, 3)]))

    g = seed(seeds)
    print('seeded live cells: %d' % sum(sum(row) for row in g))
    for _ in range(gens):
        g = step(g)
    pix = read_ppm(ppm)
    if len(pix) != W * H * 3:
        raise SystemExit('PPM payload %d bytes, expected %d' % (len(pix), W * H * 3))
    bad = 0
    live_ref = live_got = 0
    for y in range(H):
        for x in range(W):
            i = (y * W + x) * 3
            got = 1 if pix[i] else 0
            want = g[y][x]
            live_ref += want
            live_got += got
            if got != want:
                if bad < 10:
                    print('MISMATCH at (%d,%d): ref=%d dvm=%d' % (x, y, want, got))
                bad += 1
    print('generations: %d' % gens)
    print('reference live cells: %d' % live_ref)
    print('dvm frame live cells: %d' % live_got)
    print('mismatched pixels: %d' % bad)
    if len(sys.argv) > 4:
        with open(sys.argv[4], 'wb') as f:
            f.write(b'P6\n%d %d\n255\n' % (W, H))
            for y in range(H):
                row = bytearray()
                for x in range(W):
                    v = 255 if g[y][x] else 0
                    row += bytes((v, v, v))
                f.write(row)
        print('wrote %s' % sys.argv[4])
    return 0 if bad == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
