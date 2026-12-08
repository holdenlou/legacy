/*
 * x86linux VM migration — snapshot format + save/load.
 *
 * A migration file captures everything needed to resume a VM's execution from
 * its exact instruction boundary, WITHOUT dumping any runtime resource (no
 * pthread mutex/cond, no thread handle, no host pointers). The raw program
 * binary is stored too, so migrate_in can re-run vm_load() to rebuild the
 * export / export-var tables (which hold host pointers) and then
 * overwrite the running state (registers, PC/SP, memory, heap, message state).
 *
 * File layout (all little-endian):
 *   u32 magic    = 0x474D5644 ("DVMG")
 *   u32 version  = 1
 *   u32 bin_size
 *   u8  bin[bin_size]
 *   MigImage     (fixed-size struct, see below)
 *   u8  mem[mem_size]          -- full DAVM memory image
 *
 * stack_top is NOT stored: it is derived from DAVM_STACK_SIZE (the same constant on
 * every backend) and the receiver's own data window. `ss` IS stored: sp and every
 * saved SP inside a frame are offsets in the stack segment, so a receiver that
 * places the segment elsewhere (a trimmed image on a smaller board) only changes ss.
 */
#ifndef DAVM_X86_MIGRATION_H
#define DAVM_X86_MIGRATION_H

#include "davm.h"
#include <stdint.h>
#include <stddef.h>

#define MIG_MAGIC   0x474D5644u   /* "DVMG" little-endian */
/* Width of the message-inspection window inside the image. It is NOT
 * DAVM_MSG_MAX_BYTES: the wire format must stay 32 bytes so an x86 node, a GPU
 * node and an AVR board can exchange images even though their local message
 * limits differ (x86linux raises it for UDP payloads). */
#define MIG_MSG_BYTES 32u
/* v3: the message payload is a byte array (msg_len = bytes, 32 raw bytes on the
 * wire). v2 carried 16 x u16 cells; it is not readable any more. */
/* v5: the breakpoint table holds full 64-bit PCs. A 16-bit table could not carry
 * a breakpoint of a guest larger than 64 KiB, so a migrated VM silently lost the
 * ones it had. Versioning is exact-match: an older peer is refused with a clear
 * message instead of being debugged with truncated breakpoints. */
#define MIG_VERSION 5u   /* v4: the 32-bit FA register; v5: 64-bit breakpoints */

typedef struct MigImage {
    /* CPU / execution state */
    uint16_t reg[DAVM_REG_COUNT];   /* A, B, C, D */
    /* The floating point accumulator (DAVM.fa). It is a 32-bit bit pattern and
     * it is LIVE across a safe point: a DASIC expression can be half-evaluated
     * (FA holds the left side) while the runtime parks the guest to wait for a
     * host answer, so an image without it would resume with a different value.
     * v4 of the wire format. */
    uint32_t fa;
    uint16_t pc;
    uint16_t sp;                    /* offset inside the stack segment */
    uint16_t ss;                    /* stack-segment base (data-space address) */
    uint16_t flags;
    uint16_t heap_ptr;
    uint32_t mem_size;              /* bytes of vm->mem that follow */

    /* section layout (sections / mem commands + heap allocation) */
    uint16_t code_len;
    uint16_t rodata_len;
    uint16_t data_len;
    uint16_t interrupt_len;
    uint16_t heap_base;

    /* message / interrupt state */
    uint16_t msg_id;
    uint16_t msg_len;
    uint8_t  msg_data[MIG_MSG_BYTES];
    uint16_t interrupt_base;

    /* VM metadata */
    char     bin_name[512];
    int      instance;

    /* debugger breakpoints (so continue behaves the same after migrate_in) */
    int      dbg_n_breaks;
    davm_word_t dbg_breaks[256];

    /* Migration-stop handshake: 1 when the guest was parked by YIELD (msg 6) and
     * sits in its idle loop waiting for RESUME. The destination must know, because
     * only a held guest may be sent RESUME (a message delivered to a running guest
     * would clobber A mid-computation). Written as a trailing word, so images
     * without it still load (yielded = 0). */
    uint16_t yielded;

    /* Run state the image was taken from (MIG_RUN_* below). The destination must
     * restore the same state: a paused VM stays paused, a running one runs
     * again, a halted one stays halted. Written after `yielded`, so an older
     * image lacks it and keeps the historic behaviour (parked). */
    uint16_t run_state;
} MigImage;

#define MIG_RUN_RUNNING 0
#define MIG_RUN_PAUSED  1
#define MIG_RUN_HALTED  2

/* Save a consistent snapshot to `file`. `bin`/`bin_size` is the original
 * program image (for vm_load on restore); `mem` is vm->mem[0 .. mem_size).
 * Returns 0 on success, -1 on failure. */
int mig_save(const char *file, const MigImage *img,
             const uint8_t *bin, size_t bin_size, const uint8_t *mem);

/* Load and validate a snapshot. On success returns 0 and mallocs *bin_out
 * (size *bin_size_out) and *mem_out (size img->mem_size); caller frees both.
 * Returns -1 on a corrupt / wrong-version file (nothing is allocated). */
int mig_load(const char *file, MigImage *img,
             uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out);

/* In-memory variants of the same image (identical layout, no filesystem): used
 * by the control plane to stream a snapshot between cluster nodes. mig_save_mem
 * mallocs *out (caller frees); mig_load_mem parses a buffer without copying it. */
int mig_save_mem(uint8_t **out, size_t *out_len, const MigImage *img,
                 const uint8_t *bin, size_t bin_size, const uint8_t *mem);
int mig_load_mem(const uint8_t *buf, size_t len, MigImage *img,
                 uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out);

#endif /* DAVM_X86_MIGRATION_H */
