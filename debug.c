/*
 * x86linux multi-VM TCP debugger.
 *
 * A standalone TCP server (127.0.0.1:<port>) that drives the RUNNING VM threads
 * by VM ID. It reuses the dasic-dbg instruction-level command semantics
 * (sa / regs / stack / b / c / q), with breakpoints on the DAVM virtual PC.
 *
 * Synchronization contract: the VM thread only ever parks itself at the
 * vm_run debug checkpoint (davm_debug_check -> davm_debug_wait). The debugger
 * thread touches VM state ONLY while dbg_paused is set (VM parked), guarded by
 * dbg_mtx. It never pokes the VM mid-instruction. When the debugger detaches
 * or the server stops, the VMs keep running (dbg_paused is simply cleared).
 */
#include "debug.h"
#include "platform.h"   /* thread_svc_live: pause/remove with live threads */
#include "vm_exec.h"
#include "cluster.h"     /* g_max_vm: the operator's VM limit, not the table size */
#include "migration.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#ifndef _WIN32
#include <strings.h>   /* strcasecmp (MinGW has it in string.h) */
#endif

#include "socket_compat.h"
#define DBC_MAX_CMD    512
#define DBC_MAX_MEM    4096   /* max bytes per single mem read */
#define DBC_MAX_WRITE  128    /* max bytes per single memory write */
/* largest possible migration image: header + bin + fixed image + memory */
/* largest snapshot image this node would ever accept: header + program +
 * fixed state + one full data window */
#define MIG_MAX_IMAGE  ((size_t)(64 + DAVM_BIN_MAX + sizeof(MigImage) + DAVM_MEM_LIMIT))

/* VM access goes through the vm_mgr_* interface (main.c) — no raw table pointer
 * here, so dynamic VM starts never dangle. */

/* ================= VM-side debug hooks (override vm.c weak versions) ========= */

/* ---- the debug state machine ------------------------------------------------
 * One word decides whether the run loop does anything per instruction. Four
 * states are derived from the dbg_* fields below:
 *
 *   run          nothing armed; the loop runs a bare vm_step
 *   check        breakpoints / a finished step / a migration pause are armed
 *   park-request a park was asked for on a running VM, not yet honoured
 *   parked       parked at an instruction boundary; the debugger owns it
 *
 * The state is mirrored into DAVM_EV_DEBUG, the only bit the VM thread reads.
 * The VM thread never writes it: every transition happens here, under dbg_mtx,
 * on the debugger side. That is what makes the fast path lock-free - there is
 * no arm to lose to a concurrent retraction, so a stale bit can only cost one
 * extra test.
 *
 * dbg_state_sync() is the transition function: call it (holding dbg_mtx) after
 * every write to dbg_paused / dbg_pause_req / dbg_single_step / dbg_n_breaks /
 * vm.pause_pending, and it recomputes the gate bit.
 */
void dbg_state_sync(VMCtx *ctx)
{
    if (ctx->dbg_paused || ctx->dbg_pause_req || ctx->dbg_single_step ||
        ctx->dbg_n_breaks > 0 || ctx->vm.pause_pending)
        __atomic_fetch_or(&ctx->vm.host_ev, (uint32_t)DAVM_EV_DEBUG, __ATOMIC_RELEASE);
    else
        __atomic_fetch_and(&ctx->vm.host_ev, ~(uint32_t)DAVM_EV_DEBUG, __ATOMIC_RELEASE);
}

/* Called by the VM thread BEFORE every instruction inside vm_run. Return non-zero
 * to park the VM on the upcoming instruction (breakpoint hit / initial debug
 * pause / async pause request). Sets dbg_paused + signals the debugger. */
int davm_debug_check(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (!ctx) {
        /* No cluster context (1:1 mode): nothing can ever ask for a checkpoint,
         * so retire the gate instead of being called per instruction. */
        __atomic_fetch_and(&vm->host_ev, ~(uint32_t)DAVM_EV_DEBUG, __ATOMIC_RELEASE);
        return 0;
    }
    /* Lock-free test first: a gate bit left over from a debug session that has
     * gone idle costs this comparison and nothing else. */
    if (!ctx->dbg_paused && !ctx->dbg_pause_req && ctx->dbg_n_breaks == 0 &&
        !vm->pause_pending)
        return 0;

    pthread_mutex_lock(&ctx->dbg_mtx);
    int pause = 0;
    int hit = 0;
    /* breakpoint on the upcoming instruction (skip the one we just resumed from) */
    if (vm->pc != ctx->dbg_skip_break) {
        for (int i = 0; i < ctx->dbg_n_breaks; i++)
            if (ctx->dbg_breaks[i] == vm->pc) { pause = 1; hit = 1; break; }
    }
    ctx->dbg_skip_break = DBG_PC_NONE;      /* skip applies to one resume only */
    if (ctx->dbg_paused || ctx->dbg_pause_req)
        pause = 1;                     /* initial debug pause / async pause */
    /* The guest just reached a safe point: honour a pause that arrived while it
     * was in a non-migratable region. This checkpoint runs BEFORE the next
     * instruction, so the VM parks immediately after SET_MIGRATABLE. */
    if (vm->pause_pending && vm->migratable) {
        vm->pause_pending = 0;
        pause = 1;
    }

    if (pause) {
        ctx->dbg_paused = 1;           /* the request is now a fact */
        ctx->dbg_parked_on_break = hit;  /* remember whether this was a breakpoint */
        dbg_state_sync(ctx);             /* PARKED */
        pthread_cond_signal(&ctx->dbg_cond);   /* tell the debugger we stopped */
    }
    pthread_mutex_unlock(&ctx->dbg_mtx);
    return pause;
}

/* Called by the VM thread AFTER every instruction inside vm_run. Return non-zero
 * to park the VM because a single-step finished (PC already advanced past the
 * stepped instruction). */
int davm_debug_step_check(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    /* The only thing this hook does is finish a step, and the flag is volatile:
     * test it before taking the mutex, so a debug-enabled VM that is just
     * running costs one load per instruction. */
    if (!ctx) {
        __atomic_fetch_and(&vm->host_ev, ~(uint32_t)DAVM_EV_DEBUG, __ATOMIC_RELEASE);
        return 0;
    }
    if (!ctx->dbg_single_step) return 0;

    pthread_mutex_lock(&ctx->dbg_mtx);
    int pause = 0;
    if (ctx->dbg_single_step) pause = 1;

    if (pause) {
        ctx->dbg_paused = 1;
        ctx->dbg_single_step = 0;      /* single-step done -> clear */
        dbg_state_sync(ctx);           /* PARKED */
        pthread_cond_signal(&ctx->dbg_cond);
    }
    pthread_mutex_unlock(&ctx->dbg_mtx);
    return pause;
}

/* Called by the VM thread right after davm_debug_check returns non-zero. Blocks
 * until the debugger clears dbg_paused (continue/step) or the VM must stop. */
void davm_debug_wait(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->dbg_mtx);
    while (ctx->dbg_paused && !ctx->dbg_halted)
        pthread_cond_wait(&ctx->dbg_resume, &ctx->dbg_mtx);
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* ================= debugger-side helpers ================= */

static void dbg_send(sock_t fd, const char *s)
{
    if (sock_is_invalid(fd)) return;
    size_t n = strlen(s);
    ssize_t w = sock_write(fd, s, n);
    (void)w;
}

static void dbg_sendf(sock_t fd, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    dbg_send(fd, buf);
}

/* read one '\n'-terminated line (handles TCP coalescing/fragmentation). Returns
 * length, or -1 on EOF/error, -2 if the line exceeds the buffer. */
static int dbg_readline(sock_t fd, char *buf, int max)
{
    int n = 0;
    while (n < max - 1) {
        char c;
        ssize_t r = sock_read(fd, &c, 1);
        if (r <= 0) return (n == 0) ? -1 : n;   /* EOF/error */
        if (c == '\n') { buf[n] = '\0'; return n; }
        if (c == '\r') continue;
        buf[n++] = c;
    }
    /* overlong: drain until newline, report overflow */
    char c;
    while (sock_read(fd, &c, 1) == 1 && c != '\n') ;
    return -2;
}

/* Wait for the selected VM to park (pause or halt). Must hold dbg_mtx on entry
 * (released+reacquired by the cond wait). */
static void dbg_wait_parked(VMCtx *ctx)
{
    while (!ctx->dbg_paused && !ctx->dbg_halted)
        pthread_cond_wait(&ctx->dbg_cond, &ctx->dbg_mtx);
}

/* Bounded variant of the above, for a caller that must answer the client even
 * when the VM cannot reach a checkpoint. Caller holds dbg_mtx; the mutex is
 * dropped between polls so the VM thread can take it and report the stop.
 * 1 = stopped (paused or halted), 0 = timeout still running. */
static int dbg_wait_parked_ms(VMCtx *ctx, int timeout_ms)
{
    int waited = 0;
    while (!ctx->dbg_paused && !ctx->dbg_halted) {
        if (waited >= timeout_ms) return 0;
        pthread_mutex_unlock(&ctx->dbg_mtx);
        cluster_sleep_ms(2);
        pthread_mutex_lock(&ctx->dbg_mtx);
        waited += 2;
    }
    return 1;
}

/* Ask a VM to stop at its next checkpoint and wait (bounded) until it does.
 * Caller holds dbg_mtx. Works for a debug=0 VM too: the request flag is what the
 * per-instruction fast path reads, and cluster_wake_vm() breaks a guest out of
 * davm_idle() (SLEEP/INPUT wait), which has no message coming. A backend that
 * drives its VMs from a scheduler (GPU) is poked so it re-examines the VM. */
