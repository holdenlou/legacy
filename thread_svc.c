/*
 * thread_svc.c - the FOREIGN thread service (imports 81..88) for the host
 * backends: a thread is a second execution context inside ONE VM, not another
 * VM. It shares the data window, the program image, the import table and the
 * message buffer; it owns only its registers, flags, pc and a stack slice
 * reserved at the top of that same window.
 *
 * Why slice stacks instead of allocating them: a guest computes stack addresses
 * from its sp and dereferences them through the data window, so a stack outside
 * vm->mem would be unreachable. The slices are therefore reserved once, at the
 * first spawn, and the heap's ceiling is lowered to keep it out of them
 * (davm.h: stack_floor). Fixed geometry is also what makes spawn O(1) and the
 * failure mode predictable: a spawn beyond THR_PER_VM returns 0, and the guest
 * knows the limit in advance through THREAD-LIMITS.
 *
 * The fast channel does NOT go through here: threads share memory, so a ring
 * buffer plus ATOMCAS costs a store and a locked instruction. THREAD-WAIT and
 * THREAD-WAKE exist only for the one thing memory cannot do - block without
 * burning a core. They are a futex on a guest word.
 */
#include "platform.h"
#include "davm.h"
#include "davm_imports.h"

#include <pthread.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#define THR_YIELD() SwitchToThread()
#define THR_SLEEP_MS(ms) Sleep((DWORD)(ms))
#else
#include <sched.h>
#include <time.h>
#define THR_YIELD() sched_yield()
#define THR_SLEEP_MS(ms) do { struct timespec _ts; \
    _ts.tv_sec = (ms) / 1000; _ts.tv_nsec = ((long)(ms) % 1000) * 1000000L; \
    nanosleep(&_ts, NULL); } while (0)
#endif

#define THR_MAX_VMS      64                                   /* VM slots served */
#define THR_PER_VM       4                                    /* threads per VM  */
#define THR_STACK_BYTES  ((davm_word_t)32 * 1024)             /* slice size      */
#define THR_WAIT_BUCKETS 64

typedef struct {
    DAVM        vm;          /* the thread's execution context (clone) */
    pthread_t   th;
    int         tid;         /* 1..THR_PER_VM, 0 = slot free */
    volatile int state;      /* 1 running, 2 finished */
    /* Set by the host to end the thread (thread_svc_stop_all). It is NOT
     * FLAG_HALT: a host call clears FLAG_HALT when it enters the guest, so a
     * stop that arrives before the thread has started would be wiped out. */
    volatile int stop;
    davm_word_t entry;
    davm_word_t arg;
    davm_word_t ret;
} ThrSlot;

typedef struct {
    DAVM      *owner;        /* NULL = slot free */
    int        reserved;     /* stacks carved out of this VM's window */
    int        live;
    /* The SHARED heap's lock: ALLOC/FREE from the VM's own context and from
     * every thread go through it (davm.h: heap_lock). Created with the stack
     * reservation, destroyed when the slot is reset. */
    pthread_mutex_t heap_mtx;
    ThrSlot    t[THR_PER_VM];
} ThrVm;

static ThrVm g_tv[THR_MAX_VMS];

static void thr_heap_lock(void *ctx)   { pthread_mutex_lock((pthread_mutex_t *)ctx); }
static void thr_heap_unlock(void *ctx) { pthread_mutex_unlock((pthread_mutex_t *)ctx); }

/* The calling thread's context. A shim runs on the thread it was called from,
 * so this is the only way to answer "which thread am I" without a table scan
 * per call - and THREAD-SELF/EXIT are exactly that question. */
static __thread DAVM *t_self;
static __thread int   t_tid;
static __thread ThrSlot *t_slot;   /* this thread's slot (NULL on the VM's own) */

/* ---- wait/wake: a futex on a guest word ---------------------------------- */

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
    int             waiters;
} WaitBucket;

static WaitBucket g_wb[THR_WAIT_BUCKETS];
static pthread_once_t g_wb_once = PTHREAD_ONCE_INIT;

static void wb_init(void)
{
    for (int i = 0; i < THR_WAIT_BUCKETS; i++) {
        pthread_mutex_init(&g_wb[i].mtx, NULL);
        pthread_cond_init(&g_wb[i].cond, NULL);
        g_wb[i].waiters = 0;
    }
}

