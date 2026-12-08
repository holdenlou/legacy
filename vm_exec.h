/*
 * Execution backend hook for the cluster runtime.
 *
 * The cluster runtime (cluster.c) owns the VM table, IDs, metadata, migration
 * and message routing, and the debug protocol (debug.c) is just a client of
 * that. HOW a VM's instructions are actually executed is the only part that
 * differs between backends:
 *
 *   cpu        - one OS thread per VM, or the thread pool (the default below)
 *   intel_gpu  - VMs run in SYCL kernels on the GPU, in batches, driven by the
 *                GPU cluster server's own scheduler thread
 *
 * A backend installs itself once at startup with vm_exec_install(). Everything
 * else (protocol, metadata, migration, debug) stays backend-agnostic and shared,
 * so a GPU node is manageable by the same cluster manager as a CPU node.
 *
 * Capabilities: a backend that cannot stop at an instruction boundary must NOT
 * pretend it can - debug.c refuses step/breakpoint commands with an explicit
 * "not supported by the <name> backend" answer when the capability is missing.
 */
#ifndef DAVM_VM_EXEC_H
#define DAVM_VM_EXEC_H

#include "debug.h"

#define VM_EXEC_CAP_STEP   0x1u   /* single-instruction stepping (sa)          */
#define VM_EXEC_CAP_BREAK  0x2u   /* PC breakpoints (b/bset/bdel/bclear)       */
#define VM_EXEC_CAP_PARK   0x4u   /* can be quiesced for regs/mem reads        */
#define VM_EXEC_CAP_ALLOC  0x10u  /* heap allocation (OP_ALLOC)                */
#define VM_EXEC_CAP_FREE   0x20u  /* heap release (OP_FREE; first version no-op)*/
/* OP_IDLE really parks the VM until a message arrives (the CPU backend: the VM
 * thread blocks in davm_idle). A backend without it can only end the current
 * batch on IDLE and would be re-submitted, so it must not claim this. */
#define VM_EXEC_CAP_IDLE_PARK 0x40u
/* The backend keeps a per-VM message inbox that can be resized from the guest
 * (msg 12, kind SET SIZE). A backend without device inboxes must not claim it,
 * so the service answers "not supported" instead of pretending. */
#define VM_EXEC_CAP_INBOX  0x80u

typedef struct VmExec {
    const char *name;              /* "cpu" / "intel_gpu" - reported by `caps` */
    unsigned    caps;              /* VM_EXEC_CAP_*                             */
    /* Begin (or resume) execution of ctx. Returns 0 on success. The VM may be
     * created parked (dbg_paused set) - a parked VM must not be advanced until
     * the debugger clears the flag and calls the notify hook below. */
    int  (*launch)(VMCtx *ctx);
    /* The debugger cleared dbg_paused (continue / step / remove / detach):
     * make the VM runnable again. */
    void (*notify)(VMCtx *ctx);
    /* A message was just queued for ctx. A backend whose VMs are driven by its
     * own scheduler (intel_gpu) wakes that scheduler here, so a VM waiting in
     * IDLE is relaunched when the message it waits for arrives. A backend whose
     * VMs block inside davm_idle() leaves this NULL: the queue's own condvar
     * already wakes them. */
    void (*on_message)(VMCtx *ctx);
    /* Give this VM's inbox room for `depth` messages waiting. The answer to a
     * SET SIZE request is the depth actually granted, so a guest can see that a
     * backend refused. NULL (with VM_EXEC_CAP_INBOX clear) = no inboxes here. */
    int  (*inbox_depth)(VMCtx *ctx, uint16_t depth);
} VmExec;

/* Install an execution backend (before any VM is started). */
void          vm_exec_install(const VmExec *exec);
const VmExec *vm_exec(void);
const char   *vm_exec_name(void);
unsigned      vm_exec_caps(void);
int           vm_exec_launch(VMCtx *ctx);
void          vm_exec_notify(VMCtx *ctx);
/* Tell the backend a message was queued for ctx (wakes a GPU scheduler). */
void          vm_exec_on_message(VMCtx *ctx);

/* Shared VM-exit bookkeeping: mark the VM halted, wake a debugger parked on it,
 * free the buffers when the VM was removed, and drop the active-VM count.
 * The GPU scheduler calls this exactly like the CPU VM thread does. */
void vm_ctx_mark_halted(VMCtx *ctx, int r);
void vm_ctx_enter(void);   /* active-VM bookkeeping (process shutdown waits) */
void vm_ctx_exit(void);

#endif /* DAVM_VM_EXEC_H */