static int dbg_park_request(VMCtx *ctx, int timeout_ms, int force)
{
    if (ctx->dbg_halted || ctx->dbg_paused)
        return 1;
    /* The guest declared the current region non-migratable: remember the request
     * and let it run on. It parks at the first SET_MIGRATABLE, not here.
     *
     * `force` skips that wait for actions that do not carry the VM onward - halt
     * (the image is reloaded on start, and the timers are released) and a
     * read-only query, which must not stall for the rest of a 30 s sleep. */
    if (!force && !ctx->vm.migratable) {
        ctx->vm.pause_pending = 1;
        dbg_state_sync(ctx);          /* CHECK: park at the next safe point */
        return 0;
    }
    ctx->dbg_pause_req = 1;
    dbg_state_sync(ctx);              /* PARK_REQ */
    cluster_wake_vm(ctx);
    if (!(vm_exec_caps() & VM_EXEC_CAP_IDLE_PARK))
        debug_resume_hook(ctx);     /* scheduler-driven backend: wake it */
    return dbg_wait_parked_ms(ctx, timeout_ms);
}

/* Ensure the VM is parked at an instruction boundary before a read-only query.
 * If it is running, issue a VM-level pause request and wait for it to park —
 * never read regs/mem concurrently with vm_step. Caller must hold dbg_mtx. */
static void dbg_park_for_read(VMCtx *ctx)
{
    dbg_park_request(ctx, 2000, 1);
}

/* ---- park a VM for a host service that moves its memory (MEM GROW) -------
 * Same checkpoint as a debugger pause, but with a different owner: only a VM
 * nobody is debugging may be taken, and the caller gets back whether it has
 * to resume it (a VM a debugger already parked keeps its pause). */
int vm_park_for_service(VMCtx *ctx, int timeout_ms)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted || ctx->dbg_owner) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return -1;                       /* stopped, or somebody else drives it */
    }
    if (ctx->dbg_paused) {               /* already still: nothing to do */
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return 0;
    }
    const int ok = dbg_park_request(ctx, timeout_ms, 1);
    const int paused = ctx->dbg_paused;
    pthread_mutex_unlock(&ctx->dbg_mtx);
    return (ok && paused) ? 1 : -1;
}

void vm_unpark_after_service(VMCtx *ctx, int parked)
{
    if (parked != 1) return;              /* not ours to resume */
    pthread_mutex_lock(&ctx->dbg_mtx);
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    dbg_state_sync(ctx);                  /* RUN, unless breakpoints are armed */
    pthread_cond_signal(&ctx->dbg_resume);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    debug_resume_hook(ctx);               /* threadpool: back on the run queue */
}

/* ================= multi-client ownership =================
 *
 * The debug listener accepts several clients at once (an IDE debugging a VM
 * while the cluster manager runs its control traffic on the same node). Each
 * connection has a client id and every VM has one owner: reading or driving a
 * VM's live state requires being that owner. Two debuggers can therefore never
 * interleave pause/step on the same VM, and the manager gets a clear error
 * instead of silently corrupting a session that is being debugged.
 */

static pthread_mutex_t g_client_id_mtx = PTHREAD_MUTEX_INITIALIZER;
static int             g_next_client_id = 1;

static int client_next_id(void)
{
    pthread_mutex_lock(&g_client_id_mtx);
    const int id = g_next_client_id++;
    pthread_mutex_unlock(&g_client_id_mtx);
    return id;
}

/* VM table mutations (new id allocation, slot reuse) are serialized here: the
 * manager API is single-threaded by contract and now several clients can call
 * it at the same time. */
static pthread_mutex_t g_table_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Take the VM for this client, or explain why not. 1 = the caller may proceed. */
static int dbg_claim(VMCtx *ctx, int cid, sock_t fd)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_owner == 0 || ctx->dbg_owner == cid) {
        ctx->dbg_owner = cid;
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return 1;
    }
    const int holder = ctx->dbg_owner;
    pthread_mutex_unlock(&ctx->dbg_mtx);
    dbg_sendf(fd, "error: vm %d is controlled by another debug client (#%d)\n",
              ctx->vm_id, holder);
    return 0;
}

/* Drop everything this client owns and let those VMs run again (disconnect or
 * 'q'): a debugger that goes away must never leave a VM parked forever. */
static void dbg_release_all(int cid)
{
    for (int i = DAVM_VM_ID_FIRST_USER; i < vm_mgr_max_slots(); i++) {
        VMCtx *c = vm_mgr_at(i);
        if (!c || !c->used) continue;

        pthread_mutex_lock(&c->dbg_mtx);
        if (c->dbg_owner != cid) {
            pthread_mutex_unlock(&c->dbg_mtx);
            continue;
        }
        c->dbg_owner = 0;
        int was_paused = c->dbg_paused;
        c->dbg_paused = 0;
        c->dbg_pause_req = 0;
        c->dbg_single_step = 0;
        c->dbg_skip_break = DBG_PC_NONE;
        dbg_state_sync(c);
        pthread_cond_signal(&c->dbg_resume);
        pthread_mutex_unlock(&c->dbg_mtx);

        /* Only a VM that was parked is out of the run queue. A running VM still
         * owns its worker (and a scheduler backend is simply poked). */
        if (was_paused || !(vm_exec_caps() & VM_EXEC_CAP_IDLE_PARK))
            debug_resume_hook(c);   /* threadpool: put the VM back on the run queue */
    }
}

/* Commands that read or change a VM's LIVE state (as opposed to the node's
 * inventory) need exclusive ownership of that VM. */
static int cmd_needs_vm(const char *cmd)
{
    return !strcasecmp(cmd, "regs")   || !strcasecmp(cmd, "stack") ||
           !strcasecmp(cmd, "mem")    || !strcasecmp(cmd, "wm")    ||
           !strcasecmp(cmd, "sa")    ||
           !strcasecmp(cmd, "c")      || !strcasecmp(cmd, "continue") ||
           !strcasecmp(cmd, "pause")  || !strcasecmp(cmd, "resume") ||
           !strcasecmp(cmd, "halt")   || !strcasecmp(cmd, "restart") ||
           !strcasecmp(cmd, "b")      ||
           !strcasecmp(cmd, "bdel")   || !strcasecmp(cmd, "bclear") ||
           !strcasecmp(cmd, "bset");
}

static VMCtx *dbg_get_vm(int id)
{
    return vm_mgr_get(id);
}

/* read exactly `n` bytes (binary bin transfer for the start command). Returns n
 * on success, -1 on EOF/error mid-transfer. */
static int dbg_read_bytes(sock_t fd, uint8_t *buf, int n)
{
    int got = 0;
    while (got < n) {
        ssize_t r = sock_read(fd, buf + got, (size_t)(n - got));
        if (r <= 0) return -1;
        got += (int)r;
    }
    return got;
}

/* ================= command dispatch ================= */

static void cmd_regs(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        dbg_send(fd, "halted\n");
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return;
    }
    if (!ctx->dbg_paused) {
        dbg_send(fd, "running\n");
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return;
    }
    DAVM *vm = &ctx->vm;
    /* CS/DS/SS are the segment registers every DAVM backend already carries
     * (cb/db/ss). They are appended, so a client that reads the line up to FLAGS
     * (every existing script) is unaffected; clients that want the segments parse
     * the trailing fields. CS = program-space base, DS = data-space base,
     * SS = stack segment top (sp counts bytes used down from it). */
    /* FA is appended (8 hex digits, the binary32 bit pattern) so a debugger
     * can show the float accumulator next to A-D. */
    dbg_sendf(fd, "PC=0x%04llx SP=0x%04llx A=%u B=%u C=%u D=%u FLAGS=%c%c%c%c"
                  " CS=0x%04x DS=0x%04x SS=0x%04x FA=0x%08x\n",
              (unsigned long long)vm->pc, (unsigned long long)vm->sp, vm->reg[0], vm->reg[1], vm->reg[2], vm->reg[3],
              (vm->flags & FLAG_ZERO) ? 'Z' : '-',
              (vm->flags & FLAG_CARRY) ? 'C' : '-',
              (vm->flags & FLAG_NEG) ? 'N' : '-',
              (vm->flags & FLAG_HALT) ? 'H' : '-',
              vm->cb, vm->db, vm->ss, (unsigned)vm->fa);
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

static void cmd_stack(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (!ctx->dbg_paused && !ctx->dbg_halted) {
        dbg_send(fd, "running\n");
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return;
    }
    DAVM *vm = &ctx->vm;
    dbg_sendf(fd, "SP=0x%016llx SS=0x%016llx\n",
              (unsigned long long)(vm->ss - vm->sp), (unsigned long long)vm->ss);
    int n = (int)(vm->sp / DAVM_WORD_BYTES);
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        davm_word_t addr = vm->ss - vm->sp + (davm_word_t)i * DAVM_WORD_BYTES;
        /* data-space offset: go through the accessor so the segment base applies */
        davm_word_t v = davm_read64(vm, addr);
        dbg_sendf(fd, "  [0x%016llx] = %llu (0x%016llx)\n",
                  (unsigned long long)addr, (unsigned long long)v, (unsigned long long)v);
    }
    if (n <= 0) dbg_send(fd, "  (stack empty)\n");
    dbg_send(fd, "\n");   /* empty-line end marker (matches sections/vms) */
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* single-step: resume for exactly ONE instruction, then park again. */
static void cmd_step(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        dbg_send(fd, "halted\n");
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return;
    }
    /* Step executes the current instruction even if it is a breakpoint we are
     * parked on, so skip that breakpoint once (mirrors cmd_continue). */
    ctx->dbg_skip_break = ctx->dbg_parked_on_break ? ctx->vm.pc : DBG_PC_NONE;
    ctx->dbg_parked_on_break = 0;
    ctx->dbg_single_step = 1;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    ctx->dbg_enabled = 1;             /* stepping implies a debug session */
    dbg_state_sync(ctx);              /* CHECK: this one instruction, then park */
    pthread_cond_signal(&ctx->dbg_resume);
    debug_resume_hook(ctx);   /* threadpool: 重新入队；1:1: no-op */
    /* A guest parked by the migration YIELD sits in an IDLE loop: wake it. A guest
     * that is NOT holding is left alone - a message delivered to a running guest
     * would clobber A (the interrupt dispatch puts msg_id into A). */
    cluster_vm_resume((uint16_t)ctx->vm_id);
    dbg_wait_parked(ctx);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    cmd_regs(fd, ctx);   /* report the post-step state */
}