static int wb_of(davm_word_t addr) { return (int)((addr >> 3) & (THR_WAIT_BUCKETS - 1)); }

/* Release every sleeper so a stopping thread can re-check its flags: a thread
 * parked in THREAD-WAIT is inside a host call and sees nothing else. */
static void wb_wake_all(void)
{
    pthread_once(&g_wb_once, wb_init);
    for (int i = 0; i < THR_WAIT_BUCKETS; i++) {
        pthread_mutex_lock(&g_wb[i].mtx);
        if (g_wb[i].waiters) pthread_cond_broadcast(&g_wb[i].cond);
        pthread_mutex_unlock(&g_wb[i].mtx);
    }
}

/* ---- table helpers ------------------------------------------------------- */

static ThrVm *tv_find(DAVM *owner, int create)
{
    for (int i = 0; i < THR_MAX_VMS; i++)
        if (g_tv[i].owner == owner) return &g_tv[i];
    if (!create) return NULL;
    for (int i = 0; i < THR_MAX_VMS; i++)
        if (!g_tv[i].owner) {
            memset(&g_tv[i], 0, sizeof g_tv[i]);
            g_tv[i].owner = owner;
            return &g_tv[i];
        }
    return NULL;
}

/* The slot a thread context belongs to (NULL for a VM's own context). */
static ThrSlot *slot_of(DAVM *vm)
{
    if (!vm || !vm->thread_owner) return NULL;
    ThrVm *v = tv_find(vm->thread_owner, 0);
    if (!v) return NULL;
    for (int i = 0; i < THR_PER_VM; i++)
        if (v->t[i].tid && &v->t[i].vm == vm) return &v->t[i];
    return NULL;
}

static void *thr_worker(void *arg)
{
    ThrSlot *s = (ThrSlot *)arg;
    t_self = &s->vm;
    t_tid  = s->tid;
    t_slot = s;
    davm_word_t r = 0;
    /* A thread is entered through the same path a host callback uses: the
     * frame a CALL builds, the context atomic (no pause, no migration, no
     * interrupt), and a sentinel return address ends it. THREAD-EXIT is that
     * path with FLAG_HALT set, so an exit from any depth is O(1). */
    /* The cancel word covers the stop that arrives while the guest runs; the
     * check before it covers the one that arrived before this thread started
     * (a host call clears FLAG_HALT on entry, so FLAG_HALT cannot carry it). */
    if (!s->stop)
        (void)davm_call_addr_cancelable(&s->vm, s->entry, &s->arg, 1, &r,
                                        INT64_MAX, &s->stop);
    s->ret = r;
    s->state = 2;
    return NULL;
}

/* ---- imports ------------------------------------------------------------- */

static davm_word_t imp_spawn(DAVM *vm, const davm_word_t *args)
{
    DAVM *owner = vm->thread_owner ? vm->thread_owner : vm;
    ThrVm *v = tv_find(owner, 1);
    if (!v) return 0;

    if (!v->reserved) {
        /* Reserve [main stack][t0][t1][t2][t3] at the top of the window, the
         * main stack first. A main stack already deeper than its slice cannot
         * be re-homed (every live frame holds an address derived from the old
         * sp), so that is a refusal, not a silent overlap. */
        if (owner->sp > THR_STACK_BYTES) {
            davm_error("[thread] SPAWN refused: the main stack already uses %llu bytes "
                       "(limit %llu)\n",
                       (unsigned long long)owner->sp, (unsigned long long)THR_STACK_BYTES);
            return 0;
        }
        davm_word_t need = THR_STACK_BYTES * (davm_word_t)(THR_PER_VM + 1);
        if (owner->mem_size < need + owner->heap_ptr) {
            davm_error("[thread] SPAWN refused: %llu bytes of window cannot hold "
                       "%llu thread stacks + the image\n",
                       (unsigned long long)owner->mem_size, (unsigned long long)need);
            return 0;
        }
        owner->stack_top  = THR_STACK_BYTES;
        owner->stack_floor = owner->mem_size - need;
        v->reserved = 1;
        /* From here on the heap is reachable from two contexts: install the
         * lock the interpreter and the native backend take around ALLOC/FREE.
         * Done BEFORE the first thread exists, so no allocation can slip past
         * it, and removed again in thread_svc_reset() when nothing is live. */
        pthread_mutex_init(&v->heap_mtx, NULL);
        owner->heap_lock     = thr_heap_lock;
        owner->heap_unlock   = thr_heap_unlock;
        owner->heap_lock_ctx = &v->heap_mtx;
    }

    int k = -1;
    for (int i = 0; i < THR_PER_VM; i++)
        if (!v->t[i].tid) { k = i; break; }
    if (k < 0) return 0;                       /* limit: predictable refusal */

    ThrSlot *s = &v->t[k];
    const davm_word_t hi = owner->mem_size - THR_STACK_BYTES * (davm_word_t)(k + 1);
    const davm_word_t lo = hi - THR_STACK_BYTES;
    if (vm_clone_thread(&s->vm, owner, hi, lo) != 0) return 0;

    s->entry = args[0];
    s->arg   = args[1];
    s->ret   = 0;
    s->stop  = 0;
    s->state = 1;
    s->tid   = k + 1;
    if (pthread_create(&s->th, NULL, thr_worker, s) != 0) {
        s->tid = 0;
        return 0;
    }
    v->live++;
    return (davm_word_t)s->tid;
}

