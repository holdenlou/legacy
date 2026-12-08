/*
 * x86linux VM migration - snapshot format + save/load.
 *
 * A migration image captures everything needed to resume a VM's execution from
 * its exact instruction boundary, WITHOUT dumping any runtime resource (no
 * pthread mutex/cond, no thread handle, no host pointers). The raw program
 * binary is stored too, so migrate_in can re-run vm_load() to rebuild the
 * export / export-var tables (which hold host pointers) and then
 * overwrite the running state (registers, PC/SP, memory, heap, message state).
 *
 * Two transports, one layout:
 *   - file:      mig_save/mig_load
 *   - in-memory: mig_save_mem/mig_load_mem (base64-streamed by the control plane
 *                between cluster nodes that share no filesystem)
 *
 * stack_top is NOT stored: DAVM keeps the invariant stack_top == mem_size - db - 1
 * (davm_stack_top(), maintained by vm_init / vm_grow / vm_load), so the receiver
 * recomputes it from its own mem_size and db after installing the image.
 */
#include "migration.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- image (de)serialization over a memory buffer ----
 *
 * The image has exactly ONE layout definition: these functions. The file API
 * (mig_save/mig_load) is a thin wrapper over them (write the buffer to a file /
 * read the whole file into a buffer), so streaming and files can never drift.
 * Layout (all little-endian):
 *   u32 magic | u32 version | u32 bin_size | u8 bin[] | MigImage | u8 mem[]
 */

typedef struct { uint8_t *p; size_t len, cap; } MBuf;

static int mb_reserve(MBuf *b, size_t extra)
{
    if (b->len + extra <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra) cap *= 2;
    uint8_t *np = (uint8_t *)realloc(b->p, cap);
    if (!np) return -1;
    b->p = np; b->cap = cap;
    return 0;
}

static int mb_put(MBuf *b, const void *src, size_t n)
{
    if (mb_reserve(b, n) != 0) return -1;
    memcpy(b->p + b->len, src, n);
    b->len += n;
    return 0;
}

static int mb_put16(MBuf *b, uint16_t v) { uint8_t t[2] = { (uint8_t)(v & 0xFF), (uint8_t)(v >> 8) }; return mb_put(b, t, 2); }
static int mb_put32(MBuf *b, uint32_t v) { uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; return mb_put(b, t, 4); }

static int mb_get(const uint8_t **cur, size_t *left, void *dst, size_t n)
{
    if (*left < n) return -1;
    memcpy(dst, *cur, n);
    *cur += n; *left -= n;
    return 0;
}

static int mb_get16(const uint8_t **cur, size_t *left, uint16_t *v)
{
    uint8_t t[2];
    if (mb_get(cur, left, t, 2) != 0) return -1;
    *v = (uint16_t)(t[0] | (t[1] << 8));
    return 0;
}

static int mb_get32(const uint8_t **cur, size_t *left, uint32_t *v)
{
    uint8_t t[4];
    if (mb_get(cur, left, t, 4) != 0) return -1;
    *v = (uint32_t)t[0] | ((uint32_t)t[1] << 8) | ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24);
    return 0;
}

static int mb_put64(MBuf *b, uint64_t v)
{
    if (mb_put32(b, (uint32_t)(v & 0xFFFFFFFFu)) != 0) return -1;
    return mb_put32(b, (uint32_t)(v >> 32));
}

static int mb_get64(const uint8_t **cur, size_t *left, uint64_t *v)
{
    uint32_t lo = 0, hi = 0;
    if (mb_get32(cur, left, &lo) != 0) return -1;
    if (mb_get32(cur, left, &hi) != 0) return -1;
    *v = (uint64_t)lo | ((uint64_t)hi << 32);
    return 0;
}


static int put_image(MBuf *b, const MigImage *img)
{
    for (int i = 0; i < DAVM_REG_COUNT; i++)
        if (mb_put16(b, img->reg[i]) != 0) return -1;
    if (mb_put32(b, img->fa) != 0) return -1;   /* FA: the float accumulator */
    if (mb_put16(b, img->pc) != 0) return -1;
    if (mb_put16(b, img->sp) != 0) return -1;
    if (mb_put16(b, img->ss) != 0) return -1;   /* stack segment base */
    if (mb_put16(b, img->flags) != 0) return -1;
    if (mb_put16(b, img->heap_ptr) != 0) return -1;
    if (mb_put32(b, img->mem_size) != 0) return -1;
    if (mb_put16(b, img->code_len) != 0) return -1;
    if (mb_put16(b, img->rodata_len) != 0) return -1;
    if (mb_put16(b, img->data_len) != 0) return -1;
    if (mb_put16(b, img->interrupt_len) != 0) return -1;
    if (mb_put16(b, img->heap_base) != 0) return -1;
    if (mb_put16(b, img->msg_id) != 0) return -1;
    if (mb_put16(b, img->msg_len) != 0) return -1;
    if (mb_put(b, img->msg_data, MIG_MSG_BYTES) != 0) return -1;
    if (mb_put16(b, img->interrupt_base) != 0) return -1;
    if (mb_put(b, img->bin_name, sizeof(img->bin_name)) != 0) return -1;
    if (mb_put32(b, (uint32_t)img->instance) != 0) return -1;
    if (mb_put32(b, (uint32_t)img->dbg_n_breaks) != 0) return -1;
    for (int i = 0; i < 256; i++)
        if (mb_put64(b, (uint64_t)img->dbg_breaks[i]) != 0) return -1;
    return 0;
}