/* Continue blocks until the VM stops (breakpoint / halt / pause). While it
 * waits, the client may send the very command that stops it - the IDE's Pause
 * button writes `pause` on this same connection after `c`. A plain cond wait
 * leaves that line unread until the VM stops on its own, which never happens
 * for a guest without breakpoints. Serve pause/halt here; refuse anything else
 * explicitly, because answering it would have to wait for the same stop. */
static void cmd_pause(sock_t fd, VMCtx *ctx);
static void cmd_halt(sock_t fd, VMCtx *ctx);
static void cmd_vms(sock_t fd, const char *arg);
static void cmd_caps(sock_t fd);
static void cmd_binfo(sock_t fd, const char *arg);
static const char *skip_ws(const char *p);

static void dbg_continue_wait(sock_t fd, VMCtx *ctx)
{
    for (;;) {
        pthread_mutex_lock(&ctx->dbg_mtx);
        const int stopped = ctx->dbg_paused || ctx->dbg_halted;
        pthread_mutex_unlock(&ctx->dbg_mtx);
        if (stopped) return;

        if (!sock_wait_readable(fd, 2)) continue;

        char line[DBC_MAX_CMD];
        int n = dbg_readline(fd, line, sizeof(line));
        if (n == -1) return;                      /* client gone */
        if (n == -2) { dbg_send(fd, "error: command too long\n"); continue; }

        char *cmd = line;
        while (*cmd && isspace((unsigned char)*cmd)) cmd++;
        char *e = cmd + strlen(cmd);
        while (e > cmd && isspace((unsigned char)e[-1])) e--;
        *e = '\0';
        if (!*cmd) continue;

        if (strcasecmp(cmd, "pause") == 0)     cmd_pause(fd, ctx);
        else if (strcasecmp(cmd, "halt") == 0) cmd_halt(fd, ctx);
        /* Read-only queries do not need the VM to be parked: answering them
         * here keeps a VM list / identity query working while `c` waits for a
         * stop, instead of answering "busy" and leaving the caller's read
         * pending forever (there is no terminator after an error line). */
        else if (strncasecmp(cmd, "vms", 3) == 0 &&
                 (cmd[3] == '\0' || isspace((unsigned char)cmd[3])))
            cmd_vms(fd, skip_ws(cmd + 3));
        else if (strcasecmp(cmd, "caps") == 0) cmd_caps(fd);
        else if (strncasecmp(cmd, "binfo ", 6) == 0) cmd_binfo(fd, cmd + 6);
        else dbg_send(fd, "error: busy: VM is running (only pause/halt/vms/caps/binfo are served)\n");
    }
}

/* continue: run to next breakpoint or halt; skip the breakpoint we are parked on. */
static void cmd_continue(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        dbg_send(fd, "halted\n");
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return;
    }
    /* Skip the breakpoint only if we are actually parked ON one (a breakpoint
     * hit). For an initial debug pause (entry) or an async pause, do NOT skip,
     * so a breakpoint on the current PC still fires on continue. */
    ctx->dbg_skip_break = ctx->dbg_parked_on_break ? ctx->vm.pc : DBG_PC_NONE;
    ctx->dbg_parked_on_break = 0;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    dbg_state_sync(ctx);
    pthread_cond_signal(&ctx->dbg_resume);
    debug_resume_hook(ctx);   /* threadpool: 重新入队；1:1: no-op */
    /* A guest parked by the migration YIELD sits in an IDLE loop: wake it. */
    cluster_vm_resume((uint16_t)ctx->vm_id);
    pthread_mutex_unlock(&ctx->dbg_mtx);

    dbg_continue_wait(fd, ctx);

    pthread_mutex_lock(&ctx->dbg_mtx);
    const int halted = ctx->dbg_halted;
    pthread_mutex_unlock(&ctx->dbg_mtx);
    if (halted) dbg_send(fd, "halted\n");
    else cmd_regs(fd, ctx);
}

/* Pause: park the VM at its next checkpoint and answer with what really
 * happened. Works for a debug=0 VM too (dbg_pause_req) and wakes a guest that
 * is asleep in IDLE (SLEEP/INPUT), so the stop does not wait for its next
 * message. The reply is "paused" only when the VM thread has reported in. */
static void cmd_pause(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        dbg_send(fd, "halted\n");
        return;
    }
    /* A pause parks one context. A thread is a context too, and it cannot be
     * parked (it is a host pthread inside davm_step): answering "paused" while
     * the workers keep running would hand a debugger a memory image that
     * changes under it. Refuse, and say how to get a still VM. */
    {
        const int live = thread_svc_live(&ctx->vm);
        if (live > 0) {
            pthread_mutex_unlock(&ctx->dbg_mtx);
            dbg_sendf(fd, "error: VM %d has %d live thread(s); pause stops only the "
                          "VM's own context - THREAD-JOIN them first\n", ctx->vm_id, live);
            return;
        }
    }
    const int stopped = dbg_park_request(ctx, 2000, 0);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    dbg_send(fd, stopped ? "paused\n" : "pause requested\n");
}

/* resume: clear the pause and answer at once. `c` blocks until the next stop,
 * which a manager action must not do (a guest with no breakpoint would hold the
 * client forever); the caller refreshes `vms`/`regs` when it wants the state. */
static void cmd_resume(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        dbg_send(fd, "halted\n");
        return;
    }
    /* Parked ON a breakpoint: the instruction at PC has not run yet, so let it
     * through once (same rule as cmd_continue). */
    ctx->dbg_skip_break = ctx->dbg_parked_on_break ? ctx->vm.pc : DBG_PC_NONE;
    ctx->dbg_parked_on_break = 0;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    dbg_state_sync(ctx);
    pthread_cond_signal(&ctx->dbg_resume);
    debug_resume_hook(ctx);
    cluster_vm_resume((uint16_t)ctx->vm_id);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    dbg_send(fd, "running\n");
}

/* Bounded wait until the VM has really finished (dbg_halted). Caller holds
 * dbg_mtx; it is dropped between polls so the VM thread can report in. */
static int dbg_wait_halted_ms(VMCtx *ctx, int timeout_ms)
{
    int waited = 0;
    while (!ctx->dbg_halted) {
        if (waited >= timeout_ms) return 0;
        pthread_mutex_unlock(&ctx->dbg_mtx);
        cluster_sleep_ms(2);
        pthread_mutex_lock(&ctx->dbg_mtx);
        waited += 2;
    }
    return 1;
}

/* halt: stop executing but KEEP the VM in the table (state halted) so it can
 * still be read and then removed. Park first, then set FLAG_HALT while parked:
 * writing the flag under a running VM would race the instruction loop. */
static void cmd_halt(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_halted) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        dbg_send(fd, "halted\n");
        return;
    }
    if (!dbg_park_request(ctx, 2000, 1)) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        dbg_send(fd, "error: VM did not reach a checkpoint (still running)\n");
        return;
    }
    ctx->vm.flags |= FLAG_HALT;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    dbg_state_sync(ctx);
    pthread_cond_signal(&ctx->dbg_resume);
    debug_resume_hook(ctx);
    cluster_vm_resume((uint16_t)ctx->vm_id);
    /* The backend completes the stop asynchronously (CPU: the worker reaches
     * vm_step; GPU: the scheduler's next pass calls task_finish). Answer
     * "halted" only once dbg_halted says so, or the manager's immediate vms
     * refresh still shows a running VM. */
    const int done = dbg_wait_halted_ms(ctx, 2000);
    if (done)
        /* A stopped VM will never consume its pending timers, and a later start
         * begins from a fresh image: drop them now, or an old sleep could answer
         * a new one. Pause keeps them on purpose (that is what makes a pause in
         * SLEEP resumable). */
        vm_res_release((uint16_t)ctx->vm_id);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    dbg_send(fd, done ? "halted\n" : "error: halt requested but the VM is still running\n");
}

/* start: run a halted VM again from the image it was loaded from (same id,
 * same name, registers/PC/memory back to the initial state). The manager's
 * "Start VM" action: it is deliberately not the upload command. A VM that is
 * running or paused must be stopped first. */
