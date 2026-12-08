#!/usr/bin/env python3
"""Reference implementation of the 1024-tile Life demo (1024x1024, dead borders).

Every tile starts from its OWN random seed, drawn on the guest side from the
host RNG (RDRAND). The control prints them all as "SEEDS ..." lines when the run
ends (16 lines of 64, because a console line cannot carry 1024 numbers), so a run
stays reproducible: this script reads those lines out of the log, rebuilds the
same 32x32 blocks with the same LCG, evolves the same rules on a finite grid with
dead borders and compares the result with the P6 PPM written by
DAVM_DISPLAY_DUMP.

Life on 1024x1024 is 1M cells: a per-cell Python loop is far too slow for the
generations a canvas this size implies, so the grid is kept in nibbles - one row
per Python int, one 4-bit field per cell. A row's neighbour count is then three
integer additions (the fields cannot carry: a column sums to at most 8), and the
rule is a few mask operations. It is the same rule the guests run, not an
approximation: the comparison is still pixel for pixel.

The tile grid is taken from the run itself: the control prints one seed per
tile, so a 2x2 run (4 seeds) and the 32x32 canvas (1024 seeds) go through the
same code. A PPM larger than the canvas (the device panel is kMaxSide) is
cropped to the top-left canvas.

usage: life32_ref.py <gens> <frame.ppm> <run.log> [out.ppm]
"""
import re
import sys

GRID = 32
TILE = 32
W = H = GRID * TILE
CELLS = W

# The tile's generator (life32_tile.dasic): a 16-bit LCG over the seed, one draw
# per cell in row-major order, alive when the draw - the top 10 bits of the
# state - is below DENSITY (about 25% of the cells).
LCG_MUL = 25173
LCG_ADD = 13849
LCG_MASK = 0xFFFF
DENSITY = 256          # ~25% of the cells start alive

# One nibble per cell, little endian in the int: bit 4*x is cell x's field LSB.
LSB_MASK = sum(1 << (4 * i) for i in range(CELLS))   # 0x1111... per nibble
B1 = LSB_MASK << 1
B2 = LSB_MASK << 2
B3 = LSB_MASK << 3
FULL = (1 << (4 * CELLS)) - 1


def seeds_from_log(path):
    """row-major tile index -> seed, from every "SEEDS a,b,..." line.

    The control prints them after the last generation, when no tile writes to the
    console any more; they are split over several lines only because of the
    console, so the lines are joined back into one list.
    """
    with open(path, 'rb') as f:
        text = f.read().decode('latin-1')
    values = []
    for m in re.finditer(r'SEEDS *([\d,]+)', text):
        values.extend(int(v) for v in m.group(1).split(',') if v)
    return values


def draw_alive(r):
    """The tile's alive test: the state's top 10 bits, then below DENSITY.

    The low 10 bits repeat every 1024 steps, so a test on them alone can only
    produce 1024 different blocks; the top 10 bits give 65536 distinct blocks
    over the cycle, which is why 1024 unique seeds mean 1024 unique tiles.
    """
    return ((r >> 6) & 0x3FF) < DENSITY


def seed(seeds):
    """Same grid the tiles build: one LCG stream per 32x32 block.

    The blocks are checked to be distinct: the control hands out unique seeds
    and the alive test uses the whole state, so 1024 tiles must not be copies
    of each other. A repeat here means one of those two rules broke.
    """
    rows = [0] * H
    seen = {}
    for t, s in enumerate(seeds):
        tx, ty = t % GRID, t // GRID
        base = tx * TILE
        r = s
        block = []
        for y in range(TILE):
            bits = 0
            for x in range(TILE):
                r = (r * LCG_MUL + LCG_ADD) & LCG_MASK
                if draw_alive(r):
                    bits |= 1 << x
            block.append(bits)
            rows[ty * TILE + y] |= bits << base
        key = tuple(block)
        dup = seen.get(key)
        if dup is not None:
            raise SystemExit("tile %d starts from the same block as tile %d" % (t, dup))
        seen[key] = t
    print("distinct starting blocks: %d / %d" % (len(seen), len(seeds)))
    return [expand(row) for row in rows]


def expand(row):
    """1024 bits (one per cell) -> 1024 nibbles (one per cell)."""
    out = 0
    for x in range(CELLS):
        if (row >> x) & 1:
            out |= 1 << (4 * x)
    return out