static davm_word_t imp_join(DAVM *vm, const davm_word_t *args)
{
    DAVM *owner = vm->thread_owner ? vm->thread_owner : vm;
    ThrVm *v = tv_find(owner, 0);
    const int tid = (int)args[0];
    if (!v || tid < 1 || tid > THR_PER_VM) return (davm_word_t)-1;
    ThrSlot *s = &v->t[tid - 1];
    if (!s->tid || &s->vm == vm) return (davm_word_t)-2;   /* free slot / self */
    pthread_join(s->th, NULL);
    davm_word_t r = s->ret;
    s->tid = 0;
    s->state = 0;
    if (v->live > 0) v->live--;
    return r;
}

static davm_word_t imp_exit(DAVM *vm, const davm_word_t *args)
{
    /* The result of the thread is its A, exactly like a RETURN value; setting
     * FLAG_HALT makes the very next vm_step report "halted" and davm_call_addr
     * returns right there, from any depth. */
    vm->reg[REG_A] = args[0];
    vm->flags |= FLAG_HALT;
    return 0;
}

static davm_word_t imp_self(DAVM *vm, const davm_word_t *args)
{
    (void)args;
    if (vm->thread_owner) return (davm_word_t)t_tid;
    return 0;
}

static davm_word_t imp_yield(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    THR_YIELD();
    return 0;
}

static davm_word_t imp_limits(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    return ((davm_word_t)THR_PER_VM << 32) | THR_STACK_BYTES;
}

static int word_ok(const DAVM *vm, davm_word_t addr)
{
    return addr <= vm->mem_size && (addr & (DAVM_WORD_BYTES - 1)) == 0 &&
           vm->mem_size - addr >= DAVM_WORD_BYTES;
}

static davm_word_t imp_wait(DAVM *vm, const davm_word_t *args)
{
    /* FUTEX semantics: block while the word still holds EXPECTED. The word is
     * re-read under the bucket lock the waker takes, so a wake that arrives
     * between the guest's check and this call is not lost - it just finds the
     * word already changed and returns at once. */
    pthread_once(&g_wb_once, wb_init);
    const davm_word_t addr = args[0];
    if (!word_ok(vm, addr)) return (davm_word_t)-1;
    WaitBucket *b = &g_wb[wb_of(addr)];
    volatile davm_word_t *w = (volatile davm_word_t *)(void *)(vm->mem + addr);
    pthread_mutex_lock(&b->mtx);
    b->waiters++;
    /* A stop breaks the wait even though the word did not change: the host
     * broadcasts every bucket (thread_svc_stop_all) and sets this thread's stop
     * word, and a thread must not sit here while the VM is being torn down. The
     * word is re-read under the bucket lock, as for a normal wake. */
    while (*w == args[1] && !(t_slot && t_slot->stop))
        pthread_cond_wait(&b->cond, &b->mtx);
    b->waiters--;
    pthread_mutex_unlock(&b->mtx);
    return 0;
}

static davm_word_t imp_wake(DAVM *vm, const davm_word_t *args)
{
    pthread_once(&g_wb_once, wb_init);
    const davm_word_t addr = args[0];
    if (!word_ok(vm, addr)) return (davm_word_t)-1;
    WaitBucket *b = &g_wb[wb_of(addr)];
    pthread_mutex_lock(&b->mtx);
    const int n = b->waiters;
    if (n) pthread_cond_broadcast(&b->cond);
    pthread_mutex_unlock(&b->mtx);
    return (davm_word_t)n;
}

