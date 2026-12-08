/*
 * x86linux multi-VM debugger — shared context + TCP server entry.
 *
 * VMCtx is shared between main.c (VM threads) and debug.c (TCP debugger), so it
 * lives here. The debugger controls a VM ONLY through the dbg_* fields guarded
 * by dbg_mtx / dbg_cond / dbg_resume — it never touches VM registers/memory
 * directly (regs/stack reads are done by the VM thread's own checkpoint, or by
 * the debugger under dbg_mtx while the VM is parked).
 */
#ifndef DAVM_X86_DEBUG_H
#define DAVM_X86_DEBUG_H

#include "davm.h"
#include <pthread.h>

/* The node's runtime is C, but ui_service.cpp (the UI host service) is C++ and
 * looks up a VM by its DAVM pointer; without these guards the linker searches
 * for a mangled name. */
#ifdef __cplusplus
extern "C" {
#endif

/* Breakpoint slots per VM in the debugger (`b`/`bset` refuse more). A backend
 * that enforces breakpoints itself (intel_gpu) must size its device table to
 * hold this many, or a breakpoint would be accepted and never fire. */
#define DBC_MAX_BREAKS 256

/* No PC is waiting to be skipped by the one-shot breakpoint bypass. A real PC
 * can never be this value: a program window is smaller than the address space,
 * and the sentinel is the top of the 64-bit word. */
#define DBG_PC_NONE ((davm_word_t)-1)

/* 消息队列节点 */
/* 一条排队中的消息。data[] 是柔性数组：节点按 msg_len 精确分配，所以一个
 * 256 字节的 UDP 数据报不会让每条 PRINT 字符消息都占 256 字节。 */
typedef struct Msg {
    struct Msg *next;
    uint16_t sender;
    uint16_t msg_id;
    uint16_t msg_len;                 /* payload 字节数 */
    uint8_t  data[];
} Msg;

/* 每个 VM 的线程上下文（1 VM = 1 thread = 1 VMCtx） */
typedef struct VMCtx {
    int  vm_id;
    int  used;                         /* slot holds a live VM (can be false again after remove) */
    int  removed;                      /* remove requested: free buffers when the VM thread exits */                        /* consecutive VM ID: DAVM_VM_ID_FIRST_USER (256) + index */
    char bin_name[512];                /* bin 文件名 */
    int  instance;                     /* 该 bin 的第几份（0-based） */
    /* Code image: the bin bytes this VM's program lives in. Shared by every VM
     * of the same BIN_UUID (cluster.c keeps one copy, refcounted); vm->prog
     * points into it, so the buffer must outlive the VM. */
    struct CodeImage *image;
    uint8_t *bin;                      /* == image->bytes (borrowed), for migrate_out */
    size_t   bin_size;
    DAVM vm;
    struct FarMem *farsec;             /* FAR section (far.h); NULL when the image
                                        * has no FAR variables. Not named "far":
                                        * windef.h defines that as an empty macro. */
    pthread_mutex_t mtx;               /* 消息队列锁 */
    pthread_cond_t  cond;              /* 消息到达信号（IDLE 等待） */
    Msg *queue_head, *queue_tail;
    /* Lock-free "is anything queued" hint for the VM's per-instruction poll.
     * Written under mtx (1 right after a successful link, 0 when the queue is
     * seen empty), read without it: a stale 1 only costs one lock, a stale 0 is
     * impossible because the writer holds mtx and the reader clears under it. */
    volatile int has_msg;
    /* The guest's callback (FOREIGN CBREG): a guest code address the host may
     * invoke with davm_call_addr(). 0 = none registered. */
    davm_word_t guest_cb;
    /* IDLE wake latch: set whenever a message is DEQUEUED (not just enqueued).
     * A guest that checks a flag, is interrupted by the per-instruction poll
     * (which dequeues the answer and runs the handler), and then executes IDLE
     * would otherwise sleep on a queue the poll has already emptied - a lost
     * wakeup that freezes the VM until the next message, i.e. for ever. */
    int wake_latch;
    /* Diagnostics: wall-clock ms when davm_idle() started waiting on the queue,
     * 0 when the VM is not waiting. Read by the stall watchdog only. */
    volatile uint64_t idle_since;

    /* --- 调试状态（dbg_mtx 保护；VM 线程只在 vm_run 检查点读写，调试器线程只在
     * --- VM 暂停（dbg_paused）时读 VM 状态） --- */
    int       dbg_enabled;             /* 该 VM 是否启用调试（服务端开启时全开） */
    int       dbg_paused;              /* VM 是否停在检查点 */
    volatile int dbg_single_step;      /* 单步一条指令后停。Read by the VM thread on
                                        * the post-instruction path without dbg_mtx:
                                        * it is the only thing that makes
                                        * davm_debug_step_check() take the mutex. */
    volatile int dbg_pause_req;        /* pause asked for but not yet honoured. Read by
                                        * every VM thread on the fast path without
                                        * dbg_mtx, so a non-debug VM (debug=0) can be
                                        * paused too while paying only one flag read per
                                        * instruction. The checkpoint turns it into
                                        * dbg_paused=1 (see davm_debug_check). */
    int       dbg_halted;              /* VM 已停机/出错（vm_run 返回） */
    int       dbg_mem_dirty;           /* a debugger wrote vm.mem. A backend that
                                        * keeps the LIVE memory elsewhere (intel_gpu:
                                        * the device slot) pushes it before the next
                                        * launch; otherwise the readback at the end
                                        * of the next quantum resurrects the old
                                        * bytes and the write is silently lost. */
    davm_word_t dbg_skip_break;        /* continue 时跳过该 PC 的断点一次 */
    int       dbg_parked_on_break;     /* 当前暂停是否因断点命中（vs 初始/外部暂停） */
    davm_word_t dbg_breaks[256];       /* breakpoints (virtual PC, one VM word) */
    int       dbg_n_breaks;
    int       dbg_owner;               /* debug client currently driving this VM; 0 = free.
                                        * Several clients may connect at once, but only the
                                        * owner may pause/step/break/migrate it, so two
                                        * debuggers can never interleave control of one VM. */
    pthread_mutex_t dbg_mtx;           /* protects dbg_* fields */
    pthread_cond_t  dbg_cond;          /* VM -> debugger: 暂停/停机信号 */
    pthread_cond_t  dbg_resume;        /* debugger -> VM: 继续/单步信号 */

    /* 线程池调度状态（threadpool 模式；1:1 模式不用） */
    int       tp_scheduled;            /* 是否已在可运行队列（防重复入队） */

    /* SLEEP state: at most one outstanding delay per VM (the answer carries
     * no id, and a guest is single-threaded), so it lives with the VM instead
     * of in a global table whose size would be a guess - the 1024-tile Game of
     * Life parks every tile in SLEEP(1) at the same barrier. Guarded by
     * cluster.c's timer mutex. */
    uint8_t   sleep_used;              /* 1 = waiting for SLEEP_DONE */
    uint16_t  sleep_left;              /* whole seconds left */
    uint64_t  sleep_due_ms;            /* wall-clock deadline it must not beat */
} VMCtx;

/* VM table capacity (fixed upper bound; the table is malloc'd once so a raw
 * VMCtx* stays valid across dynamic starts). Sized for large-scale threadpool
 * stress tests (up to thousands of VMs). */
#define DAVM_MAX_VMS 10000


/* VM manager interface — implemented by main.c, used by the debugger (debug.c).
 * The debugger accesses VMs ONLY through these, so dynamic VM starts never
 * dangle a raw pointer into a realloc'd table. */
int    vm_mgr_count(void);        /* number of live VMs (ids are NOT a dense range) */
VMCtx *vm_mgr_get(int id);        /* by VM id; NULL when no live VM has it */
VMCtx *vm_mgr_at(int slot);       /* raw table slot (check ->used first) */
int    vm_mgr_max_slots(void);    /* table capacity: slots FIRST_USER..max_slots-1 */
/* stop and delete a VM: it disappears from `vms`/`select` immediately, its thread
 * exits at the next step (FLAG_HALT) and its buffers are freed there. 0 = ok. */
int    vm_mgr_remove(int id);
/* Start a HALTED VM again from the image it was loaded from: same id and name,
 * fresh registers/PC/SP/memory, no pending messages or sleep timers. Returns
 * 0 = running, -1 = no such VM / no retained image, -2 = not halted (a running
 * or paused VM must be stopped first), -3 = the image no longer loads,
 * -4 = the backend could not launch it. */
int    vm_mgr_restart(int id);
/* Start `count` copies of `bin` (bytes + size). `enable_debug` puts them into
 * debug mode (breakpoints/step) or not. On success fills out_ids[0..count-1]
 * with the new VM ids and returns 0; on failure returns -1. */
int    vm_mgr_start(const char *bin_name, const uint8_t *bin, size_t bin_size,
                    int count, int enable_debug, int *out_ids);

/* 迁入：从 migration 文件恢复一个 VM（分配新 VM ID，dbg_paused 停在恢复的 PC）。
 * 成功填 *out_id 并返回 0；失败（文件损坏/容量满/加载错误）返回 -1。 */
int    vm_mgr_migrate_in(const char *file, int *out_id);
/* Same, but from an in-memory image (streamed between cluster nodes). */
int    vm_mgr_migrate_in_mem(const uint8_t *buf, size_t len, int *out_id);

/* 线程池模式：调试器 resume（continue/单步）后调用，把暂停的 VM 重新加入可运行
 * 队列。1:1 模式下为 no-op（davm_debug_wait 已通过 cond_signal 唤醒）。 */
void debug_resume_hook(VMCtx *ctx);

/* ---- host services that move a VM's memory (MEM GROW) ------------------
 * A resize reallocs vm->mem and moves the used stack, so the VM has to be
 * parked at an instruction boundary first - the same stop a debugger pause
 * takes, entered through the same per-instruction checkpoint. The park call
 * says whether THIS call parked the VM:
 *   1 = parked by us, the caller must vm_unpark_after_service() it;
 *   0 = it was already parked (a debugger holds it): leave its state alone;
 *  -1 = could not park (halted, a debugger owns it, no checkpoint in time). */
int  vm_park_for_service(VMCtx *ctx, int timeout_ms);
void vm_unpark_after_service(VMCtx *ctx, int parked);
/* Recompute a VM's debug gate after dbg_paused / dbg_pause_req / dbg_single_step
 * / dbg_n_breaks / vm.pause_pending changed. debug.c calls it after its own
 * transitions; cluster.c calls it after restoring a VM's debug state. The gate
 * bit is only ever written here, which is what lets the VM thread read it
 * lock-free (see dbg_state_sync in debug.c). */
void dbg_state_sync(VMCtx *ctx);

/* 启动 TCP 调试服务端（独立线程，监听 127.0.0.1:port）。port <= 0 表示禁用。 */
int debug_server_start(int port);   // 0 = ok, -1 = port already in use

#ifdef __cplusplus
}
#endif

#endif /* DAVM_X86_DEBUG_H */