static int get_image(const uint8_t **cur, size_t *left, MigImage *img)
{
    for (int i = 0; i < DAVM_REG_COUNT; i++)
        if (mb_get16(cur, left, &img->reg[i]) != 0) return -1;
    if (mb_get32(cur, left, &img->fa) != 0) return -1;
    if (mb_get16(cur, left, &img->pc) != 0) return -1;
    if (mb_get16(cur, left, &img->sp) != 0) return -1;
    if (mb_get16(cur, left, &img->ss) != 0) return -1;
    if (mb_get16(cur, left, &img->flags) != 0) return -1;
    if (mb_get16(cur, left, &img->heap_ptr) != 0) return -1;
    if (mb_get32(cur, left, &img->mem_size) != 0) return -1;
    if (mb_get16(cur, left, &img->code_len) != 0) return -1;
    if (mb_get16(cur, left, &img->rodata_len) != 0) return -1;
    if (mb_get16(cur, left, &img->data_len) != 0) return -1;
    if (mb_get16(cur, left, &img->interrupt_len) != 0) return -1;
    if (mb_get16(cur, left, &img->heap_base) != 0) return -1;
    if (mb_get16(cur, left, &img->msg_id) != 0) return -1;
    if (mb_get16(cur, left, &img->msg_len) != 0) return -1;
    if (mb_get(cur, left, img->msg_data, MIG_MSG_BYTES) != 0) return -1;
    if (mb_get16(cur, left, &img->interrupt_base) != 0) return -1;
    if (mb_get(cur, left, img->bin_name, sizeof(img->bin_name)) != 0) return -1;
    img->bin_name[sizeof(img->bin_name) - 1] = '\0';
    {
        uint32_t inst = 0, n = 0;
        if (mb_get32(cur, left, &inst) != 0) return -1;
        img->instance = (int)inst;
        if (mb_get32(cur, left, &n) != 0) return -1;
        img->dbg_n_breaks = (int)n;
    }
    for (int i = 0; i < 256; i++) {
        uint64_t bp = 0;
        if (mb_get64(cur, left, &bp) != 0) return -1;
        img->dbg_breaks[i] = (davm_word_t)bp;
    }
    return 0;
}

/* ---- public API ---- */

int mig_save_mem(uint8_t **out, size_t *out_len, const MigImage *img,
                 const uint8_t *bin, size_t bin_size, const uint8_t *mem)
{
    *out = NULL;
    *out_len = 0;
    MBuf b;
    memset(&b, 0, sizeof(b));
    int ok = 0;
    if (mb_put32(&b, MIG_MAGIC) != 0) ok = -1;
    if (ok == 0 && mb_put32(&b, MIG_VERSION) != 0) ok = -1;
    if (ok == 0 && mb_put32(&b, (uint32_t)bin_size) != 0) ok = -1;
    if (ok == 0 && mb_put(&b, bin, bin_size) != 0) ok = -1;
    if (ok == 0 && put_image(&b, img) != 0) ok = -1;
    if (ok == 0 && mb_put(&b, mem, img->mem_size) != 0) ok = -1;
    /* Trailing word (see MigImage.yielded): older readers stop after the memory
     * and ignore it, older images simply do not carry it. */
    if (ok == 0 && mb_put16(&b, img->yielded) != 0) ok = -1;
    /* Trailing word 2: the source's run state (see MigImage.run_state). */
    if (ok == 0 && mb_put16(&b, img->run_state) != 0) ok = -1;
    if (ok != 0) { free(b.p); return -1; }
    *out = b.p;
    *out_len = b.len;
    return 0;
}