static void cmd_restart(sock_t fd, VMCtx *ctx)
{
    const int rc = vm_mgr_restart(ctx->vm_id);
    switch (rc) {
    case 0:
        dbg_sendf(fd, "STARTED %d\n", ctx->vm_id);
        break;
    case -2:
        dbg_sendf(fd, "error: VM %d is not halted (stop it before starting it again)\n",
                  ctx->vm_id);
        break;
    case -1:
        dbg_sendf(fd, "error: VM %d has no retained image to start from\n", ctx->vm_id);
        break;
    case -3:
        dbg_sendf(fd, "error: the retained image of VM %d no longer loads\n", ctx->vm_id);
        break;
    case -5:
        dbg_sendf(fd, "error: VM %d still has a thread inside a host call; it cannot be "
                      "restarted over its own memory\n", ctx->vm_id);
        break;
    default:
        dbg_sendf(fd, "error: VM %d could not be launched by the %s backend\n",
                  ctx->vm_id, vm_exec_name());
        break;
    }
}

static void cmd_break(sock_t fd, VMCtx *ctx, const char *arg)
{
    /* A 64-bit VM numbers instructions with a whole VM word. Truncating the
     * address here made every breakpoint past 64 KiB unfireable: an 800 KiB
     * guest (pc 0xb0a91) could not be broken on at all. Base 0 accepts 0x...
     * and plain decimal. */
    davm_word_t pc = (davm_word_t)strtoull(arg, NULL, 0);
    pthread_mutex_lock(&ctx->dbg_mtx);
    if (ctx->dbg_n_breaks >= DBC_MAX_BREAKS) {
        dbg_send(fd, "breakpoint table full\n");
    } else {
        ctx->dbg_breaks[ctx->dbg_n_breaks++] = pc;
        /* Same trade `bset` makes: a breakpoint only fires when the VM takes the
         * checkpoint path, and a VM that was not started for a debugger does not
         * by default. Without this, a `b` on a running command-line VM was
         * accepted and never fired. */
        ctx->dbg_enabled = 1;
        ctx->dbg_skip_break = DBG_PC_NONE;   /* a stale skip must not eat this one */
        dbg_state_sync(ctx);                 /* CHECK */
        dbg_sendf(fd, "breakpoint set at 0x%04llx\n", (unsigned long long)pc);
    }
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

static void cmd_breaks(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    for (int i = 0; i < ctx->dbg_n_breaks; i++)
        dbg_sendf(fd, "%d: 0x%04llx\n", i, (unsigned long long)ctx->dbg_breaks[i]);
    if (ctx->dbg_n_breaks == 0) dbg_send(fd, "(none)\n");
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* delete the breakpoint at <addr> (if present). */
static void cmd_break_del(sock_t fd, VMCtx *ctx, const char *arg)
{
    davm_word_t pc = (davm_word_t)strtoull(arg, NULL, 0);
    pthread_mutex_lock(&ctx->dbg_mtx);
    int found = 0;
    for (int i = 0; i < ctx->dbg_n_breaks; i++) {
        if (ctx->dbg_breaks[i] == pc) {
            for (int j = i; j < ctx->dbg_n_breaks - 1; j++)
                ctx->dbg_breaks[j] = ctx->dbg_breaks[j + 1];
            ctx->dbg_n_breaks--;
            dbg_state_sync(ctx);             /* CHECK, or RUN when the last one went */
            found = 1;
            break;
        }
    }
    dbg_sendf(fd, found ? "breakpoint cleared at 0x%04llx\n" : "no breakpoint at 0x%04llx\n",
              (unsigned long long)pc);
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* clear ALL breakpoints on the selected VM. */
static void cmd_break_clear(sock_t fd, VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    ctx->dbg_n_breaks = 0;
    dbg_state_sync(ctx);                 /* RUN unless a step/pause is pending */
    dbg_send(fd, "breakpoints cleared\n");
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* batch-set breakpoints: clear existing, then set each hex/dec addr in arg.
 * A single round-trip for the IDE to apply all source breakpoints at once. */
static void cmd_break_set(sock_t fd, VMCtx *ctx, const char *arg)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    ctx->dbg_n_breaks = 0;
    const char *p = arg;
    while (*p && ctx->dbg_n_breaks < DBC_MAX_BREAKS) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *end = NULL;
        unsigned long long v = strtoull(p, &end, 0);
        if (end == p) break;   /* no conversion */
        ctx->dbg_breaks[ctx->dbg_n_breaks++] = (davm_word_t)v;
        p = end;
    }
    dbg_sendf(fd, "breakpoints set: %d\n", ctx->dbg_n_breaks);
    /* A breakpoint only fires when the VM takes the checkpoint path. A debug=0
     * VM does not by default, so setting one turns that on for this VM (the
     * same trade the debug=1 start makes: a mutex per instruction). */
    if (ctx->dbg_n_breaks > 0) {
        ctx->dbg_enabled = 1;
        ctx->dbg_skip_break = DBG_PC_NONE;
    }
    dbg_state_sync(ctx);
    pthread_mutex_unlock(&ctx->dbg_mtx);
}

/* The name field of a `vms`/`vm` line is parsed by clients, so it is never
 * empty: a VM with no name (an image whose sender had none and whose bin has
 * none either) gets a placeholder instead of a line nobody can parse. */
static const char *vm_label(const VMCtx *c)
{
    return c->bin_name[0] ? c->bin_name : "(unnamed)";
}

/* Number of live VMs: the denominator the client uses for paging. Ids are
 * sparse (a removed VM leaves its id unused), so this is a scan, not g_n_vms. */
static int vm_count_live(void)
{
    int total = 0;
    for (int i = DAVM_VM_ID_FIRST_USER; i < vm_mgr_max_slots(); i++) {
        VMCtx *c = vm_mgr_at(i);
        if (c && c->used) total++;
    }
    return total;
}

/* `vms` alone lists every VM (the form the shell/python tools and the old IDE
 * read). `vms <offset> <limit>` answers one page and prefixes it with
 * `total <n>`: the manager needs the count to draw the pager, but must never
 * receive the whole table for a node with thousands of VMs.
 *
 * The offset counts live VMs, not ids: ids are sparse, so offset 100 is the
 * 101st VM in id order, whatever its id happens to be. A page is bounded by
 * DBG_VMS_MAX_PAGE so one request can never fill a client's buffer. */
#define DBG_VMS_MAX_PAGE 1000

static void cmd_vms(sock_t fd, const char *arg)
{
    long offset = 0;
    long limit  = 0;
    int  paged  = 0;

    if (arg && *arg) {
        char extra;
        if (sscanf(arg, "%ld %ld %c", &offset, &limit, &extra) != 2) {
            dbg_send(fd, "error: usage: vms [<offset> <limit>]\n");
            return;
        }
        if (offset < 0) offset = 0;
        if (limit < 1) limit = 1;
        if (limit > DBG_VMS_MAX_PAGE) limit = DBG_VMS_MAX_PAGE;
        paged = 1;
    }

    const int total = paged ? vm_count_live() : 0;
    if (paged) dbg_sendf(fd, "total %d\n", total);

    int index = 0;      /* position in the live list */
    int sent  = 0;
    for (int i = DAVM_VM_ID_FIRST_USER; i < vm_mgr_max_slots(); i++) {
        VMCtx *c = vm_mgr_at(i);
        if (!c || !c->used) continue;          /* ids are not a dense range */
        const int pos = index++;
        if (paged) {
            if (pos < offset) continue;
            if (sent >= limit) break;
        }
        pthread_mutex_lock(&c->dbg_mtx);
        const char *state = c->dbg_halted ? "halted" : c->dbg_paused ? "paused" : "running";
        dbg_sendf(fd, "%d: %s #%d %s\n", c->vm_id, vm_label(c), c->instance, state);
        pthread_mutex_unlock(&c->dbg_mtx);
        sent++;
    }
    dbg_send(fd, "\n");   /* empty line = end-of-list marker */
}

static const char *skip_ws(const char *p)
{
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

/* query one VM by id. Read-only — never mutates VM state. */
static void cmd_vm(sock_t fd, const char *arg)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    pthread_mutex_lock(&c->dbg_mtx);
    const char *state = c->dbg_halted ? "halted" : c->dbg_paused ? "paused" : "running";
    dbg_sendf(fd, "%d: %s #%d %s\n", c->vm_id, vm_label(c), c->instance, state);
    pthread_mutex_unlock(&c->dbg_mtx);
}

/* Where the data segment starts INSIDE vm->mem. A Harvard backend keeps
 * code/rodata/interrupt in the shared image (not in vm->mem), so the data
 * segment starts at 0; a von Neumann one lays it out after the program
 * sections. */
static uint16_t data_base(const DAVM *vm)
{
    /* vm->mem holds the DATA segment only: x86linux keeps the program in
     * vm->prog (ram_size = data_len) and the AVR copies data to SRAM, so db is
     * the base. The old "code+rodata+interrupt" guess described the von Neumann
     * layout where the program sat at mem[0] - with it every data read pointed
     * past the image and every code read returned the data segment. */
    return vm->db;
}

/* Map a section name to (base, size). base is the address inside the section's
 * own space: program space (code/rodata/interrupt, read from vm->prog) or data
 * space (data/heap/stack, read from vm->mem). Returns 0 on match. */
static int section_info(DAVM *vm, const char *sec, uint16_t *base, uint16_t *size)
{
    if (strcasecmp(sec, "code") == 0) {
        *base = 0;
        *size = vm->code_len;
        return 0;
    }
    if (strcasecmp(sec, "rodata") == 0) {
        *base = vm->code_len;
        *size = vm->rodata_len;
        return 0;
    }
    if (strcasecmp(sec, "interrupt") == 0) {
        *base = (uint16_t)(vm->code_len + vm->rodata_len);
        *size = vm->interrupt_len;
        return 0;
    }
    if (strcasecmp(sec, "data") == 0) {
        /* data 段 + 变量区（#VARSIZE），直到 heap 起点 */
        const uint16_t db = data_base(vm);
        *base = db;
        *size = (uint16_t)(vm->heap_base - db);
        return 0;
    }
    if (strcasecmp(sec, "heap") == 0) {
        *base = vm->heap_base;
        *size = (uint16_t)(vm->stack_top - vm->heap_base + 1);
        return 0;
    }
    if (strcasecmp(sec, "stack") == 0) {
        *base = (uint16_t)(vm->ss - vm->sp);   /* address: ss - used bytes */
        *size = vm->sp;
        return 0;
    }
    return -1;
}

/* code/rodata/interrupt bytes come from the program image, everything else
 * from the data memory. */
static int section_in_prog_space(const char *sec)
{
    return strcasecmp(sec, "code") == 0 || strcasecmp(sec, "rodata") == 0
        || strcasecmp(sec, "interrupt") == 0;
}

/* sections <vmid> — list the VM's debuggable memory sections (read-only). */
static void cmd_sections(sock_t fd, const char *arg)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    DAVM *vm = &c->vm;
    pthread_mutex_lock(&c->dbg_mtx);
    dbg_park_for_read(c);   /* 保证读的是指令边界的一致快照 */
    dbg_sendf(fd, "code base=0 size=%u\n", vm->code_len);
    if (vm->rodata_len > 0)
        dbg_sendf(fd, "rodata base=0 size=%u\n", vm->rodata_len);
    /* data 段 + 变量区（#VARSIZE），直到 heap 起点 */
    {
        unsigned data_total = (unsigned)(vm->heap_base - data_base(vm));
        if (data_total > 0)
            dbg_sendf(fd, "data base=0 size=%u\n", data_total);
    }
    dbg_sendf(fd, "heap base=0 size=%u used=%u\n",
              (unsigned)(vm->stack_top - vm->heap_base + 1),
              (unsigned)(vm->heap_ptr - vm->heap_base));
    dbg_sendf(fd, "stack base=%u size=%u used=%u\n",
              (unsigned)vm->ss,
              (unsigned)(vm->stack_top + 1),
              (unsigned)vm->sp);
    dbg_send(fd, "\n");   /* empty-line end marker */
    pthread_mutex_unlock(&c->dbg_mtx);
}

/* mem <vmid> <section> <offset> <length> — read memory as hex text (read-only). */
static void cmd_mem(sock_t fd, const char *arg)
{
    int id; char sec[32]; unsigned int offset, length;
    if (sscanf(arg, "%d %31s %u %u", &id, sec, &offset, &length) != 4) {
        dbg_send(fd, "error: usage: mem <vmid> <section> <offset> <length>\n");
        return;
    }
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    if (length == 0 || length > DBC_MAX_MEM) {
        dbg_sendf(fd, "error: length must be 1..%d\n", DBC_MAX_MEM);
        return;
    }
    DAVM *vm = &c->vm;
    pthread_mutex_lock(&c->dbg_mtx);
    dbg_park_for_read(c);   /* 保证读的是指令边界的一致快照 */
    uint16_t base, size;
    if (section_info(vm, sec, &base, &size) != 0) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: unknown section '%s'\n", sec);
        return;
    }
    if (offset >= size) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: offset %u out of range (section size %u)\n", offset, (unsigned)size);
        return;
    }
    if ((uint32_t)offset + length > size) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: offset+length out of range (section size %u)\n", (unsigned)size);
        return;
    }
    /* Read memory (hex text). Never mutates VM state. Program-space sections
     * come from the code image, data-space ones from vm->mem. */
    dbg_sendf(fd, "OK %u\n", length);
    static char hexbuf[DBC_MAX_MEM * 2 + 1];
    const int in_prog = section_in_prog_space(sec);
    for (uint32_t i = 0; i < length; i++) {
        const uint32_t a = (uint32_t)base + offset + i;
        /* Program-space sections live in the program image (Flash on the AVR,
         * vm->prog on a host), data-space ones in vm->mem. Reading vm->mem for
         * both returned the data segment as "code" and the program as "data". */
        uint8_t b = in_prog ? davm_prog_read8(vm, (uint16_t)a) : vm->mem[a];
        hexbuf[i * 2]     = "0123456789abcdef"[b >> 4];
        hexbuf[i * 2 + 1] = "0123456789abcdef"[b & 15];
    }
    hexbuf[length * 2] = '\0';
    dbg_sendf(fd, "%s\n", hexbuf);
    pthread_mutex_unlock(&c->dbg_mtx);
}

