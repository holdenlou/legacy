/*
 * FAR section support - see far.h for the model. This file owns the section
 * tables, the mapping records and the four instruction hooks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "far.h"
#include "davm.h"
#include "cluster.h"
#include "debug.h"

/* One remembered mapping: src_vm's bytes [src_off, src_off+len) are pointed at
 * by dst_vm's slots [dst_off, dst_off+len). Kept so that a realloc of the
 * exporter's buffer can re-derive the pointers and a removed VM can be cleared
 * out of its peers. Overlapping mappings are carved, so no two records cover
 * the same slot. */
typedef struct FarMap {
    uint16_t src_vm, src_off;
    uint16_t dst_vm, dst_off, len;
} FarMap;

static FarMap *g_maps;
static int     g_n_maps;
static int     g_cap_maps;

static VMCtx *vm_live(uint16_t id)
{
    if (id < DAVM_VM_ID_FIRST_USER || id >= DAVM_MAX_VMS) return NULL;
    return g_vms[id].used ? &g_vms[id] : NULL;
}

/* The physical byte a guest address names: a guest address A is mem[db + A]
 * (that is what read8/read16 do), so a published pointer must add db too. */
static uint8_t *phys_of(const VMCtx *src, uint16_t off)
{
    return src->vm.mem + (uint32_t)src->vm.db + off;
}

static void map_push(uint16_t src_vm, uint16_t src_off,
                     uint16_t dst_vm, uint16_t dst_off, uint16_t len)
{
    if (g_n_maps == g_cap_maps) {
        int cap = g_cap_maps ? g_cap_maps * 2 : 16;
        FarMap *p = (FarMap *)realloc(g_maps, (size_t)cap * sizeof *p);
        if (!p) return;   /* bookkeeping is best effort; the slots stay valid
                           * until the exporter's buffer moves */
        g_maps = p;
        g_cap_maps = cap;
    }
    g_maps[g_n_maps].src_vm  = src_vm;
    g_maps[g_n_maps].src_off = src_off;
    g_maps[g_n_maps].dst_vm  = dst_vm;
    g_maps[g_n_maps].dst_off = dst_off;
    g_maps[g_n_maps].len     = len;
    g_n_maps++;
}

/* Remove every record of dst_vm that overlaps [off, off+len), keeping the pieces
 * that stick out. MAP and UNMAP both use it, so the records always describe
 * exactly what the slots point at. */
static void map_carve(uint16_t dst_vm, uint16_t off, uint16_t len)
{
    if (g_n_maps == 0) return;
    FarMap *out = (FarMap *)malloc((size_t)(g_n_maps * 2) * sizeof *out);
    if (!out) return;
    const uint32_t lo = off, hi = (uint32_t)off + len;
    int w = 0;
    for (int i = 0; i < g_n_maps; i++) {
        FarMap r = g_maps[i];
        const uint32_t rlo = r.dst_off, rhi = (uint32_t)r.dst_off + r.len;
        if (r.dst_vm != dst_vm || rhi <= lo || rlo >= hi) {
            out[w++] = r;
            continue;
        }
        if (rlo < lo) {                        /* keep [rlo, lo) */
            r.len = (uint16_t)(lo - rlo);
            out[w++] = r;
        }
        if (rhi > hi) {                        /* keep [hi, rhi) */
            FarMap t = r;
            t.src_off = (uint16_t)(r.src_off + (hi - rlo));
            t.dst_off = (uint16_t)hi;
            t.len     = (uint16_t)(rhi - hi);
            out[w++] = t;
        }
    }
    free(g_maps);
    g_maps = out;
    g_n_maps = w;
    g_cap_maps = g_n_maps * 2;
}