def step(rows):
    """One generation of the guests' rule, one nibble per cell."""
    nxt = []
    for y in range(H):
        cur = rows[y]
        above = rows[y - 1] if y > 0 else 0
        below = rows[y + 1] if y < H - 1 else 0
        s = above + cur + below                        # vertical, per column <= 3
        n = s + ((s << 4) & FULL) + (s >> 4) - cur     # + horizontal, <= 8
        # The field's four bits sit at 4x+0..4x+3; bring each plane down to 4x so
        # the comparisons AND on the same bit.
        b0, b1, b2, b3 = n & LSB_MASK, (n & B1) >> 1, (n & B2) >> 2, (n & B3) >> 3
        eq3 = b0 & b1 & ~b2 & ~b3
        eq2 = ~b0 & b1 & ~b2 & ~b3
        nxt.append(eq3 | (cur & (eq2 | eq3)))
    return nxt


def row_bits(e):
    """A nibble row -> 128 bytes, bit x = cell x (little endian).

    Two cells share a byte (one nibble each): cell x's life bit is bit 0 of
    nibble x, i.e. byte x//2, nibble x%2. The old version read four BYTES per
    cell, which stepped through the row eight times too fast and reported a
    frame of its own making.
    """
    raw = e.to_bytes(2 * CELLS, 'little')
    out = bytearray(CELLS // 8)
    for x in range(CELLS):
        if (raw[x >> 1] >> (4 * (x & 1))) & 1:
            out[x >> 3] |= 1 << (x & 7)
    return bytes(out)


def configure_tiles(n):
    """Derive the tile grid from the number of seeds the run printed.

    The control prints one seed per tile, so a 2x2 run (4 seeds) and the 32x32
    canvas (1024 seeds) go through the same reference.
    """
    global GRID, W, H, CELLS, LSB_MASK, B1, B2, B3, FULL
    g = int(round(n ** 0.5))
    if g < 1 or g * g != n:
        raise SystemExit('%d seeds is not a square grid' % n)
    GRID = g
    W = H = GRID * TILE
    CELLS = W
    LSB_MASK = sum(1 << (4 * i) for i in range(CELLS))
    B1 = LSB_MASK << 1
    B2 = LSB_MASK << 2
    B3 = LSB_MASK << 3
    FULL = (1 << (4 * CELLS)) - 1


def read_ppm(path):
    with open(path, 'rb') as f:
        data = f.read()
    parts = data.split(b'\n', 3)
    if parts[0] != b'P6':
        raise SystemExit('%s: not a P6 PPM' % path)
    if len(parts) < 4:
        raise SystemExit('%s: truncated PPM' % path)
    pw, ph = (int(v) for v in parts[1].split())
    pix = parts[3]
    if pw == W and ph == H:
        return pix
    if pw < W or ph < H:
        raise SystemExit('%s: %dx%d is smaller than the %dx%d canvas'
                         % (path, pw, ph, W, H))
    # The device panel is kMaxSide; the canvas is its top-left corner.
    rows = bytearray()
    for y in range(H):
        off = y * pw * 3
        rows += pix[off:off + W * 3]
    return bytes(rows)


def main():
    if len(sys.argv) < 4:
        raise SystemExit('usage: life32_ref.py <gens> <frame.ppm> <run.log> [out.ppm]')
    gens = int(sys.argv[1])
    ppm = sys.argv[2]
    log = sys.argv[3]

    seeds = seeds_from_log(log)
    if not seeds:
        raise SystemExit('%s: no SEEDS line found' % log)
    configure_tiles(len(seeds))
    print('seeds: %d tiles, e.g. (0,0)=%d (%d,%d)=%d'
          % (len(seeds), seeds[0], GRID - 1, GRID - 1, seeds[-1]))

    rows = seed(seeds)
    print('seeded live cells: %d' % sum((r & LSB_MASK).bit_count() for r in rows))
    for _ in range(gens):
        rows = step(rows)
    pix = read_ppm(ppm)
    if len(pix) != W * H * 3:
        raise SystemExit('PPM payload %d bytes, expected %d' % (len(pix), W * H * 3))
    bad = 0
    live_ref = live_got = 0
    for y in range(H):
        bits = row_bits(rows[y])
        o = y * W * 3
        for x in range(W):
            got = 1 if pix[o + 3 * x] else 0
            want = (bits[x >> 3] >> (x & 7)) & 1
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
            white, black = b'\xff\xff\xff', b'\x00\x00\x00'
            for y in range(H):
                bits = row_bits(rows[y])
                row = bytearray()
                for x in range(W):
                    row += white if (bits[x >> 3] >> (x & 7)) & 1 else black
                f.write(row)
        print('wrote %s' % sys.argv[4])
    return 0 if bad == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
