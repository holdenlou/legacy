/*
 * FAR section support for the x86 linux node - the host side of the FARLD /
 * FARLDB / FARST / FARSTB instructions.
 *
 * A DASIC `DIM M AS T FAR` variable has no room in the data section: the guest
 * addresses it by SLOT (a byte offset inside its VM's FAR section) and the host
 * decides what that slot points at. The section is one host pointer per slot:
 *
 *     typedef struct { unsigned int len; void *mem_ptrs[len]; } FAR_MEM;
 *
 * which is exactly what this file keeps, with the pointers aimed at other VMs'
 * data buffers. A guest fills it with the MEM host service (msg 11):
 *
 *     MAP: "map MY bytes [src_off, src_off+len) into VM dst's slots
 *           [dst_off, dst_off+len)"          <- one pointer per byte
 *     UNMAP: clear those slots again.
 *
 * Two pieces of bookkeeping are NOT optional, even though the guest never sees
 * them:
 *
 *   - Every mapping is remembered. vm_grow() reallocs the exporting VM's data
 *     buffer, which moves every byte it published; davm_mem_moved() (called by
 *     the core right after the realloc) asks this file to re-derive the pointers
 *     from the records. Without the records the table would silently point into
 *     freed memory.
 *   - A removed VM leaves nothing behind: its own section dies with it, and the
 *     slots that pointed into its memory are cleared, or the next FAR access in
 *     the peer would read freed memory.
 *
 * The section length is fixed at load time (the bin records it), so a MAP that
 * would run past the end is refused rather than growing the table.
 */
#ifndef DAVM_FAR_H
#define DAVM_FAR_H

#include <stdint.h>

struct VMCtx;

typedef struct FarMem {
    uint16_t  len;    /* slots (= bytes) of this section */
    uint8_t **ptrs;   /* len entries; NULL = not mapped */
} FarMem;

/* (Re)create ctx->farsec from ctx->vm.far_len, dropping any section it had before
 * (a restart re-loads the image, so the old slots are meaningless). A bin with
 * no FAR variables gets no section, and a FAR access then faults. */
void far_attach(struct VMCtx *ctx);

/* Free ctx->farsec and drop every mapping that touches this VM: records where it is
 * the destination die with its section, records it published are removed and
 * their slots cleared in the peer. Idempotent (a second call does nothing). */
void far_detach(struct VMCtx *ctx);

/* MAP: src_vm's bytes [src_off, src_off+len) become dst_vm's slots
 * [dst_off, dst_off+len). Returns a DAVM_MEM_* status. src_off is a guest data
 * address (what REF yields), so the pointer is mem + db + src_off. */
uint8_t far_map(uint16_t src_vm, uint16_t src_off,
                uint16_t dst_vm, uint16_t dst_off, uint16_t len);

/* UNMAP: clear dst_vm's slots [dst_off, dst_off+len) and clip the records that
 * covered them. Returns a DAVM_MEM_* status. */
uint8_t far_unmap(uint16_t dst_vm, uint16_t dst_off, uint16_t len);

/* Called after the exporting VM's data buffer moved (realloc): re-publish every
 * pointer the records say it published, and re-base a record whose source lived
 * in the stack band [old_low, old_ss) that moved up by grow. */
void far_mem_moved(uint16_t vm_id, uint16_t grow, uint16_t old_low, uint16_t old_ss);

/* Diagnostics (the debugger / tests): the section length of a VM. */
uint16_t far_section_len(uint16_t vm_id);

#endif /* DAVM_FAR_H */