void far_attach(VMCtx *ctx)
{
    far_detach(ctx);                     /* a restart starts from a clean section */
    const uint16_t len = ctx->vm.far_len;
    if (!len) return;
    FarMem *f = (FarMem *)calloc(1, sizeof *f);
    if (f) {
        f->len = len;
        /* All slots start NULL: nothing is mapped until a peer says so, and a
         * FAR access before that faults with "not mapped".
         *
         * The slot table goes through davm_mem_alloc, not calloc: on a node whose
         * VM memory the device also reads (intel-gpu, USM) the table must live in
         * the same memory space, or the kernel cannot follow a slot's pointer.
         * Everywhere else the hook is plain malloc and nothing changes. */
        f->ptrs = (uint8_t **)davm_mem_alloc((uint32_t)((size_t)len * sizeof *f->ptrs));
        if (f->ptrs) memset(f->ptrs, 0, (size_t)len * sizeof *f->ptrs);
        if (!f->ptrs) { free(f); f = NULL; }
    }
    if (!f) {
        davm_error(DAVM_STR("[far] VM %d: out of memory for a %u-slot section\n"),
                   ctx->vm_id, (unsigned)len);
        return;
    }
    ctx->farsec = f;
    fprintf(stderr, "[VM %d] FAR section: %u slots\n", ctx->vm_id, (unsigned)len);
}

void far_detach(VMCtx *ctx)
{
    if (!ctx) return;
    const uint16_t id = (uint16_t)ctx->vm_id;

    /* This VM is a destination: its section is going away, so its records are
     * meaningless (nothing else has to be cleared - the slots go with it). */
    int w = 0;
    for (int i = 0; i < g_n_maps; i++)
        if (g_maps[i].dst_vm != id) g_maps[w++] = g_maps[i];
    g_n_maps = w;

    /* This VM is a source: clear the peer's slots before dropping the records,
     * or the peer would read freed memory on its next FAR access. */
    for (int i = 0; i < g_n_maps; i++) {
        const FarMap r = g_maps[i];
        if (r.src_vm != id) continue;
        VMCtx *dst = vm_live(r.dst_vm);
        if (!dst || !dst->farsec) continue;
        for (uint16_t k = 0; k < r.len; k++) {
            if ((uint32_t)r.dst_off + k >= dst->farsec->len) break;
            dst->farsec->ptrs[r.dst_off + k] = NULL;
        }
    }
    w = 0;
    for (int i = 0; i < g_n_maps; i++)
        if (g_maps[i].src_vm != id) g_maps[w++] = g_maps[i];
    g_n_maps = w;

    if (ctx->farsec) {
        davm_mem_free(ctx->farsec->ptrs);
        free(ctx->farsec);
        ctx->farsec = NULL;
    }
}

static uint8_t far_map_unlocked(uint16_t src_vm, uint16_t src_off,
                uint16_t dst_vm, uint16_t dst_off, uint16_t len)
{
    if (len == 0) return DAVM_MEM_BAD_REQ;
    VMCtx *src = vm_live(src_vm);
    VMCtx *dst = vm_live(dst_vm);
    if (!src || !dst || !src->vm.mem) return DAVM_MEM_NO_VM;
    if (!dst->farsec) return DAVM_MEM_NO_FAR;
    if ((uint32_t)dst_off + len > dst->farsec->len) return DAVM_MEM_DST_RANGE;
    /* The guest's data window is mem_size - db bytes (db is the data base; a
     * guest address is an offset inside it). */
    if ((uint32_t)src_off + len > (uint32_t)(src->vm.mem_size - src->vm.db))
        return DAVM_MEM_SRC_RANGE;

    map_carve(dst_vm, dst_off, len);     /* a new map replaces what it covers */
    for (uint16_t i = 0; i < len; i++)
        dst->farsec->ptrs[dst_off + i] = phys_of(src, (uint16_t)(src_off + i));
    map_push(src_vm, src_off, dst_vm, dst_off, len);
    return DAVM_MEM_OK;
}