/* wm <vmid> <section> <offset> <hex> — write bytes into a DATA-space section
 * (data/heap/stack). Program space (code/rodata/interrupt) is the loaded image
 * and stays read-only: a debugger must not silently rewrite the guest's code.
 * Lets a client drive 8-bit storage (BYTE/CHAR) without a guest program. */
static void cmd_wmem(sock_t fd, const char *arg)
{
    int id; char sec[32]; unsigned int offset; char hex[DBC_MAX_WRITE * 2 + 1];
    if (sscanf(arg, "%d %31s %u %256s", &id, sec, &offset, hex) != 4) {
        dbg_send(fd, "error: usage: wm <vmid> <section> <offset> <hex>\n");
        return;
    }
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    if (section_in_prog_space(sec)) {
        dbg_sendf(fd, "error: section '%s' is program space (read-only)\n", sec);
        return;
    }
    const size_t nhex = strlen(hex);
    if (nhex == 0 || (nhex % 2) != 0) {
        dbg_send(fd, "error: hex must be an even number of digits\n");
        return;
    }
    const unsigned int len = (unsigned int)(nhex / 2);
    if (len > DBC_MAX_WRITE) {
        dbg_sendf(fd, "error: at most %d bytes per write\n", DBC_MAX_WRITE);
        return;
    }
    /* Validate every digit BEFORE touching memory: a half-applied write would
     * leave the guest in a state neither side can explain. */
    for (size_t i = 0; i < nhex; i++) {
        if (!isxdigit((unsigned char)hex[i])) {
            dbg_send(fd, "error: hex contains a non-hex digit\n");
            return;
        }
    }
    DAVM *vm = &c->vm;
    pthread_mutex_lock(&c->dbg_mtx);
    dbg_park_for_read(c);
    uint16_t base, size;
    if (section_info(vm, sec, &base, &size) != 0) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: unknown section '%s'\n", sec);
        return;
    }
    if (offset >= size || (uint32_t)offset + len > size) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: offset+length out of range (section size %u)\n", (unsigned)size);
        return;
    }
    for (unsigned int i = 0; i < len; i++) {
        const char pair[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
        vm->mem[(uint32_t)base + offset + i] = (uint8_t)strtoul(pair, NULL, 16);
    }
    /* vm.mem is the LIVE memory only where the backend runs the VM in this
     * process (cpu). A backend that executes elsewhere (intel_gpu: the device
     * slot) pushes this write before its next launch - without that flag the
     * write would be read back away and the debugger would have lied. */
    c->dbg_mem_dirty = 1;
    dbg_sendf(fd, "OK %u\n", len);
    pthread_mutex_unlock(&c->dbg_mtx);
}

/* start <bin_name> <count> <debug(0|1)> <size> [<base_dir>]  then <size> bytes
 * of raw bin. Transfers the bin over the existing TCP connection and asks the
 * DAVM process (via vm_mgr_start) to load it and launch `count` VMs. Returns
 * the new VM ids.
 *
 * <base_dir> is the rest of the line (so a path with spaces survives) and is
 * where a guest's RELATIVE LOAD path (msg 12) resolves from then on: a control
 * VM loads its tile bins by name, and it must look next to the bin the operator
 * uploaded, not in the node's own working directory. Omitted/empty means the
 * node's cwd, which is also what the command line does. */
static void cmd_start(sock_t fd, const char *arg)
{
    char name[512];
    char base_dir[512];
    int count, debug, size;
    if (sscanf(arg, "%511s %d %d %d", name, &count, &debug, &size) != 4) {
        dbg_send(fd, "error: usage: start <bin_name> <count> <debug(0|1)> <size> [<base_dir>]\n");
        return;
    }

    /* Everything after the fourth token is the directory, verbatim. */
    base_dir[0] = '\0';
    {
        const char *p = arg;
        for (int tok = 0; tok < 4 && *p; tok++) {
            while (*p == ' ' || *p == '\t') p++;
            while (*p && *p != ' ' && *p != '\t') p++;
        }
        while (*p == ' ' || *p == '\t') p++;
        size_t dlen = strlen(p);
        while (dlen != 0 && (p[dlen - 1] == '\n' || p[dlen - 1] == '\r')) dlen--;
        if (dlen >= sizeof base_dir) dlen = sizeof base_dir - 1;
        memcpy(base_dir, p, dlen);
        base_dir[dlen] = '\0';
    }

    if (count < 1 || count > DAVM_MAX_VMS) {
        dbg_send(fd, "error: invalid count\n");
        return;
    }
    if (size < 0 || size > DAVM_BIN_MAX) {
        dbg_send(fd, "error: invalid bin size\n");
        return;
    }

    dbg_send(fd, "OK\n");   /* ready to receive raw bin bytes */

    uint8_t *bin = (uint8_t *)malloc((size_t)size ? (size_t)size : 1);
    if (!bin) { dbg_send(fd, "error: out of memory for the image\n"); return; }
    if (dbg_read_bytes(fd, bin, size) != size) {
        free(bin);
        dbg_send(fd, "error: bin transfer truncated\n");
        return;
    }

    cluster_set_load_dir(base_dir);

    int ids[DAVM_MAX_VMS];
    if (vm_mgr_start(name, bin, (size_t)size, count, debug, ids) != 0) {
        free(bin);
        dbg_send(fd, "error: failed to start VMs (capacity full or load error)\n");
        return;
    }
    free(bin);   /* the cluster keeps its own copy of the image */

    char resp[2048];
    int off = snprintf(resp, sizeof(resp), "started %s count=%d ids=", name, count);
    for (int i = 0; i < count; i++)
        off += snprintf(resp + off, sizeof(resp) - off, "%s%d", i ? "," : "", ids[i]);
    snprintf(resp + off, sizeof(resp) - off, "\n");
    dbg_send(fd, resp);
}