int mig_load_mem(const uint8_t *buf, size_t len, MigImage *img,
                 uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out)
{
    *bin_out = NULL;
    *mem_out = NULL;

    const uint8_t *cur = buf;
    size_t left = len;
    uint32_t magic = 0, version = 0, bin_size = 0;
    if (mb_get32(&cur, &left, &magic) != 0 || mb_get32(&cur, &left, &version) != 0 ||
        mb_get32(&cur, &left, &bin_size) != 0) {
        fprintf(stderr, "migrate_in: truncated header\n");
        return -1;
    }
    if (magic != MIG_MAGIC) {
        fprintf(stderr, "migrate_in: bad magic (0x%08x, expected 0x%08x) - not a migration image\n",
                magic, MIG_MAGIC);
        return -1;
    }
    if (version != MIG_VERSION) {
        fprintf(stderr, "migrate_in: unsupported version %u (expected %u)\n", version, MIG_VERSION);
        return -1;
    }
    if (bin_size == 0 || bin_size > DAVM_MEM_SIZE) {
        fprintf(stderr, "migrate_in: invalid bin_size %u\n", bin_size);
        return -1;
    }
    if (left < bin_size) {
        fprintf(stderr, "migrate_in: truncated bin\n");
        return -1;
    }
    uint8_t *bin = (uint8_t *)malloc(bin_size);
    if (!bin) return -1;
    memcpy(bin, cur, bin_size);
    cur += bin_size; left -= bin_size;

    if (get_image(&cur, &left, img) != 0) {
        fprintf(stderr, "migrate_in: truncated image\n");
        free(bin);
        return -1;
    }
    /* mem_size is the DATA window now, and the program window sits above it, so
     * the only structural bound here is the 16-bit address space: whether the
     * window leaves the program room depends on the bin, and migrate_in installs
     * that first (cluster.c checks it against the loaded cb). */
    if (img->mem_size == 0 || img->mem_size > DAVM_MEM_SIZE) {
        fprintf(stderr, "migrate_in: invalid mem_size %u\n", img->mem_size);
        free(bin);
        return -1;
    }
    if (img->dbg_n_breaks < 0 || img->dbg_n_breaks > 256) {
        fprintf(stderr, "migrate_in: invalid breakpoint count %d\n", img->dbg_n_breaks);
        free(bin);
        return -1;
    }
    if (left < img->mem_size) {
        fprintf(stderr, "migrate_in: truncated memory\n");
        free(bin);
        return -1;
    }
    uint8_t *mem = (uint8_t *)malloc(img->mem_size);
    if (!mem) { free(bin); return -1; }
    memcpy(mem, cur, img->mem_size);
    cur += img->mem_size; left -= img->mem_size;

    /* Optional trailing word (see MigImage.yielded): an image from an older node
     * ends after the memory, and then the guest is simply not held. */
    img->yielded = 0;
    img->run_state = MIG_RUN_PAUSED;   /* old image: the historic park */
    if (left >= 2) {
        uint16_t held = 0;
        if (mb_get16(&cur, &left, &held) != 0) { free(bin); free(mem); return -1; }
        img->yielded = held;
    }
    if (left >= 2) {
        uint16_t state = 0;
        if (mb_get16(&cur, &left, &state) != 0) { free(bin); free(mem); return -1; }
        if (state <= MIG_RUN_HALTED) img->run_state = state;
    }

    *bin_out = bin;
    *bin_size_out = (size_t)bin_size;
    *mem_out = mem;
    return 0;
}

int mig_save(const char *file, const MigImage *img,
             const uint8_t *bin, size_t bin_size, const uint8_t *mem)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (mig_save_mem(&buf, &len, img, bin, bin_size, mem) != 0) {
        fprintf(stderr, "migrate_out: cannot build image\n");
        return -1;
    }
    FILE *f = fopen(file, "wb");
    if (!f) {
        fprintf(stderr, "migrate_out: cannot open %s for writing\n", file);
        free(buf);
        return -1;
    }
    int ok = (fwrite(buf, 1, len, f) == len) ? 0 : -1;
    if (fclose(f) != 0) ok = -1;
    free(buf);
    if (ok != 0) { fprintf(stderr, "migrate_out: write failed\n"); return -1; }
    return 0;
}

int mig_load(const char *file, MigImage *img,
             uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out)
{
    *bin_out = NULL;
    *mem_out = NULL;

    FILE *f = fopen(file, "rb");
    if (!f) { fprintf(stderr, "migrate_in: cannot open %s\n", file); return -1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz <= 0) { fprintf(stderr, "migrate_in: empty file %s\n", file); fclose(f); return -1; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return -1; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); return -1; }

    int rc = mig_load_mem(buf, got, img, bin_out, bin_size_out, mem_out);
    free(buf);
    return rc;
}