static uint8_t far_unmap_unlocked(uint16_t dst_vm, uint16_t dst_off, uint16_t len)
{
    if (len == 0) return DAVM_MEM_BAD_REQ;
    VMCtx *dst = vm_live(dst_vm);
    if (!dst) return DAVM_MEM_NO_VM;
    if (!dst->farsec) return DAVM_MEM_NO_FAR;
    if ((uint32_t)dst_off + len > dst->farsec->len) return DAVM_MEM_DST_RANGE;

    int any = 0;
    for (uint16_t i = 0; i < len; i++)
        if (dst->farsec->ptrs[dst_off + i]) { any = 1; break; }
    if (!any) return DAVM_MEM_NO_MAP;    /* a wrong offset should not look like success */

    for (uint16_t i = 0; i < len; i++)
        dst->farsec->ptrs[dst_off + i] = NULL;
    map_carve(dst_vm, dst_off, len);
    return DAVM_MEM_OK;
}

void far_mem_moved(uint16_t vm_id, uint16_t grow, uint16_t old_low, uint16_t old_ss)
{
    VMCtx *src = vm_live(vm_id);
    if (!src || !src->vm.mem) return;
    /* The exporter dragged its data buffer somewhere else (realloc), so every
     * published pointer has to be re-derived. That is the unmap + map a grow
     * implies, done in one pass: clearing the slots first would hand every peer a
     * NULL in between and turn a resize into a spurious fault.
     *
     * And the record itself may have to move: vm_grow() shifts the USED stack from
     * [old_low, old_ss) up by grow, so a mapping whose source lives in that band
     * still names the same bytes only after src_off += grow. Data mappings (the
     * ones a DASIC guest can make - it has no address of a local) never move and
     * keep their offset. */
    for (int i = 0; i < g_n_maps; i++) {
        FarMap r = g_maps[i];
        if (r.src_vm != vm_id) continue;
        VMCtx *dst = vm_live(r.dst_vm);
        if (!dst || !dst->farsec) continue;
        if (old_low < old_ss && r.src_off >= old_low &&
            (uint32_t)r.src_off + r.len <= old_ss) {
            r.src_off = (uint16_t)(r.src_off + grow);
            g_maps[i].src_off = r.src_off;      /* next grow uses the new address */
        }
        for (uint16_t k = 0; k < r.len; k++) {
            if ((uint32_t)r.dst_off + k >= dst->farsec->len) break;
            dst->farsec->ptrs[r.dst_off + k] = phys_of(src, (uint16_t)(r.src_off + k));
        }
    }
}

uint16_t far_section_len(uint16_t vm_id)
{
    VMCtx *ctx = vm_live(vm_id);
    return (ctx && ctx->farsec) ? ctx->farsec->len : 0;
}


/* ---------- the four instructions' host side ---------- */

static FarMem *section_for(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (!ctx || !ctx->farsec) {
        davm_error(DAVM_STR("[far] this VM has no FAR section\n"));
        return NULL;
    }
    return ctx->farsec;
}

static int far_read_unlocked(DAVM *vm, davm_word_t slot, int width, davm_word_t *out)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    FarMem *f = section_for(vm);
    if (!f || !out) return -1;
    if (width == DAVM_WORD_BYTES) {
        /* A word is eight byte slots; a mapping is contiguous, so a word whose
         * eight pointers do not line up is a half-filled map and a fault. */
        if (slot + (DAVM_WORD_BYTES - 1) >= f->len) {
            davm_error(DAVM_STR("[far] VM %d: word slot %llu beyond the section (%llu)\n"),
                       ctx->vm_id, (unsigned long long)slot, (unsigned long long)f->len);
            return -1;
        }
        uint8_t *p0 = f->ptrs[slot];
        if (!p0) {
            davm_error(DAVM_STR("[far] VM %d: slot %llu is not mapped\n"),
                       ctx->vm_id, (unsigned long long)slot);
            return -1;
        }
        davm_word_t v = 0;
        for (int k = 0; k < DAVM_WORD_BYTES; k++) {
            uint8_t *pk = f->ptrs[slot + (uint64_t)k];
            if (!pk) {
                davm_error(DAVM_STR("[far] VM %d: slot %llu is not mapped\n"),
                           ctx->vm_id, (unsigned long long)(slot + (uint64_t)k));
                return -1;
            }
            if (pk != p0 + k) {
                davm_error(DAVM_STR("[far] VM %d: slots %llu..%llu are not contiguous "
                                    "(half-filled mapping)\n"), ctx->vm_id,
                           (unsigned long long)slot, (unsigned long long)(slot + (DAVM_WORD_BYTES - 1)));
                return -1;
            }
            v |= (uint64_t)pk[0] << (8 * k);
        }
        *out = v;
        return 0;
    }
    if (slot >= f->len) {
        davm_error(DAVM_STR("[far] VM %d: slot %u beyond the section (%u)\n"),
                   ctx->vm_id, slot, (unsigned)f->len);
        return -1;
    }
    uint8_t *p = f->ptrs[slot];
    if (!p) {
        davm_error(DAVM_STR("[far] VM %d: slot %u is not mapped\n"), ctx->vm_id, slot);
        return -1;
    }
    *out = p[0];
    return 0;
}