/* Build a consistent snapshot image of a VM. The caller must hold dbg_mtx and
 * have parked the VM first (dbg_park_for_read). Returns -1 when the original
 * program image is not retained (nothing to reload on the receiving node). */
static int snapshot_image(VMCtx *c, MigImage *img)
{
    if (!c->bin) return -1;
    DAVM *vm = &c->vm;
    memset(img, 0, sizeof(*img));
    for (int i = 0; i < DAVM_REG_COUNT; i++) img->reg[i] = vm->reg[i];
    img->fa = vm->fa;
    img->pc = vm->pc;
    img->sp = vm->sp;
    img->ss = vm->ss;
    img->flags = vm->flags;
    img->heap_ptr = vm->heap_ptr;
    img->mem_size = vm->mem_size;
    img->code_len = vm->code_len;
    img->rodata_len = vm->rodata_len;
    img->data_len = vm->data_len;
    img->interrupt_len = vm->interrupt_len;
    img->heap_base = vm->heap_base;
    img->msg_id = vm->msg_id;
    /* The handler frame itself is already part of the memory image, so this
     * 32-byte window is for inspection/debugging only: clamp a longer message
     * (possible on x86linux, whose local limit is larger for UDP) instead of
     * growing the wire format. */
    img->msg_len = vm->msg_len > MIG_MSG_BYTES ? MIG_MSG_BYTES : vm->msg_len;
    memcpy(img->msg_data, vm->msg_data, sizeof(img->msg_data));
    img->interrupt_base = vm->interrupt_base;
    snprintf(img->bin_name, sizeof(img->bin_name), "%s", c->bin_name);
    img->instance = c->instance;
    img->dbg_n_breaks = c->dbg_n_breaks;
    memcpy(img->dbg_breaks, c->dbg_breaks, sizeof(img->dbg_breaks));
    return 0;
}

/* migrate_out <vmid> <file> — 一致性快照迁出。先 park 到指令边界，保存恢复 VM 所需
 * 的全部状态（寄存器/PC/SP/flags/内存/heap/消息/段布局 + 原始 bin），迁出后 VM 保持
 * 暂停（不 resume）。 */
/* Stop a VM so its image can be copied. A parked or finished VM is already still.
 *
 * A RUNNING VM that was not started for a debugger cannot be stopped by `pause`
 * (davm_debug_check returns early without dbg_enabled), so the host asks the guest
 * itself: YIELD (msg 6) -> the runtime acknowledges (msg 7) and waits in an IDLE
 * loop until RESUME (msg 8). That is what makes a live, non-debug guest
 * snapshottable on either backend.
 *
 * Must be called WITHOUT dbg_mtx held: the guest has to keep executing to answer.
 * Returns 2 when the guest was parked with YIELD (its image must carry that),
 * 1 when the VM was already still, 0 when it could not be stopped (already
 * reported to the client). */
static int stop_for_snapshot(VMCtx *c, sock_t fd)
{
    if (c->dbg_halted || c->dbg_paused)
        return 1;                    /* already still */
    if (c->dbg_enabled)
        return 1;                    /* the caller's dbg_park_for_read handles it */

    if (cluster_yield_vm((uint16_t)c->vm_id, 2000) != 0) {
        dbg_sendf(fd, "error: VM %d is running and did not yield (the guest has no "
                      "YIELD handler; start it for a debugger to park it)\n",
                  c->vm_id);
        return 0;
    }

    /* The guest sits in its yield loop. A backend that re-submits VMs on its own
     * (GPU) must be told to stop; a CPU VM is blocked inside davm_idle() and stays
     * there until RESUME. */
    if (!(vm_exec_caps() & VM_EXEC_CAP_IDLE_PARK)) {
        pthread_mutex_lock(&c->dbg_mtx);
        c->dbg_paused = 1;
        dbg_state_sync(c);
        pthread_cond_signal(&c->dbg_cond);
        pthread_mutex_unlock(&c->dbg_mtx);
    }
    return 2;
}

static void cmd_migrate_out(sock_t fd, const char *arg, int cid)
{
    int id; char file[512];
    if (sscanf(arg, "%d %511s", &id, file) != 2) {
        dbg_send(fd, "error: usage: migrate_out <vmid> <file>\n");
        return;
    }
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    if (!dbg_claim(c, cid, fd)) return;   /* a VM under another debugger stays put */
    /* Only a migratable point may be snapshotted: the guest said this region is
     * not safe to stop in (it may be waiting for a host answer). */
    if (!c->vm.migratable) {
        dbg_sendf(fd, "error: VM %d is not migratable here (guest SET_NON_MIGRATABLE)\n", id);
        return;
    }
    /* A UDP listen socket belongs to THIS host; the migration image has no way
     * to carry it and the destination must not pretend it did. Refuse, and say
     * how to release it. */
    {
        char why[256];
        if (vm_res_migration_error((uint16_t)id, why, sizeof why)) {
            dbg_sendf(fd, "error: %s\n", why);
            return;
        }
    }
    /* Remember the state the user is migrating FROM, before the snapshot stop:
     * the destination must restore it (paused stays paused, running runs again,
     * halted stays halted). */
    pthread_mutex_lock(&c->dbg_mtx);
    const int run_state = c->dbg_halted ? MIG_RUN_HALTED
                        : c->dbg_paused ? MIG_RUN_PAUSED : MIG_RUN_RUNNING;
    pthread_mutex_unlock(&c->dbg_mtx);
    const int stopped = stop_for_snapshot(c, fd);
    if (!stopped) return;

    pthread_mutex_lock(&c->dbg_mtx);
    dbg_park_for_read(c);   /* park at an instruction boundary: consistent snapshot */

    MigImage img;
    if (snapshot_image(c, &img) != 0) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_send(fd, "error: no program image retained for this VM\n");
        return;
    }
    img.yielded = (stopped == 2) ? 1 : 0;
    img.run_state = (uint16_t)run_state;
    DAVM *vm = &c->vm;
    int rc = mig_save(file, &img, c->bin, c->bin_size, vm->mem);

    /* 迁出后保持暂停：不解锁 resume（dbg_paused 仍为 1） */
    pthread_mutex_unlock(&c->dbg_mtx);

    if (rc != 0)
        dbg_sendf(fd, "error: migrate_out failed\n");
    else
        dbg_sendf(fd, "migrated out VM %d to %s (pc=0x%04llx sp=0x%04llx mem=%u bytes)\n",
                  id, file, img.pc, img.sp, img.mem_size);
}

/* migrate_in <file> — 从迁移文件恢复一个 VM，分配新 VM ID。 */
static void cmd_migrate_in(sock_t fd, const char *arg)
{
    char file[512];
    if (sscanf(arg, "%511s", file) != 1) {
        dbg_send(fd, "error: usage: migrate_in <file>\n");
        return;
    }
    int id = -1;
    if (vm_mgr_migrate_in(file, &id) != 0) {
        dbg_send(fd, "error: migrate_in failed (corrupt file / capacity full)\n");
        return;
    }
    dbg_sendf(fd, "migrated in as VM %d\n", id);
}

/* ---------- streaming migration + VM deletion (cluster control plane) ----------
 *
 * The file commands above only work when both nodes share a filesystem. The
 * streaming pair moves the SAME image over the control connection as raw bytes,
 * so a manager can relocate a VM between nodes on different machines:
 *
 *   -> migrate_out_raw <vm_id>
 *   <- MIGRATE-OUT <vm_id> <total_bytes>\n + exactly <total_bytes> raw image bytes
 *      (the source VM stays parked afterwards, exactly like migrate_out)
 *
 *   -> migrate_in_raw <total_bytes>\n + exactly <total_bytes> raw image bytes
 *   <- MIGRATE-IN <new_vm_id>\n
 *
 * No encoding is involved: the image is length-prefixed raw binary. A move is
 * completed by `remove <vm_id>` on the source node.
 */