/* Called by platform_install_imports() before the table is handed to the VM.
 * A platform that does not call this leaves 81..88 NULL, and a guest's
 * FCALLR traps with "not implemented on this node" - the capability test. */
void thread_svc_install(void)
{
    platform_import_set(DAVM_IMP_THREAD_SPAWN,  "THREAD-SPAWN",  2, imp_spawn);
    platform_import_set(DAVM_IMP_THREAD_JOIN,   "THREAD-JOIN",   1, imp_join);
    platform_import_set(DAVM_IMP_THREAD_EXIT,   "THREAD-EXIT",   1, imp_exit);
    platform_import_set(DAVM_IMP_THREAD_SELF,   "THREAD-SELF",   0, imp_self);
    platform_import_set(DAVM_IMP_THREAD_YIELD,  "THREAD-YIELD",  0, imp_yield);
    platform_import_set(DAVM_IMP_THREAD_LIMITS, "THREAD-LIMITS", 0, imp_limits);
    platform_import_set(DAVM_IMP_THREAD_WAIT,   "THREAD-WAIT",   2, imp_wait);
    platform_import_set(DAVM_IMP_THREAD_WAKE,   "THREAD-WAKE",   1, imp_wake);
}

/* A live thread is host state: it has no representation in the VM's image, so
 * a snapshot of the VM would silently drop it and a snapshot of a half-finished
 * queue is not a restart point. Migration and pause ask this first. */
int thread_svc_live(DAVM *vm)
{
    if (!vm) return 0;
    ThrVm *v = tv_find(vm->thread_owner ? vm->thread_owner : vm, 0);
    return v ? v->live : 0;
}

/* Stop every thread of `vm` and wait up to `timeout_ms` for them to leave.
 *
 * A thread cannot outlive its VM: the VM's data window is freed (remove) or
 * replaced (restart) once the run loop is over, and a clone still executing
 * over that window is a use-after-free, not a crash the guest can report. The
 * halt path calls this from the VM's own thread, where nothing else can be
 * joining those threads; a thread ends at the next instruction boundary (the
 * cancel word the call was entered with) or when its THREAD-WAIT is broken by
 * the broadcast and it re-checks that word.
 *
 * Returns the number of threads still alive: a thread blocked inside a host
 * call (a FILE read, a UDP receive) cannot be interrupted, and the caller must
 * then keep the window instead of freeing it. */
int thread_svc_stop_all(DAVM *vm, int timeout_ms)
{
    if (!vm) return 0;
    ThrVm *v = tv_find(vm->thread_owner ? vm->thread_owner : vm, 0);
    if (!v || !v->live) return 0;

    for (int i = 0; i < THR_PER_VM; i++)
        if (v->t[i].tid) v->t[i].stop = 1;
    wb_wake_all();

    for (int waited = 0;; waited++) {
        int live = 0;
        for (int i = 0; i < THR_PER_VM; i++) {
            if (!v->t[i].tid) continue;
            if (v->t[i].state == 2) {
                pthread_join(v->t[i].th, NULL);   /* it has returned: O(1) */
                v->t[i].tid = 0;
                v->t[i].state = 0;
            } else {
                live++;
            }
        }
        v->live = live;
        if (!live || waited >= timeout_ms) return live;
        THR_SLEEP_MS(1);
    }
}

/* Forget `vm`'s thread slot entirely (owner, reserved stacks, every tid). Only
 * legal once nothing is live: the next VM that reuses this context must get a
 * fresh reservation, or its main stack would grow into a previous run's slices. */
void thread_svc_reset(DAVM *vm)
{
    if (!vm) return;
    DAVM *owner = vm->thread_owner ? vm->thread_owner : vm;
    ThrVm *v = tv_find(owner, 0);
    if (!v || v->live) return;
    /* The heap lock goes with the reservation: the VM is single-context again,
     * so ALLOC must stop taking a lock nobody else can contend (and the mutex
     * memory is about to be reused by the next VM in this slot). */
    owner->heap_lock     = NULL;
    owner->heap_unlock   = NULL;
    owner->heap_lock_ctx = NULL;
    if (v->reserved) pthread_mutex_destroy(&v->heap_mtx);
    memset(v, 0, sizeof *v);
}