static int far_store_unlocked(DAVM *vm, davm_word_t slot, int width, davm_word_t val)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    FarMem *f = section_for(vm);
    if (!f) return -1;
    if (width == DAVM_WORD_BYTES) {
        if (slot + (DAVM_WORD_BYTES - 1) >= f->len) {
            davm_error(DAVM_STR("[far] VM %d: word slot %llu beyond the section (%llu)\n"),
                       ctx->vm_id, (unsigned long long)slot, (unsigned long long)f->len);
            return -1;
        }
        uint8_t *p0 = f->ptrs[slot];
        if (!p0) {
            davm_error(DAVM_STR("[far] VM %d: slot %llu is not mapped\n"),
                       ctx->vm_id, (unsigned long long)slot);
            return -1;
        }
        for (int k = 0; k < DAVM_WORD_BYTES; k++) {
            uint8_t *pk = f->ptrs[slot + (uint64_t)k];
            if (!pk || pk != p0 + k) {
                davm_error(DAVM_STR("[far] VM %d: slots %llu..%llu are not contiguous "
                                    "(half-filled mapping)\n"), ctx->vm_id,
                           (unsigned long long)slot, (unsigned long long)(slot + (DAVM_WORD_BYTES - 1)));
                return -1;
            }
        }
        for (int k = 0; k < 8; k++) p0[k] = (uint8_t)((val >> (8 * k)) & 0xFF);
        return 0;
    }
    if (slot >= f->len) {
        davm_error(DAVM_STR("[far] VM %d: slot %u beyond the section (%u)\n"),
                   ctx->vm_id, slot, (unsigned)f->len);
        return -1;
    }
    uint8_t *p = f->ptrs[slot];
    if (!p) {
        davm_error(DAVM_STR("[far] VM %d: slot %u is not mapped\n"), ctx->vm_id, slot);
        return -1;
    }
    p[0] = (uint8_t)(val & 0xFF);
    return 0;
}

/* The core calls this right after vm_grow() reallocs the data buffer: every
 * pointer this VM published into a peer's section now points into freed
 * memory, so it has to be re-derived from the records. */
void davm_mem_moved(DAVM *vm, uint64_t grow, uint64_t old_low, uint64_t old_ss)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (ctx) far_mem_moved((uint16_t)ctx->vm_id, (uint16_t)grow, (uint16_t)old_low, (uint16_t)old_ss);
}

int davm_far_read(DAVM *vm, davm_word_t slot, int width, davm_word_t *out)
{
    const int rc = far_read_unlocked(vm, slot, width, out);
    return rc;
}

int davm_far_store(DAVM *vm, davm_word_t slot, int width, davm_word_t val)
{
    const int rc = far_store_unlocked(vm, slot, width, val);
    return rc;
}

uint8_t far_map(uint16_t src_vm, uint16_t src_off,
                uint16_t dst_vm, uint16_t dst_off, uint16_t len)
{
    const uint8_t rc = far_map_unlocked(src_vm, src_off, dst_vm, dst_off, len);
    return rc;
}

uint8_t far_unmap(uint16_t dst_vm, uint16_t dst_off, uint16_t len)
{
    const uint8_t rc = far_unmap_unlocked(dst_vm, dst_off, len);
    return rc;
}