static int dbg_write_all(sock_t fd, const uint8_t *buf, size_t n)
{
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = sock_write(fd, buf + sent, n - sent);
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void cmd_migrate_out_raw(sock_t fd, const char *arg, int cid)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    if (!dbg_claim(c, cid, fd)) return;   /* a VM under another debugger stays put */
    /* Only a migratable point may be snapshotted: the guest said this region is
     * not safe to stop in (it may be waiting for a host answer). */
    if (!c->vm.migratable) {
        dbg_sendf(fd, "error: VM %d is not migratable here (guest SET_NON_MIGRATABLE)\n", id);
        return;
    }
    /* A UDP listen socket belongs to THIS host; the migration image has no way
     * to carry it and the destination must not pretend it did. Refuse, and say
     * how to release it. */
    {
        char why[256];
        if (vm_res_migration_error((uint16_t)id, why, sizeof why)) {
            dbg_sendf(fd, "error: %s\n", why);
            return;
        }
    }
    pthread_mutex_lock(&c->dbg_mtx);
    const int run_state = c->dbg_halted ? MIG_RUN_HALTED
                        : c->dbg_paused ? MIG_RUN_PAUSED : MIG_RUN_RUNNING;
    pthread_mutex_unlock(&c->dbg_mtx);
    const int stopped = stop_for_snapshot(c, fd);
    if (!stopped) return;

    pthread_mutex_lock(&c->dbg_mtx);
    dbg_park_for_read(c);

    MigImage img;
    if (snapshot_image(c, &img) != 0) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_send(fd, "error: no program image retained for this VM\n");
        return;
    }
    img.yielded = (stopped == 2) ? 1 : 0;
    img.run_state = (uint16_t)run_state;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = mig_save_mem(&buf, &len, &img, c->bin, c->bin_size, c->vm.mem);
    /* stays parked after the export (no resume) */
    pthread_mutex_unlock(&c->dbg_mtx);

    if (rc != 0 || !buf) { free(buf); dbg_send(fd, "error: migrate_out_raw failed\n"); return; }
    dbg_sendf(fd, "MIGRATE-OUT %d %zu\n", id, len);
    if (dbg_write_all(fd, buf, len) != 0)
        fprintf(stderr, "[debug] migrate_out_raw: short write for VM %d\n", id);
    free(buf);
}

static void cmd_migrate_in_raw(sock_t fd, const char *arg)
{
    long long total = atoll(arg);
    if (total <= 0 || (size_t)total > MIG_MAX_IMAGE) {
        dbg_send(fd, "error: usage: migrate_in_raw <total_bytes>\n");
        return;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)total);
    if (!buf) { dbg_send(fd, "error: out of memory\n"); return; }
    if (dbg_read_bytes(fd, buf, (int)total) < 0) {
        free(buf);
        dbg_send(fd, "error: migrate_in_raw payload truncated\n");
        return;
    }
    int id = -1;
    if (vm_mgr_migrate_in_mem(buf, (size_t)total, &id) != 0) {
        free(buf);
        dbg_send(fd, "error: migrate_in failed (corrupt image / capacity full)\n");
        return;
    }
    free(buf);
    dbg_sendf(fd, "MIGRATE-IN %d\n", id);
}

/* `out` - hand this client whatever the VM output stream produced since its last
 * `out`. Framed like migrate_out_raw (header line + exactly <n> raw bytes) so the
 * receiver never line-splits VM text: PRINT output is a byte stream, not lines.
 * This is what lets the cluster manager fill its VM output pane for a node it did
 * not launch itself (a remote node, or one started by hand). */
#define OUT_CHUNK_BYTES 16384
static void cmd_out(sock_t fd, size_t *cursor)
{
    char buf[OUT_CHUNK_BYTES];
    const size_t n = host_output_take(cursor, buf, sizeof buf);
    dbg_sendf(fd, "OUT %zu\n", n);
    if (n != 0 && dbg_write_all(fd, (const uint8_t *)buf, n) != 0)
        fprintf(stderr, "[debug] out: short write (%zu bytes)\n", n);
}

/* caps — what this node is and what it can do. Backend-neutral: it reports the
 * execution backend name and its capabilities, so a client can label a node
 * (cpu / intel_gpu) and grey out what that backend cannot do. Additive command:
 * clients that never send it are unaffected. */
static void cmd_caps(sock_t fd)
{
    const unsigned c = vm_exec_caps();
    dbg_sendf(fd, "server %s step=%d break=%d park=%d max_vm=%d vms=%d "
                  "alloc=%d free=%d idlepark=%d\n",
              vm_exec_name(),
              (c & VM_EXEC_CAP_STEP) ? 1 : 0,
              (c & VM_EXEC_CAP_BREAK) ? 1 : 0,
              (c & VM_EXEC_CAP_PARK) ? 1 : 0,
              g_max_vm, vm_mgr_count(),
              (c & VM_EXEC_CAP_ALLOC) ? 1 : 0,
              (c & VM_EXEC_CAP_FREE) ? 1 : 0,
              (c & VM_EXEC_CAP_IDLE_PARK) ? 1 : 0);
    dbg_send(fd, "\n");
}

/* release <vm_id> — hand the VM back WITHOUT unparking it.
 *
 * Disconnecting/'q' lets a VM run on (its debugger is gone for good), but a
 * hand-off is different: the cluster manager wants to migrate the VM exactly as
 * the debugger left it, so this drops ownership and keeps the park. */
static void cmd_release(sock_t fd, const char *arg, int cid)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    pthread_mutex_lock(&c->dbg_mtx);
    if (c->dbg_owner != 0 && c->dbg_owner != cid) {
        const int holder = c->dbg_owner;
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_sendf(fd, "error: vm %d is controlled by another debug client (#%d)\n", c->vm_id, holder);
        return;
    }
    c->dbg_owner = 0;          /* dbg_paused stays as it is: the VM stays frozen */
    pthread_mutex_unlock(&c->dbg_mtx);
    dbg_sendf(fd, "RELEASED %d\n", id);
}

/* remove <vm_id> — stop and delete a VM (used to finish a move). */
static void cmd_remove(sock_t fd, const char *arg, int cid)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    if (!dbg_claim(c, cid, fd)) return;   /* never delete a VM somebody is debugging */
    {
        const int rc = vm_mgr_remove(id);
        if (rc == -6) {
            dbg_sendf(fd, "error: VM %d still has a thread inside a host call; its memory "
                          "cannot be freed - stop the node to reclaim it\n", id);
            return;
        }
        if (rc != 0) { dbg_send(fd, "error: remove failed\n"); return; }
    }
    dbg_sendf(fd, "REMOVED %d\n", id);
}

/* binfo <vm_id> — 显示 VM 的 NAME 与 BIN_UUID。直接从 BIN 原始字节按固定偏移读
 * （BIN_UUID@DAVM_BIN_UUID_OFF，NAME@DAVM_BIN_NAME_OFF，长度@DAVM_BIN_NAME_LEN_OFF），
 * 不引入额外 VM 状态。只读，加 dbg_mtx 遵循既有调试同步机制。 */
static void cmd_binfo(sock_t fd, const char *arg)
{
    int id = atoi(arg);
    VMCtx *c = dbg_get_vm(id);
    if (!c) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); return; }
    pthread_mutex_lock(&c->dbg_mtx);
    if (!c->bin) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_send(fd, "error: no BIN image retained for this VM\n");
        return;
    }
    uint8_t name_len = c->bin[DAVM_BIN_NAME_LEN_OFF];
    if (c->bin_size < (size_t)DAVM_BIN_NAME_OFF + name_len) {
        pthread_mutex_unlock(&c->dbg_mtx);
        dbg_send(fd, "error: BIN image truncated\n");
        return;
    }
    dbg_sendf(fd, "%d: name=", c->vm_id);
    for (uint8_t i = 0; i < name_len; i++) {
        uint8_t b = c->bin[DAVM_BIN_NAME_OFF + i];
        dbg_sendf(fd, "%c", (b >= 0x20 && b <= 0x7e) ? b : '.');
    }
    dbg_sendf(fd, " uuid=");
    for (int i = 0; i < DAVM_BIN_UUID_LEN; i++)
        dbg_sendf(fd, "%02x", c->bin[DAVM_BIN_UUID_OFF + i]);
    dbg_send(fd, "\n");
    pthread_mutex_unlock(&c->dbg_mtx);
}

static void cmd_help(sock_t fd)
{
    dbg_send(fd,
        "commands (instruction-level, dasic-dbg semantics):\n"
        "  vms [<offset> <limit>]  list VMs (all, or one page after a total header)\n"
        "  caps             this node's backend + capabilities\n"
        "  vm <vm_id>       query one VM by id\n"
        "  binfo <vm_id>    show VM name + BIN_UUID (32-hex)\n"
        "  select <vm_id>   choose VM by id (host=1, user VMs start at 256)\n"
        "  regs             dump PC/SP/A/B/C/D/FLAGS\n"
        "  stack            dump stack\n"
        "  sa               single-step ONE DAVM instruction\n"
        "  b <pc>           set breakpoint (hex or decimal PC)\n"
        "  b                list breakpoints\n"
        "  bdel <pc>        delete breakpoint at PC\n"
        "  bclear           delete ALL breakpoints\n"
        "  c                continue to breakpoint or halt\n"
        "  pause            park the VM at its next boundary\n"
        "  resume           unpark and run at once (does not wait for a stop)\n"
        "  halt             stop executing, keep the VM (halted) until remove\n"
        "  sections <vm_id> list memory sections (code/rodata/data/heap/stack)\n"
        "  mem <vm_id> <section> <offset> <length>   read memory as hex text\n"
        "  wm  <vm_id> <section> <offset> <hex>      write bytes (data/heap/stack only)\n"
        "  start <name> <count> <debug(0|1)> <size> [<base_dir>]  (then <size> bin bytes) launch VMs\n"
        "  migrate_out <vm_id> <file>   snapshot a VM to a migration image\n"
        "  migrate_in <file>            restore a VM from a migration image\n"
        "  migrate_out_raw <vm_id>      stream a raw snapshot (control plane)\n"
        "  migrate_in_raw <bytes>       restore a VM from a raw streamed snapshot\n"
        "  out                          VM output (PRINT/PIXEL) since your last 'out'\n"
        "  remove <vm_id>               stop and delete a VM\n"
        "  restart <vm_id>              run a halted VM again from its image\n"
        "  release <vm_id>              hand the VM back but keep it paused\n"
        "  q                detach (VMs keep running)\n"
        "\n"
        "Several clients may connect at once. A VM is driven by the client that\n"
        "first used its debug state; another client gets an error instead of\n"
        "interleaving with that session.\n");
}

/* Serve one client connection until it detaches. Runs on its own thread, so an
 * IDE debugging a VM and the cluster manager doing control traffic on the same
 * node no longer have to wait for each other. */
static void dbg_client(sock_t fd, int cid, size_t *out_cursor)
{
    VMCtx *ctx = NULL;   /* selected VM (default: none) */
    char line[DBC_MAX_CMD];
    dbg_send(fd, "DAVM debugger. 'select <vm_id>' to choose a VM; 'q' to detach.\n");

    for (;;) {
        int n = dbg_readline(fd, line, sizeof(line));
        if (n == -1) break;                    /* EOF / disconnect */
        if (n == -2) { dbg_send(fd, "error: command too long\n"); continue; }

        char *cmd = line;
        while (*cmd && isspace((unsigned char)*cmd)) cmd++;
        char *e = cmd + strlen(cmd);
        while (e > cmd && isspace((unsigned char)e[-1])) e--;
        *e = '\0';
        if (*cmd == '\0') continue;

        /* split command + argument */
        char *sp = cmd;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        char *arg = sp;
        if (*arg) { *arg = '\0'; arg++; while (*arg && isspace((unsigned char)*arg)) arg++; }

        /* VM-state commands need exclusive access to their VM: another client
         * may be debugging a different (or the same) VM on this node. */
        if (ctx && cmd_needs_vm(cmd) && !dbg_claim(ctx, cid, fd))
            continue;

        /* A backend that cannot stop at an instruction boundary must say so
         * instead of pretending. The GPU backend runs whole kernels, so it
         * reports no step/breakpoint capability (see vm_exec.h). */
        if (strcasecmp(cmd, "sa") == 0 && !(vm_exec_caps() & VM_EXEC_CAP_STEP)) {
            dbg_sendf(fd, "error: single-step is not supported by the %s backend\n", vm_exec_name());
            continue;
        }
        if ((strcasecmp(cmd, "bset") == 0 || strcasecmp(cmd, "bdel") == 0 ||
             strcasecmp(cmd, "bclear") == 0 || (strcasecmp(cmd, "b") == 0 && *arg)) &&
            !(vm_exec_caps() & VM_EXEC_CAP_BREAK)) {
            dbg_sendf(fd, "error: breakpoints are not supported by the %s backend\n", vm_exec_name());
            continue;
        }

        if (strcasecmp(cmd, "select") == 0) {
            int id = atoi(arg);
            ctx = dbg_get_vm(id);
            if (!ctx) { dbg_sendf(fd, "error: invalid vm id %d (host=1, user VMs from %d)\n", id, DAVM_VM_ID_FIRST_USER); ctx = NULL; }
            else dbg_sendf(fd, "selected VM %d (%s #%d)\n", ctx->vm_id, ctx->bin_name, ctx->instance);
        }
        else if (strcasecmp(cmd, "help") == 0) cmd_help(fd);
        else if (strcasecmp(cmd, "vms") == 0) cmd_vms(fd, arg);
        else if (strcasecmp(cmd, "caps") == 0) cmd_caps(fd);
        else if (strcasecmp(cmd, "vm") == 0) cmd_vm(fd, arg);
        else if (strcasecmp(cmd, "binfo") == 0) cmd_binfo(fd, arg);
        else if (strcasecmp(cmd, "sections") == 0) cmd_sections(fd, arg);
        else if (strcasecmp(cmd, "mem") == 0) cmd_mem(fd, arg);
        else if (strcasecmp(cmd, "wm") == 0) cmd_wmem(fd, arg);
        else if (strcasecmp(cmd, "start") == 0) {
            /* table mutations are serialized: ids/slots are allocated inside */
            pthread_mutex_lock(&g_table_mtx);
            cmd_start(fd, arg);
            pthread_mutex_unlock(&g_table_mtx);
        }
        else if (strcasecmp(cmd, "migrate_out") == 0) cmd_migrate_out(fd, arg, cid);
        else if (strcasecmp(cmd, "migrate_in") == 0) {
            pthread_mutex_lock(&g_table_mtx);
            cmd_migrate_in(fd, arg);
            pthread_mutex_unlock(&g_table_mtx);
        }
        else if (strcasecmp(cmd, "migrate_out_raw") == 0) cmd_migrate_out_raw(fd, arg, cid);
        else if (strcasecmp(cmd, "out") == 0) cmd_out(fd, out_cursor);
        else if (strcasecmp(cmd, "release") == 0) cmd_release(fd, arg, cid);
        else if (strcasecmp(cmd, "migrate_in_raw") == 0) {
            pthread_mutex_lock(&g_table_mtx);
            cmd_migrate_in_raw(fd, arg);
            pthread_mutex_unlock(&g_table_mtx);
        }
        else if (strcasecmp(cmd, "remove") == 0) {
            pthread_mutex_lock(&g_table_mtx);
            cmd_remove(fd, arg, cid);
            pthread_mutex_unlock(&g_table_mtx);
        }
        else if (strcasecmp(cmd, "q") == 0 || strcasecmp(cmd, "quit") == 0) {
            /* detach: hand every VM this client owns back, they keep running */
            dbg_release_all(cid);
            dbg_send(fd, "bye\n");
            break;
        }
        else if (!ctx) dbg_send(fd, "error: no VM selected (use 'select <vm_id>')\n");
        else if (strcasecmp(cmd, "regs") == 0) cmd_regs(fd, ctx);
        else if (strcasecmp(cmd, "stack") == 0) cmd_stack(fd, ctx);
        else if (strcasecmp(cmd, "sa") == 0) cmd_step(fd, ctx);
        else if (strcasecmp(cmd, "c") == 0 || strcasecmp(cmd, "continue") == 0) cmd_continue(fd, ctx);
        else if (strcasecmp(cmd, "pause") == 0) cmd_pause(fd, ctx);
        else if (strcasecmp(cmd, "resume") == 0) cmd_resume(fd, ctx);
        else if (strcasecmp(cmd, "halt") == 0) cmd_halt(fd, ctx);
        else if (strcasecmp(cmd, "restart") == 0) cmd_restart(fd, ctx);
        else if (strcasecmp(cmd, "b") == 0) {
            if (*arg) cmd_break(fd, ctx, arg);
            else cmd_breaks(fd, ctx);
        }
        else if (strcasecmp(cmd, "bdel") == 0) {
            if (*arg) cmd_break_del(fd, ctx, arg);
            else dbg_send(fd, "error: bdel <addr>\n");
        }
        else if (strcasecmp(cmd, "bclear") == 0) cmd_break_clear(fd, ctx);
        else if (strcasecmp(cmd, "bset") == 0) {
            if (*arg) cmd_break_set(fd, ctx, arg);
            else dbg_send(fd, "error: bset <addr> [<addr> ...]\n");
        }
        else dbg_send(fd, "error: unknown command (try 'help')\n");
    }
    /* client gone: hand back every VM it owned so none stays parked for good */
    dbg_release_all(cid);
}

static sock_t g_srv_fd = SOCK_INVALID;

/* One thread per client: an IDE debug session and the manager's control traffic
 * (vms / migrate / remove) can now run against the same node at the same time.
 * The threads stay out of each other's way through VM ownership (dbg_claim) and
 * the VM-table lock. */
typedef struct DbgClient {
    sock_t fd;
    int    cid;
    size_t out_pos;   /* how much VM output this client has already taken (`out`) */
} DbgClient;

static void *dbg_client_thread(void *arg)
{
    DbgClient *c = (DbgClient *)arg;
    dbg_client(c->fd, c->cid, &c->out_pos);
    sock_close(c->fd);
    free(c);
    return NULL;
}

/* accept loop: never terminates the VMs (they just keep running when a debugger
 * detaches). */
static void *debug_server_thread(void *arg)
{
    (void)arg;
    for (;;) {
        sock_t fd = accept(g_srv_fd, NULL, NULL);
        if (sock_is_invalid(fd)) break;   /* server socket closed on shutdown */
        DbgClient *c = (DbgClient *)malloc(sizeof *c);
        if (!c) { sock_close(fd); continue; }
        c->fd  = fd;
        c->cid = client_next_id();
        c->out_pos = 0;   /* each client reads the VM output stream from its start */
        pthread_t t;
        if (pthread_create(&t, NULL, dbg_client_thread, c) != 0) {
            sock_close(fd);
            free(c);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

/* ================= public entry ================= */

int debug_server_start(int port)
{
    if (port <= 0) return 0;
    if (sock_init() != 0) { perror("sock_init"); return -1; }

    g_srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_is_invalid(g_srv_fd)) { perror("debug socket"); return -1; }
    sock_set_reuseaddr(g_srv_fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(g_srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "error: debug port %d is already in use\n", port);
        sock_close(g_srv_fd);
        g_srv_fd = SOCK_INVALID;
        return -1;
    }
    if (listen(g_srv_fd, 16) < 0) {
        fprintf(stderr, "error: debug port %d listen failed\n", port);
        sock_close(g_srv_fd);
        g_srv_fd = SOCK_INVALID;
        return -1;
    }

    pthread_t t;
    if (pthread_create(&t, NULL, debug_server_thread, NULL) == 0) {
        pthread_detach(t);
        fprintf(stderr, "[debug] listening on 127.0.0.1:%d (host=1, user VM ids from %d, %d live)\n",
                port, DAVM_VM_ID_FIRST_USER, vm_mgr_count());
    } else {
        sock_close(g_srv_fd);
        g_srv_fd = SOCK_INVALID;
        return -1;
    }
    return 0;
}
