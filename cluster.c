/* glibc hides clock_gettime/nanosleep behind a feature-test macro when the
 * build uses -std=c11; define it before any system header (the tick loop). */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * DAVM x86 Linux cluster runtime.
 *
 * Owns the VM table, the per-VM threads (1 VM = 1 OS thread) or the thread pool,
 * VM ID allocation, the Host message service (VM ID 1) and VM-to-VM message
 * routing. It is the shared implementation behind the two executables:
 *
 *   x86linux/main.c        -> `davm`                 (CLI runs bins, optional --debug-port)
 *   ../cluster-server/main.c -> `davm-cluster-server` (cluster node: --port, --max-vm)
 *
 * The TCP debugger (debug.c) reaches VMs only through the vm_mgr_* interface, so
 * dynamic VM starts never dangle a raw pointer into the VM table.
 *
 * vm.c / davm.h are symlinks into the davm core (see setup.sh).
 */
#include "platform.h"
#include "davm.h"
#include "davm_imports.h"
#include "debug.h"
#include "migration.h"
#include "cluster.h"
#include "ui_service.h"
#include "far.h"
#include "socket_compat.h"
#include "vm_exec.h"
#include "Display.h"
#include "file_service.h"
#include "../../network/backend/net_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>   /* GetTickCount64 / Sleep: the Windows build (MSVC, GPU node)
                        * has no POSIX clock_gettime/CLOCK_REALTIME */
#define THR_IDLE_YIELD() SwitchToThread()
#else
#include <sched.h>
#define THR_IDLE_YIELD() sched_yield()
#endif

/* VM table: one slot per VM ID, allocated once (calloc) so a VMCtx* stays
 * valid across dynamic starts. 0 = broadcast (not a VM), 1 = Host (service, not
 * an executing VM), 2..255 reserved, 256+ user VMs allocated consecutively. */
VMCtx *g_vms = NULL;
int    g_n_vms = 0;      /* number of user VMs (grows on debugger `start`) */
int    g_next_id = DAVM_VM_ID_FIRST_USER;
int    g_max_vm = CLUSTER_VM_CAPACITY;   /* user-VM limit of this cluster */

/* ---------- shared code images ------------------------------------------
 * Harvard layout: code + rodata + interrupt live outside vm->mem, and every VM
 * of the same bin (same BIN_UUID, header offset 18) points vm->prog at ONE copy.
 * Starting N instances of a program therefore keeps one program image, not N.
 * The image owns the bytes; VMCtx::bin borrows them for migration/restart. */
typedef struct CodeImage {
    uint8_t  uuid[16];
    uint8_t *bytes;                    /* the whole bin: vm_load reads it in place */
    size_t   size;
    int      refs;
    struct CodeImage *next;
} CodeImage;

static CodeImage *g_images = NULL;
static pthread_mutex_t g_images_mtx = PTHREAD_MUTEX_INITIALIZER;

static CodeImage *code_image_get(const uint8_t *bin, size_t size)
{
    if (!bin || size < (size_t)DAVM_BIN_UUID_OFF + DAVM_BIN_UUID_LEN)
        return NULL;
    const uint8_t *uuid = bin + DAVM_BIN_UUID_OFF;

    pthread_mutex_lock(&g_images_mtx);
    for (CodeImage *img = g_images; img; img = img->next) {
        if (memcmp(img->uuid, uuid, sizeof img->uuid) == 0) {
            img->refs++;
            pthread_mutex_unlock(&g_images_mtx);
            return img;
        }
    }
    CodeImage *img = (CodeImage *)calloc(1, sizeof *img);
    uint8_t   *bytes = (uint8_t *)malloc(size);
    if (!img || !bytes) {
        free(img); free(bytes);
        pthread_mutex_unlock(&g_images_mtx);
        return NULL;
    }
    memcpy(img->uuid, uuid, sizeof img->uuid);
    memcpy(bytes, bin, size);
    img->bytes = bytes;
    img->size  = size;
    img->refs  = 1;
    img->next  = g_images;
    g_images   = img;
    pthread_mutex_unlock(&g_images_mtx);
    return img;
}

static void code_image_release(CodeImage *img)
{
    if (!img)
        return;
    pthread_mutex_lock(&g_images_mtx);
    if (--img->refs <= 0) {
        for (CodeImage **pp = &g_images; *pp; pp = &(*pp)->next) {
            if (*pp == img) { *pp = img->next; break; }
        }
        free(img->bytes);
        free(img);
    }
    pthread_mutex_unlock(&g_images_mtx);
}

/* ---------- 消息队列（线程安全） ---------- */
static void msg_enqueue(VMCtx *ctx, uint16_t sender, uint16_t msg_id, uint16_t msg_len,
                        const uint8_t *data)
{
    if (msg_len > DAVM_MSG_MAX_BYTES) msg_len = DAVM_MSG_MAX_BYTES;
    Msg *m = (Msg *)malloc(sizeof(Msg) + msg_len);   /* flexible payload, exact size */
    if (!m) { fprintf(stderr, "[send] out of memory\n"); return; }
    m->sender  = sender;
    m->msg_id  = msg_id;
    m->msg_len = msg_len;
    if (msg_len) memcpy(m->data, data, msg_len);
    m->next = NULL;
    pthread_mutex_lock(&ctx->mtx);
    if (ctx->queue_tail) ctx->queue_tail->next = m;
    else ctx->queue_head = m;
    ctx->queue_tail = m;
    ctx->has_msg = 1;
    __atomic_fetch_or(&ctx->vm.host_ev, (uint32_t)DAVM_EV_MSG, __ATOMIC_RELEASE);
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->mtx);
    /* A CPU VM is awake now (or its davm_idle() is); a scheduler-driven VM has to
     * be told, or a guest waiting in IDLE would never run again. */
    vm_exec_on_message(ctx);
}

static Msg *msg_dequeue(VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->mtx);
    Msg *m = ctx->queue_head;
    if (m) {
        ctx->queue_head = m->next;
        if (!ctx->queue_head) ctx->queue_tail = NULL;
        /* Latch the wake: the guest may be between "check my flag" and IDLE,
         * and would otherwise sleep on the queue this call just emptied. */
        ctx->wake_latch = 1;
    }
    /* Keep the hint in step with reality, including the empty case: it is
     * cleared under mtx, so a sender either set it before we looked or will set
     * it after we unlock - never a lost message, at worst one extra lock. */
    if (!ctx->queue_head) {
        ctx->has_msg = 0;
        __atomic_fetch_and(&ctx->vm.host_ev, ~(uint32_t)DAVM_EV_MSG, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&ctx->mtx);
    return m;
}

/* Drop every message still queued for a VM (restart: a stale SLEEP_DONE or
 * INPUT answer from the previous incarnation must not reach the new one). */
static void msg_queue_clear(VMCtx *ctx)
{
    pthread_mutex_lock(&ctx->mtx);
    Msg *m = ctx->queue_head;
    ctx->queue_head = ctx->queue_tail = NULL;
    ctx->has_msg = 0;
    __atomic_fetch_and(&ctx->vm.host_ev, ~(uint32_t)DAVM_EV_MSG, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&ctx->mtx);
    while (m) {
        Msg *next = m->next;
        free(m);
        m = next;
    }
}

/* ---------- Host 消息服务（VM ID 1） ---------- */

/* ---------- VM output capture: what the `out` command hands to clients -------
 * The VM output stream (PRINT payload, [PIXEL] lines) goes to stdout, which only
 * a process that SPAWNED the node can read. Mirroring it into a bounded buffer
 * lets any client poll it: that is how a frontend shows VM output for a node it
 * did not start itself (a remote node, or one launched by hand). The buffer keeps
 * the last OUT_CAP_BYTES bytes, and each reader walks it with its own absolute
 * cursor (see host_output_take), so several clients see the whole stream. */
#define OUT_CAP_BYTES (256 * 1024)

static char   g_cap[OUT_CAP_BYTES];
static size_t g_cap_used  = 0;   /* valid bytes currently stored */
static size_t g_cap_total = 0;   /* absolute count of bytes ever captured */
static pthread_mutex_t g_cap_mtx = PTHREAD_MUTEX_INITIALIZER;

static void out_capture(const char *buf, size_t len)
{
    if (len == 0) return;
    pthread_mutex_lock(&g_cap_mtx);
    g_cap_total += len;
    if (len >= OUT_CAP_BYTES) {                    /* keep only the tail */
        memcpy(g_cap, buf + (len - OUT_CAP_BYTES), OUT_CAP_BYTES);
        g_cap_used = OUT_CAP_BYTES;
    } else {
        if (g_cap_used + len > OUT_CAP_BYTES) {    /* make room, dropping the oldest */
            const size_t drop = g_cap_used + len - OUT_CAP_BYTES;
            memmove(g_cap, g_cap + drop, g_cap_used - drop);
            g_cap_used -= drop;
        }
        memcpy(g_cap + g_cap_used, buf, len);
        g_cap_used += len;
    }
    pthread_mutex_unlock(&g_cap_mtx);
}

/* Public wrapper: a backend with its own output path (the GPU node's
 * flush_output) mirrors its bytes here so the `out` command sees them too. */
void host_output_capture(const char *buf, size_t len)
{
    out_capture(buf, len);
}

/* Copy the next chunk for one reader. `*cursor` is that reader's absolute offset;
 * a cursor that has fallen behind the buffer is clamped (that reader lost the
 * oldest output). Returns the number of bytes copied. */
size_t host_output_take(size_t *cursor, char *dst, size_t max)
{
    if (!cursor || !dst || max == 0) return 0;
    size_t n = 0;
    pthread_mutex_lock(&g_cap_mtx);
    const size_t start = g_cap_total - g_cap_used;   /* oldest byte still stored */
    if (*cursor < start) *cursor = start;
    if (*cursor < g_cap_total) {
        n = g_cap_total - *cursor;
        if (n > max) n = max;
        memcpy(dst, g_cap + (*cursor - start), n);
        *cursor += n;
    }
    pthread_mutex_unlock(&g_cap_mtx);
    return n;
}

/* Monotonic milliseconds: the display log limit here and the SLEEP timers below
 * both need a clock that does not jump. */
static uint64_t now_ms(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
#endif
}

/* A drawing guest sends a dot per pixel - Life is 784 dots per generation at 70+
 * generations a second. The window is the output: a line per dot (or even a
 * summary per second) is noise no reader wants, and the text was large enough to
 * keep whatever read this stream busy for good. */
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* Structured host payloads are arrays of VM WORDS (davm.h: MEM/VM/FILE/PIXEL),
 * so field i sits at i * DAVM_WORD_BYTES - 8 in a 64-bit build, 4 in a 32-bit
 * one. lew/putwle move exactly one VM word. */
#define WL(i) ((uint64_t)(i) * DAVM_WORD_BYTES)

static uint64_t lew(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < DAVM_WORD_BYTES; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void putwle(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < DAVM_WORD_BYTES; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static void host_pixel(uint16_t x, uint16_t y, uint16_t color)
{
    davm_display_pixel(x, y, color);
}

/* PRINT output is a byte stream: DASIC sends it character by character (one
 * SEND per char) while the VM threads log concurrently, so a plain putchar per
 * character lets other threads' output land inside the text (that is why a
 * hello world read back as fragments). Accumulate a line and write it with one
 * fwrite under a lock, so a PRINT line always reads back contiguously. */
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER;
static char   g_outbuf[1024];
static size_t g_outlen = 0;

/* ---- output writer thread ------------------------------------------------
 * stdout can block indefinitely: a pipe whose reader stopped (a client that
 * disconnected, `| head`, a full pipe) blocks fwrite/fflush. That call used to
 * happen on the host service thread, which also serves every FILE request, so
 * a stuck stdout stopped the whole node. The service thread now only enqueues
 * a block; a writer thread owns stdout and may block there for ever without
 * stalling anything. The queue is bounded: if stdout stays stuck, output is
 * dropped and counted rather than growing without limit. */
#define OUTQ_BLOCKS 64
/* One queue entry holds many small PRINT messages: a guest printing one byte at
 * a time would otherwise fill the queue with 1-byte blocks (and force a flush
 * per byte), so the writer coalesces into a fixed-size block and only takes a
 * new slot when the tail is full. */
#define OUTQ_BLK_CAP 4096
static char          *g_oq[OUTQ_BLOCKS];
static int            g_oq_len[OUTQ_BLOCKS];
static int            g_oq_cap[OUTQ_BLOCKS];
static int            g_oq_head, g_oq_tail, g_oq_count;
static uint64_t       g_oq_dropped;
static pthread_mutex_t g_oq_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_oq_cond = PTHREAD_COND_INITIALIZER;
static int             g_oq_stop;
static pthread_t       g_oq_tid;
static int             g_oq_started;

static void outq_push(const char *buf, size_t len)
{
    if (len == 0) return;
    pthread_mutex_lock(&g_oq_mtx);
    /* append to the tail block while it has room: keeps ordering and turns a
     * burst of one-byte PRINTS into one write */
    if (g_oq_count > 0) {
        const int t = (g_oq_tail + OUTQ_BLOCKS - 1) % OUTQ_BLOCKS;
        if (g_oq[t] && (size_t)g_oq_len[t] + len <= (size_t)g_oq_cap[t]) {
            memcpy(g_oq[t] + g_oq_len[t], buf, len);
            g_oq_len[t] += (int)len;
            pthread_cond_signal(&g_oq_cond);
            pthread_mutex_unlock(&g_oq_mtx);
            return;
        }
    }
    if (g_oq_count == OUTQ_BLOCKS) {
        g_oq_dropped += (uint64_t)len;      /* stdout has not moved in a while */
        pthread_mutex_unlock(&g_oq_mtx);
        return;
    }
    const size_t cap = len > OUTQ_BLK_CAP ? len : OUTQ_BLK_CAP;
    char *blk = (char *)malloc(cap);
    if (!blk) {
        g_oq_dropped += (uint64_t)len;
        pthread_mutex_unlock(&g_oq_mtx);
        return;
    }
    memcpy(blk, buf, len);
    g_oq[g_oq_tail]     = blk;
    g_oq_len[g_oq_tail] = (int)len;
    g_oq_cap[g_oq_tail] = (int)cap;
    g_oq_tail = (g_oq_tail + 1) % OUTQ_BLOCKS;
    g_oq_count++;
    pthread_cond_signal(&g_oq_cond);
    pthread_mutex_unlock(&g_oq_mtx);
}

static void *out_writer(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_oq_mtx);
        while (g_oq_count == 0 && !g_oq_stop)
            pthread_cond_wait(&g_oq_cond, &g_oq_mtx);
        if (g_oq_count == 0 && g_oq_stop) {
            pthread_mutex_unlock(&g_oq_mtx);
            break;
        }
        char *blk = g_oq[g_oq_head];
        const int n = g_oq_len[g_oq_head];
        g_oq_head = (g_oq_head + 1) % OUTQ_BLOCKS;
        g_oq_count--;
        pthread_mutex_unlock(&g_oq_mtx);
        fwrite(blk, 1, (size_t)n, stdout);
        fflush(stdout);
        free(blk);
    }
    return NULL;
}

static void out_writer_start(void)
{
    if (g_oq_started) return;
    g_oq_stop = 0;
    if (pthread_create(&g_oq_tid, NULL, out_writer, NULL) == 0) {
        g_oq_started = 1;
        pthread_detach(g_oq_tid);   /* a blocked stdout must not block shutdown */
    }
}

void cluster_sleep_ms(int ms);   /* defined later in this file */

static void out_writer_stop(void)
{
    if (!g_oq_started) return;
    pthread_mutex_lock(&g_oq_mtx);
    g_oq_stop = 1;
    pthread_cond_signal(&g_oq_cond);
    pthread_mutex_unlock(&g_oq_mtx);
    g_oq_started = 0;
    if (g_oq_dropped)
        fprintf(stderr, "[out] %llu bytes dropped: stdout was blocked\n",
                (unsigned long long)g_oq_dropped);

    /* If stdout is still stuck, the writer thread is inside fwrite and will
     * never finish; a normal exit() would then wait on the stdout lock for
     * ever. Give it a second, then leave without stdio teardown. */
    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&g_oq_mtx);
        const int left = g_oq_count;
        pthread_mutex_unlock(&g_oq_mtx);
        if (left == 0) return;
        cluster_sleep_ms(10);
    }
    fprintf(stderr, "[out] stdout still blocked at shutdown, leaving now\n");
    fflush(stderr);
    _Exit(0);
}

static void host_out_flush(void)
{
    if (g_outlen == 0) return;
    out_capture(g_outbuf, g_outlen);   /* the same bytes, for clients polling `out` */
    outq_push(g_outbuf, g_outlen);
    g_outlen = 0;
}

/* Wait until the writer has handed everything queued to stdout. A caller about
 * to print a host line on stderr (the VM status line, say) uses this so a
 * reader that merges the two streams sees the guest's text first: one writer
 * owns stdout now, so without it the guest's last line can arrive after the
 * status line and be split by it. Bounded: a blocked stdout must not hang the
 * caller. */
static void outq_drain(int timeout_ms)
{
    if (!g_oq_started) return;
    for (int i = 0; i < timeout_ms; i++) {
        pthread_mutex_lock(&g_oq_mtx);
        const int left = g_oq_count;
        pthread_mutex_unlock(&g_oq_mtx);
        if (left == 0) return;
        cluster_sleep_ms(1);
    }
}

static void host_print(const uint8_t *data, uint16_t len)
{
    pthread_mutex_lock(&g_out_mtx);
    for (uint16_t i = 0; i < len; i++) {
        const char ch = (char)data[i];
        if (g_outlen + 1 >= sizeof(g_outbuf)) host_out_flush();
        g_outbuf[g_outlen++] = ch;
        if (ch == '\n') host_out_flush();
    }
    /* DASIC streams PRINT one character per message, and buffering those keeps a
     * line contiguous. A multi-byte message is a deliberate chunk, so it must be
     * flushed at once or it would sit in the buffer waiting for a newline that
     * never comes (a 4-byte SEND had no '\n'). */
    if (len != 1) host_out_flush();
    pthread_mutex_unlock(&g_out_mtx);
}

/* Flush any partial line. Text that does not end in a newline (a VM that stops
 * mid-line, or a reader that looks at stdout before the next PRINT) must still
 * reach stdout; callers invoke this after each host pass. */
void host_output_flush(void)
{
    pthread_mutex_lock(&g_out_mtx);
    host_out_flush();
    pthread_mutex_unlock(&g_out_mtx);
}

/* INPUT：Host 读取一行，作为 msg_id=3 的响应发回原请求 VM（禁止广播）。
 * 行尾的 '\n' 保留在响应里：guest 的字符读取器（__input_num / __input_str）靠
 * 它判定「这一行读完了」，去掉它就没有行边界（一个请求只应答一行，字符读完了
 * 读器不知道该停）。fgets 到 EOF 时 buf[0]='\0' -> len=0 -> guest 读到 EOF。 */
static void host_input(uint16_t sender)
{
    char buf[256];
    if (!fgets(buf, sizeof(buf), stdin)) buf[0] = '\0';
    size_t n = strlen(buf);
    uint8_t data[DAVM_MSG_MAX_BYTES];
    uint16_t len = (uint16_t)(n > DAVM_MSG_MAX_BYTES ? DAVM_MSG_MAX_BYTES : n);
    memcpy(data, buf, len);
    VMCtx *to = vm_mgr_get(sender);
    if (!to) { fprintf(stderr, "[host] INPUT response to unknown VM %u\n", sender); return; }
    msg_enqueue(to, DAVM_VM_ID_HOST, DAVM_MSG_ID_INPUT, len, data);
}

/* Host 消息队列：VM → Host（ID 1），由独立 host 线程处理，避免阻塞 VM。 */
typedef struct HostMsg {
    struct HostMsg *next;
    uint16_t sender;
    uint16_t msg_id;
    uint16_t len;
    uint8_t  data[];                  /* len bytes, allocated with the node */
} HostMsg;

static HostMsg        *g_host_head = NULL, *g_host_tail = NULL;
static pthread_mutex_t g_host_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_host_cond = PTHREAD_COND_INITIALIZER;
static int             g_host_stop = 0;

static void host_enqueue(uint16_t sender, uint16_t msg_id, uint16_t len, const uint8_t *data)
{
    if (len > DAVM_MSG_MAX_BYTES) len = DAVM_MSG_MAX_BYTES;
    HostMsg *m = (HostMsg *)malloc(sizeof(HostMsg) + len);
    if (!m) return;
    m->sender = sender;
    m->msg_id = msg_id;
    m->len    = len;
    if (len) memcpy(m->data, data, len);
    m->next = NULL;
    pthread_mutex_lock(&g_host_mtx);
    if (g_host_tail) g_host_tail->next = m; else g_host_head = m;
    g_host_tail = m;
    pthread_cond_signal(&g_host_cond);
    pthread_mutex_unlock(&g_host_mtx);
}

/* ---------- UDP host service (msg 10) -------------------------------------
 * A VM never touches a host socket. Two worker threads sit between the VMs and
 * the network, and the cluster/host thread never blocks on a socket:
 *
 *   udp_tx_thread  pops queued datagrams and sends them on the shared request
 *                  socket (plain SEND, and REQUEST prefixed with its reqid).
 *   udp_rx_thread  owns the request socket's read side and every listen
 *                  socket: select()s, turns a reply into a RESPONSE message,
 *                  an inbound datagram into a RECEIVED message, and sweeps
 *                  timed-out requests. It only calls msg_enqueue(); it never
 *                  touches VM state.
 *
 * Header (12 bytes, little endian, one struct for every type):
 *   type u8 | status u8 | reqid u16 | port u16 | addr[4] | len u16 | data[]
 *
 *   0 SEND          VM -> Host   addr/port = destination, data
 *   1 SEND_RESULT   Host -> VM   status (0 queued/ok, 1 io, 2 bad, 3 large,
 *                                4 busy), reqid (the id assigned to a REQUEST,
 *                                0 for a plain SEND)
 *   2 LISTEN        VM -> Host   port = local port (0 stops this VM's listeners)
 *   3 LISTEN_RESULT Host -> VM   status + port
 *   4 RECEIVED      Host -> VM   addr/port = source, data
 *   5 REQUEST       VM -> Host   addr/port = server, data (max UDP_RPC_DATA_MAX)
 *   6 RESPONSE      Host -> VM   reqid, status, addr/port = server, data
 *
 * A REQUEST leaves as "reqid u16 | data"; the server must put the same prefix in
 * its reply. The host maps reqid -> (vm, server), checks the source address and
 * delivers a RESPONSE through the ordinary message mechanism.
 *
 * Pending requests and listen sockets are host resources. Pending requests do
 * NOT block migration: the guest decides whether it may move, and an entry left
 * behind simply expires. A listen socket still refuses migration because the
 * socket lives on this host.
 */
#define UDP_LISTEN_MAX 16
#define UDP_HDR        12
#define UDP_DATA_MAX   (DAVM_MSG_MAX_BYTES - UDP_HDR)
#define UDP_RPC_DATA_MAX (UDP_DATA_MAX - 2)   /* reqid prefix on the wire */
#define UDP_PENDING_MAX 64
#define UDP_SENDQ_MAX   32

/* Status byte (SEND_RESULT / LISTEN_RESULT / RESPONSE) */
#define UDP_ST_OK        0
#define UDP_ST_IO        1
#define UDP_ST_BAD_REQ   2
#define UDP_ST_TOO_LARGE 3
#define UDP_ST_BUSY      4
#define UDP_ST_TIMEOUT   5
#define UDP_ST_IN_USE    6   /* listen port already bound */

typedef struct {
    int      used;
    sock_t   fd;
    uint16_t vm_id;
    uint16_t port;             /* host byte order */
} UdpListener;

typedef struct {
    int      used;
    uint16_t reqid;
    uint16_t vm_id;
    uint8_t  addr[4];
    uint16_t port;
    uint64_t deadline;         /* monotonic ms */
} UdpPending;

typedef struct UdpOut {
    struct UdpOut *next;
    uint16_t vm_id;
    uint16_t reqid;            /* 0 = plain SEND */
    uint8_t  addr[4];
    uint16_t port;
    uint16_t len;
    uint8_t  data[];
} UdpOut;

enum { UDP_CMD_LISTEN = 1, UDP_CMD_RELEASE };
typedef struct UdpCmd {
    struct UdpCmd *next;
    int      kind;
    uint16_t vm_id;
    uint16_t port;
} UdpCmd;

static UdpListener     g_udp_listen[UDP_LISTEN_MAX];
static UdpPending      g_udp_pending[UDP_PENDING_MAX];
static UdpOut         *g_udp_q_head = NULL, *g_udp_q_tail = NULL;
static int             g_udp_q_count = 0;
static UdpCmd         *g_udp_cmd_head = NULL, *g_udp_cmd_tail = NULL;
static pthread_mutex_t g_udp_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_udp_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_udp_tx_tid, g_udp_rx_tid;
static int             g_udp_started = 0;
static int             g_udp_stop = 0;
static sock_t          g_udp_fd = SOCK_INVALID;   /* shared request socket */
static uint16_t        g_udp_next_reqid = 1;
static int             g_udp_strict_src = 1;
static int             g_udp_timeout_ms = 5000;

static int udp_last_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

static int udp_err_in_use(int err)
{
#ifdef _WIN32
    return err == WSAEADDRINUSE;
#else
    return err == EADDRINUSE;
#endif
}

static uint64_t udp_now_ms(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static void udp_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

/* Build and enqueue one UDP message to a VM (any thread; msg_enqueue is safe). */
static void udp_post(uint16_t vm_id, uint8_t type, uint8_t status, uint16_t reqid,
                     uint16_t port, const uint8_t *addr, uint16_t dlen,
                     const uint8_t *data)
{
    if (dlen > UDP_DATA_MAX)
        dlen = UDP_DATA_MAX;
    uint8_t buf[UDP_HDR + UDP_DATA_MAX];
    buf[0] = type;
    buf[1] = status;
    udp_put16(buf + 2, reqid);
    udp_put16(buf + 4, port);
    if (addr)
        memcpy(buf + 6, addr, 4);
    else
        memset(buf + 6, 0, 4);
    udp_put16(buf + 10, dlen);
    if (dlen && data)
        memcpy(buf + UDP_HDR, data, dlen);

    VMCtx *to = vm_mgr_get(vm_id);
    if (to)
        msg_enqueue(to, DAVM_VM_ID_HOST, DAVM_MSG_ID_UDP,
                    (uint16_t)(UDP_HDR + dlen), buf);
}

/* ---- pending requests (all helpers expect g_udp_mtx held) ---- */
static UdpPending *udp_pending_find_locked(uint16_t reqid)
{
    if (reqid == 0)
        return NULL;
    for (int i = 0; i < UDP_PENDING_MAX; i++)
        if (g_udp_pending[i].used && g_udp_pending[i].reqid == reqid)
            return &g_udp_pending[i];
    return NULL;
}

static UdpPending *udp_pending_slot_locked(void)
{
    for (int i = 0; i < UDP_PENDING_MAX; i++)
        if (!g_udp_pending[i].used)
            return &g_udp_pending[i];
    return NULL;
}

static uint16_t udp_reqid_alloc_locked(void)
{
    for (int i = 0; i < 65535; i++) {
        uint16_t id = g_udp_next_reqid++;
        if (id == 0)
            continue;
        if (!udp_pending_find_locked(id))
            return id;
    }
    return 0;
}

/* ---- outbound queue ---- */
static UdpOut *udp_out_new(uint16_t vm_id, uint16_t reqid, const uint8_t *addr,
                           uint16_t port, const uint8_t *data, uint16_t len)
{
    UdpOut *o = (UdpOut *)malloc(sizeof(UdpOut) + len);
    if (!o)
        return NULL;
    o->next = NULL;
    o->vm_id = vm_id;
    o->reqid = reqid;
    memcpy(o->addr, addr, 4);
    o->port = port;
    o->len = len;
    if (len)
        memcpy(o->data, data, len);
    return o;
}

static void udp_out_free(UdpOut *o)
{
    free(o);
}

/* ---- listen sockets (owned by the RX thread) ---- */
static void udp_release_locked(uint16_t vm_id)
{
    for (int i = 0; i < UDP_LISTEN_MAX; i++) {
        UdpListener *l = &g_udp_listen[i];
        if (l->used && l->vm_id == vm_id) {
            sock_close(l->fd);
            l->fd = SOCK_INVALID;
            l->used = 0;
            fprintf(stderr, "[udp] listen vm=%u port=%u closed\n", vm_id, l->port);
        }
    }
}

/* Runs on the RX thread. Port 0 = stop listening on every port of this VM. */
static void udp_do_listen(uint16_t vm_id, uint16_t port)
{
    pthread_mutex_lock(&g_udp_mtx);
    if (port == 0) {
        udp_release_locked(vm_id);
        pthread_mutex_unlock(&g_udp_mtx);
        udp_post(vm_id, DAVM_UDP_LISTEN_RESULT, UDP_ST_OK, 0, 0, NULL, 0, NULL);
        return;
    }
    for (int i = 0; i < UDP_LISTEN_MAX; i++) {
        UdpListener *l = &g_udp_listen[i];
        if (l->used && l->vm_id == vm_id && l->port == port) {   /* idempotent */
            pthread_mutex_unlock(&g_udp_mtx);
            fprintf(stderr, "[udp] listen vm=%u port=%u status=0 (already listening)\n",
                    vm_id, port);
            udp_post(vm_id, DAVM_UDP_LISTEN_RESULT, UDP_ST_OK, 0, port, NULL, 0, NULL);
            return;
        }
    }
    for (int i = 0; i < UDP_LISTEN_MAX; i++) {
        UdpListener *l = &g_udp_listen[i];
        if (l->used && l->port == port) {                        /* someone else's */
            pthread_mutex_unlock(&g_udp_mtx);
            fprintf(stderr, "[udp] listen vm=%u port=%u status=%u (in use by vm=%u)\n",
                    vm_id, port, UDP_ST_IN_USE, l->vm_id);
            udp_post(vm_id, DAVM_UDP_LISTEN_RESULT, UDP_ST_IN_USE, 0, port, NULL, 0, NULL);
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < UDP_LISTEN_MAX; i++)
        if (!g_udp_listen[i].used) { slot = i; break; }
    if (slot < 0) {
        pthread_mutex_unlock(&g_udp_mtx);
        fprintf(stderr, "[udp] listen vm=%u port=%u table full\n", vm_id, port);
        udp_post(vm_id, DAVM_UDP_LISTEN_RESULT, UDP_ST_BUSY, 0, port, NULL, 0, NULL);
        return;
    }

    sock_init();
    sock_t fd = socket(AF_INET, SOCK_DGRAM, 0);
    int status = UDP_ST_IO;
    if (!sock_is_invalid(fd)) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port        = htons(port);
        /* No SO_REUSEADDR: on UDP it would let two listeners share a port,
         * which is exactly the conflict this service must report. */
        if (bind(fd, (struct sockaddr *)&a, (int)sizeof a) == 0) {
            g_udp_listen[slot].used  = 1;
            g_udp_listen[slot].fd    = fd;
            g_udp_listen[slot].vm_id = vm_id;
            g_udp_listen[slot].port  = port;
            status = UDP_ST_OK;
        } else {
            status = udp_err_in_use(udp_last_error()) ? UDP_ST_IN_USE : UDP_ST_IO;
            sock_close(fd);
        }
    }
    pthread_mutex_unlock(&g_udp_mtx);
    fprintf(stderr, "[udp] listen vm=%u port=%u status=%u\n", vm_id, port, status);
    udp_post(vm_id, DAVM_UDP_LISTEN_RESULT, (uint8_t)status, 0, port, NULL, 0, NULL);
}

/* Host thread -> RX thread. Small heap nodes; the RX thread drains them on
 * every loop, so this only grows while many requests arrive at once. */
static void udp_cmd_push(int kind, uint16_t vm_id, uint16_t port)
{
    UdpCmd *c = (UdpCmd *)malloc(sizeof *c);
    if (!c) return;
    c->kind = kind;
    c->vm_id = vm_id;
    c->port = port;
    c->next = NULL;
    pthread_mutex_lock(&g_udp_mtx);
    if (g_udp_cmd_tail) g_udp_cmd_tail->next = c; else g_udp_cmd_head = c;
    g_udp_cmd_tail = c;
    pthread_cond_signal(&g_udp_cond);
    pthread_mutex_unlock(&g_udp_mtx);
}

/* ---- request handling on the cluster/host thread ---- */
static void udp_send_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    if (len < UDP_HDR || d[0] != DAVM_UDP_SEND) {
        fprintf(stderr, "[udp] send vm=%u bad request (len=%u)\n", sender, len);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BAD_REQ, 0, 0, NULL, 0, NULL);
        return;
    }
    const uint16_t dlen = le16(d + 10);
    if ((uint32_t)UDP_HDR + dlen != len) {
        fprintf(stderr, "[udp] send vm=%u bad length (len=%u, data=%u)\n",
                sender, len, dlen);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BAD_REQ, 0, 0, NULL, 0, NULL);
        return;
    }
    if (dlen > UDP_DATA_MAX) {
        fprintf(stderr, "[udp] send vm=%u payload %u > %u\n", sender, dlen, UDP_DATA_MAX);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_TOO_LARGE, 0, 0, NULL, 0, NULL);
        return;
    }
    if (!g_udp_started) {
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_IO, 0, 0, NULL, 0, NULL);
        return;
    }

    pthread_mutex_lock(&g_udp_mtx);
    if (g_udp_q_count >= UDP_SENDQ_MAX) {
        pthread_mutex_unlock(&g_udp_mtx);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BUSY, 0, 0, NULL, 0, NULL);
        return;
    }
    UdpOut *o = udp_out_new(sender, 0, d + 6, le16(d + 4), d + UDP_HDR, dlen);
    if (!o) {
        pthread_mutex_unlock(&g_udp_mtx);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_IO, 0, 0, NULL, 0, NULL);
        return;
    }
    if (g_udp_q_tail) g_udp_q_tail->next = o; else g_udp_q_head = o;
    g_udp_q_tail = o;
    g_udp_q_count++;
    pthread_cond_signal(&g_udp_cond);
    pthread_mutex_unlock(&g_udp_mtx);
}

static void udp_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    if (len < UDP_HDR || d[0] != DAVM_UDP_REQUEST) {
        fprintf(stderr, "[udp] rpc vm=%u bad request (len=%u)\n", sender, len);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BAD_REQ, 0, 0, NULL, 0, NULL);
        return;
    }
    const uint16_t dlen = le16(d + 10);
    if ((uint32_t)UDP_HDR + dlen != len) {
        fprintf(stderr, "[udp] rpc vm=%u bad length (len=%u, data=%u)\n",
                sender, len, dlen);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BAD_REQ, 0, 0, NULL, 0, NULL);
        return;
    }
    if (dlen > UDP_RPC_DATA_MAX) {
        fprintf(stderr, "[udp] rpc vm=%u payload %u > %u\n", sender, dlen, UDP_RPC_DATA_MAX);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_TOO_LARGE, 0, 0, NULL, 0, NULL);
        return;
    }
    if (!g_udp_started) {
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_IO, 0, 0, NULL, 0, NULL);
        return;
    }

    const uint16_t port = le16(d + 4);
    uint8_t addr[4];
    memcpy(addr, d + 6, 4);

    pthread_mutex_lock(&g_udp_mtx);
    if (g_udp_q_count >= UDP_SENDQ_MAX) {
        pthread_mutex_unlock(&g_udp_mtx);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BUSY, 0, 0, NULL, 0, NULL);
        return;
    }
    UdpPending *p = udp_pending_slot_locked();
    const uint16_t reqid = udp_reqid_alloc_locked();
    if (!p || reqid == 0) {
        pthread_mutex_unlock(&g_udp_mtx);
        fprintf(stderr, "[udp] rpc vm=%u no pending slot\n", sender);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_BUSY, 0, 0, NULL, 0, NULL);
        return;
    }
    UdpOut *o = udp_out_new(sender, reqid, addr, port, d + UDP_HDR, dlen);
    if (!o) {
        pthread_mutex_unlock(&g_udp_mtx);
        udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_IO, 0, 0, NULL, 0, NULL);
        return;
    }
    p->used = 1;
    p->reqid = reqid;
    p->vm_id = sender;
    memcpy(p->addr, addr, 4);
    p->port = port;
    p->deadline = udp_now_ms() + (uint64_t)g_udp_timeout_ms;

    if (g_udp_q_tail) g_udp_q_tail->next = o; else g_udp_q_head = o;
    g_udp_q_tail = o;
    g_udp_q_count++;
    /* ACK before the send thread can transmit: a fast server reply must find
     * the request id already known to the VM, or the RESPONSE is dropped. */
    udp_post(sender, DAVM_UDP_SEND_RESULT, UDP_ST_OK, reqid, port, addr, 0, NULL);
    pthread_cond_signal(&g_udp_cond);
    pthread_mutex_unlock(&g_udp_mtx);

    /* Log after the ACK so the id is already on its way to the guest. */
    fprintf(stderr, "[udp] rpc vm=%u id=%u -> %u.%u.%u.%u:%u len=%u\n",
            sender, reqid, addr[0], addr[1], addr[2], addr[3], port, dlen);
}

static void udp_listen_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    if (len < UDP_HDR || d[0] != DAVM_UDP_LISTEN) {
        udp_post(sender, DAVM_UDP_LISTEN_RESULT, UDP_ST_BAD_REQ, 0, 0, NULL, 0, NULL);
        return;
    }
    if (!g_udp_started) {
        udp_post(sender, DAVM_UDP_LISTEN_RESULT, UDP_ST_IO, 0, 0, NULL, 0, NULL);
        return;
    }
    udp_cmd_push(UDP_CMD_LISTEN, sender, le16(d + 4));
}

/* VM gone: drop its pending requests, queued sends and listeners. */
static void udp_release_vm(uint16_t vm_id)
{
    if (!g_udp_started) return;

    pthread_mutex_lock(&g_udp_mtx);
    for (int i = 0; i < UDP_PENDING_MAX; i++)
        if (g_udp_pending[i].used && g_udp_pending[i].vm_id == vm_id)
            g_udp_pending[i].used = 0;

    UdpOut *keep_head = NULL, *keep_tail = NULL;
    int kept = 0;
    for (UdpOut *o = g_udp_q_head; o; ) {
        UdpOut *next = o->next;
        if (o->vm_id == vm_id) {
            free(o);
        } else {
            o->next = NULL;
            if (keep_tail) keep_tail->next = o; else keep_head = o;
            keep_tail = o;
            kept++;
        }
        o = next;
    }
    g_udp_q_head = keep_head;
    g_udp_q_tail = keep_tail;
    g_udp_q_count = kept;
    pthread_mutex_unlock(&g_udp_mtx);

    udp_cmd_push(UDP_CMD_RELEASE, vm_id, 0);
}

/* ---- worker threads ---- */
static void udp_sweep(void)
{
    struct { uint16_t vm_id, reqid, port; uint8_t addr[4]; } exp[UDP_PENDING_MAX];
    int ne = 0;
    const uint64_t now = udp_now_ms();

    pthread_mutex_lock(&g_udp_mtx);
    for (int i = 0; i < UDP_PENDING_MAX; i++) {
        UdpPending *p = &g_udp_pending[i];
        if (p->used && now >= p->deadline) {
            exp[ne].vm_id = p->vm_id;
            exp[ne].reqid = p->reqid;
            exp[ne].port  = p->port;
            memcpy(exp[ne].addr, p->addr, 4);
            ne++;
            p->used = 0;
        }
    }
    pthread_mutex_unlock(&g_udp_mtx);

    for (int i = 0; i < ne; i++) {
        fprintf(stderr, "[udp] rpc vm=%u id=%u timeout\n", exp[i].vm_id, exp[i].reqid);
        udp_post(exp[i].vm_id, DAVM_UDP_RESPONSE, UDP_ST_TIMEOUT,
                 exp[i].reqid, exp[i].port, exp[i].addr, 0, NULL);
    }
}

static void *udp_tx_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_udp_mtx);
        while (!g_udp_q_head && !g_udp_stop)
            pthread_cond_wait(&g_udp_cond, &g_udp_mtx);
        if (g_udp_stop && !g_udp_q_head) {
            pthread_mutex_unlock(&g_udp_mtx);
            break;
        }
        UdpOut *o = g_udp_q_head;
        g_udp_q_head = o->next;
        if (!g_udp_q_head) g_udp_q_tail = NULL;
        g_udp_q_count--;
        pthread_mutex_unlock(&g_udp_mtx);

        struct sockaddr_in to;
        memset(&to, 0, sizeof to);
        to.sin_family = AF_INET;
        to.sin_port   = htons(o->port);
        memcpy(&to.sin_addr.s_addr, o->addr, 4);

        int n = -1;
        if (o->reqid) {
            uint8_t *wire = (uint8_t *)malloc((size_t)o->len + 2);
            if (wire) {
                udp_put16(wire, o->reqid);
                if (o->len) memcpy(wire + 2, o->data, o->len);
                n = (int)sendto(g_udp_fd, (const char *)wire, (int)o->len + 2, 0,
                                (struct sockaddr *)&to, (int)sizeof to);
                free(wire);
            }
            if (n != (int)o->len + 2) {
                pthread_mutex_lock(&g_udp_mtx);
                UdpPending *p = udp_pending_find_locked(o->reqid);
                if (p && p->vm_id == o->vm_id)
                    p->used = 0;
                pthread_mutex_unlock(&g_udp_mtx);
                fprintf(stderr, "[udp] rpc vm=%u id=%u send failed (err=%d)\n",
                        o->vm_id, o->reqid, udp_last_error());
                udp_post(o->vm_id, DAVM_UDP_SEND_RESULT, UDP_ST_IO, o->reqid,
                         o->port, o->addr, 0, NULL);
            }
        } else {
            n = (int)sendto(g_udp_fd, (const char *)o->data, o->len, 0,
                            (struct sockaddr *)&to, (int)sizeof to);
            fprintf(stderr, "[udp] send vm=%u dst=%u.%u.%u.%u:%u len=%u %s\n",
                    o->vm_id, o->addr[0], o->addr[1], o->addr[2], o->addr[3],
                    o->port, o->len, n == (int)o->len ? "ok" : "failed");
            udp_post(o->vm_id, DAVM_UDP_SEND_RESULT,
                     n == (int)o->len ? UDP_ST_OK : UDP_ST_IO, 0,
                     o->port, o->addr, 0, NULL);
        }
        free(o);
    }
    return NULL;
}

static void udp_handle_response(uint8_t *buf, int n, const struct sockaddr_in *from)
{
    if (n < 2)
        return;
    const uint16_t reqid = le16(buf);
    uint8_t addr[4];
    memcpy(addr, &from->sin_addr.s_addr, 4);
    const uint16_t port = ntohs(from->sin_port);

    uint16_t vm_id = 0;
    int ok = 0;
    pthread_mutex_lock(&g_udp_mtx);
    UdpPending *p = udp_pending_find_locked(reqid);
    if (p) {
        /* UDP servers may answer from a different port; the address is the
         * identity. DAVM_UDP_STRICT_SOURCE=0 accepts any source address. */
        if (!g_udp_strict_src || memcmp(p->addr, addr, 4) == 0) {
            vm_id = p->vm_id;
            p->used = 0;
            ok = 1;
        }
    }
    pthread_mutex_unlock(&g_udp_mtx);

    if (!ok) {
        fprintf(stderr, "[udp] response id=%u from=%u.%u.%u.%u:%u dropped "
                        "(unknown id or unexpected source)\n",
                reqid, addr[0], addr[1], addr[2], addr[3], port);
        return;
    }
    if (n - 2 > (int)UDP_DATA_MAX) {
        fprintf(stderr, "[udp] response id=%u dropped: %d > %u bytes\n",
                reqid, n - 2, UDP_DATA_MAX);
        return;
    }
    fprintf(stderr, "[udp] response vm=%u id=%u from=%u.%u.%u.%u:%u len=%d\n",
            vm_id, reqid, addr[0], addr[1], addr[2], addr[3], port, n - 2);
    udp_post(vm_id, DAVM_UDP_RESPONSE, UDP_ST_OK, reqid, port, addr,
             (uint16_t)(n - 2), buf + 2);
}

static void udp_thread_handle_cmd(const UdpCmd *c)
{
    if (c->kind == UDP_CMD_LISTEN) {
        udp_do_listen(c->vm_id, c->port);
    } else if (c->kind == UDP_CMD_RELEASE) {
        pthread_mutex_lock(&g_udp_mtx);
        udp_release_locked(c->vm_id);
        pthread_mutex_unlock(&g_udp_mtx);
    }
}

static void *udp_rx_thread(void *arg)
{
    (void)arg;
    uint8_t *rx = (uint8_t *)malloc(65536);   /* detect oversize datagrams */
    if (!rx) return NULL;

    for (;;) {
        UdpCmd *cmds;
        pthread_mutex_lock(&g_udp_mtx);
        cmds = g_udp_cmd_head;
        g_udp_cmd_head = g_udp_cmd_tail = NULL;
        const int stop = g_udp_stop;
        pthread_mutex_unlock(&g_udp_mtx);

        while (cmds) {
            UdpCmd *next = cmds->next;
            udp_thread_handle_cmd(cmds);
            free(cmds);
            cmds = next;
        }
        if (stop)
            break;

        udp_sweep();

        fd_set rf;
        FD_ZERO(&rf);
        int maxfd = -1;
        int nfd = 0;
        if (!sock_is_invalid(g_udp_fd)) {
            FD_SET(g_udp_fd, &rf);
            maxfd = (int)g_udp_fd;
            nfd++;
        }
        struct { sock_t fd; uint16_t vm_id; } live[UDP_LISTEN_MAX];
        int nlive = 0;
        for (int i = 0; i < UDP_LISTEN_MAX; i++) {
            UdpListener *l = &g_udp_listen[i];
            if (!l->used) continue;
            live[nlive].fd = l->fd;
            live[nlive].vm_id = l->vm_id;
            nlive++;
            FD_SET(l->fd, &rf);
            if ((int)l->fd > maxfd) maxfd = (int)l->fd;
            nfd++;
        }
        if (nfd == 0) {
            cluster_sleep_ms(20);
            continue;
        }

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000;                  /* pick up a stop/release promptly */
#ifdef _WIN32
        const int ready = select(0, &rf, NULL, NULL, &tv);
#else
        const int ready = select(maxfd + 1, &rf, NULL, NULL, &tv);
#endif
        if (ready <= 0)
            continue;

        /* Replies to our requests (the shared request socket). */
        if (!sock_is_invalid(g_udp_fd) && FD_ISSET(g_udp_fd, &rf)) {
            struct sockaddr_in from;
            memset(&from, 0, sizeof from);
#ifdef _WIN32
            int fromlen = (int)sizeof from;
#else
            socklen_t fromlen = sizeof from;
#endif
            const int n = (int)recvfrom(g_udp_fd, (char *)rx, 65535, 0,
                                        (struct sockaddr *)&from, &fromlen);
            if (n > 0)
                udp_handle_response(rx, n, &from);
        }

        /* Datagrams for listen sockets. */
        for (int i = 0; i < nlive; i++) {
            if (!FD_ISSET(live[i].fd, &rf))
                continue;
            struct sockaddr_in from;
            memset(&from, 0, sizeof from);
#ifdef _WIN32
            int fromlen = (int)sizeof from;
#else
            socklen_t fromlen = sizeof from;
#endif
            const int n = (int)recvfrom(live[i].fd, (char *)rx, 65535, 0,
                                        (struct sockaddr *)&from, &fromlen);
            if (n <= 0)
                continue;
            if (n > UDP_DATA_MAX) {
                fprintf(stderr, "[udp] rx vm=%u dropped: %d > %u bytes\n",
                        live[i].vm_id, n, UDP_DATA_MAX);
                continue;
            }
            uint8_t addr[4];
            memcpy(addr, &from.sin_addr.s_addr, 4);
            const uint16_t sport = ntohs(from.sin_port);
            fprintf(stderr, "[udp] rx vm=%u from=%u.%u.%u.%u:%u len=%d\n",
                    live[i].vm_id, addr[0], addr[1], addr[2], addr[3], sport, n);
            udp_post(live[i].vm_id, DAVM_UDP_RECEIVED, 0, 0, sport, addr,
                     (uint16_t)n, rx);
        }
    }

    free(rx);
    return NULL;
}

static int udp_start(void)
{
    if (g_udp_started) return 0;
    sock_init();

    uint16_t lport = 0;
    const char *env = getenv("DAVM_UDP_LOCAL_PORT");
    if (env) lport = (uint16_t)atoi(env);
    env = getenv("DAVM_UDP_RPC_TIMEOUT_MS");
    g_udp_timeout_ms = env ? atoi(env) : 5000;
    if (g_udp_timeout_ms < 100) g_udp_timeout_ms = 100;
    env = getenv("DAVM_UDP_STRICT_SOURCE");
    g_udp_strict_src = env ? atoi(env) != 0 : 1;

    g_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock_is_invalid(g_udp_fd)) {
        fprintf(stderr, "[udp] cannot create request socket (err=%d)\n", udp_last_error());
        return -1;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port        = htons(lport);
    if (bind(g_udp_fd, (struct sockaddr *)&a, (int)sizeof a) != 0) {
        fprintf(stderr, "[udp] cannot bind request socket port %u (err=%d)\n",
                lport, udp_last_error());
        sock_close(g_udp_fd);
        g_udp_fd = SOCK_INVALID;
        return -1;
    }
    sock_set_nonblocking(g_udp_fd);

    g_udp_stop = 0;
    if (pthread_create(&g_udp_tx_tid, NULL, udp_tx_thread, NULL) != 0) {
        fprintf(stderr, "[udp] cannot start the send thread\n");
        sock_close(g_udp_fd);
        g_udp_fd = SOCK_INVALID;
        return -1;
    }
    if (pthread_create(&g_udp_rx_tid, NULL, udp_rx_thread, NULL) != 0) {
        fprintf(stderr, "[udp] cannot start the receive thread\n");
        pthread_mutex_lock(&g_udp_mtx);
        g_udp_stop = 1;
        pthread_cond_signal(&g_udp_cond);
        pthread_mutex_unlock(&g_udp_mtx);
        pthread_join(g_udp_tx_tid, NULL);
        sock_close(g_udp_fd);
        g_udp_fd = SOCK_INVALID;
        return -1;
    }

    struct sockaddr_in got;
    socklen_t glen = sizeof got;
    if (getsockname(g_udp_fd, (struct sockaddr *)&got, &glen) == 0)
        fprintf(stderr, "[udp] request socket on port %u\n", ntohs(got.sin_port));

    g_udp_started = 1;
    return 0;
}

static void udp_stop_service(void)
{
    if (!g_udp_started) return;

    pthread_mutex_lock(&g_udp_mtx);
    g_udp_stop = 1;
    pthread_cond_signal(&g_udp_cond);
    pthread_mutex_unlock(&g_udp_mtx);

    pthread_join(g_udp_tx_tid, NULL);
    pthread_join(g_udp_rx_tid, NULL);

    pthread_mutex_lock(&g_udp_mtx);
    while (g_udp_q_head) {
        UdpOut *o = g_udp_q_head;
        g_udp_q_head = o->next;
        free(o);
    }
    g_udp_q_tail = NULL;
    g_udp_q_count = 0;
    while (g_udp_cmd_head) {
        UdpCmd *c = g_udp_cmd_head;
        g_udp_cmd_head = c->next;
        free(c);
    }
    g_udp_cmd_tail = NULL;
    for (int i = 0; i < UDP_LISTEN_MAX; i++) {
        if (g_udp_listen[i].used)
            sock_close(g_udp_listen[i].fd);
        g_udp_listen[i].used = 0;
        g_udp_listen[i].fd = SOCK_INVALID;
    }
    memset(g_udp_pending, 0, sizeof g_udp_pending);
    pthread_mutex_unlock(&g_udp_mtx);

    if (!sock_is_invalid(g_udp_fd)) {
        sock_close(g_udp_fd);
        g_udp_fd = SOCK_INVALID;
    }
    g_udp_started = 0;
}

/* A VM with a listen socket cannot migrate: the socket is host state. Pending
 * requests deliberately do NOT block migration; the guest decides and a
 * leftover entry expires after the RPC timeout. */
int vm_res_migration_error(uint16_t vm_id, char *why, size_t why_size)
{
    /* A live thread is host state: it is not in the image, so a migration
     * would silently leave it running on the source VM. Join first. */
    {
        VMCtx *tctx = vm_mgr_get((int)vm_id);
        int live = tctx ? thread_svc_live(&tctx->vm) : 0;
        if (live > 0) {
            if (why && why_size)
                snprintf(why, why_size,
                         "VM %u has %d live thread(s); a thread is host state and does "
                         "not migrate - THREAD-JOIN them first", vm_id, live);
            return 1;
        }
    }
    /* A window is host state: the UI guest stays on the node that owns it. */
    if ((int)vm_id == davm_ui_vm_id()) {
        if (why && why_size)
            snprintf(why, why_size,
                     "VM %u owns the UI window; a window is host state and does not "
                     "migrate - close it (the guest must leave UI-RUN) first", vm_id);
        return 1;
    }
    int found = 0;
    uint16_t port = 0;
    pthread_mutex_lock(&g_udp_mtx);
    for (int i = 0; i < UDP_LISTEN_MAX; i++) {
        UdpListener *l = &g_udp_listen[i];
        if (l->used && l->vm_id == vm_id) {
            found = 1;
            port = l->port;
            break;
        }
    }
    pthread_mutex_unlock(&g_udp_mtx);
    if (!found) return 0;
    if (why && why_size)
        snprintf(why, why_size,
                 "VM %u owns a UDP listen socket on port %u; the socket is a host "
                 "resource and does not migrate - send a LISTEN message (type 2) with "
                 "port 0 to stop listening first", vm_id, port);
    return 1;
}

/* ---------- SLEEP service: "answer me in N seconds" (msg_id 4/5) ------------
 * A VM asks for a delay with SEND(HOST, SLEEP, seconds) and then waits on its
 * own (the guest decides when to idle); the host only counts the seconds down
 * and answers with an empty SLEEP_DONE. The host never touches the VM's
 * execution state, and the timer thread never blocks a VM: expiries are collected
 * while the table mutex is held and the messages are sent after it is released.
 * A VM has at most one sleep outstanding - the answer carries no id, and a guest
 * is single-threaded anyway - so a second request replaces the pending one and
 * seconds == 0 answers immediately, storing nothing.
 *
 * The state lives IN the VM (VMCtx.sleep_*), not in a global table. It used to
 * be 64 fixed slots, and the 1024-tile Game of Life parks every tile in
 * SLEEP(1) on the same barrier: past slot 64 the request was dropped, and
 * since the guest blocks until SLEEP_DONE it never woke up - the run deadlocked
 * at its first barrier. The timer thread now walks the live VMs, so no delay
 * can be lost to a size limit. */

static pthread_mutex_t g_timer_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_timer_tid;
static int             g_timer_started = 0;
static volatile int    g_timer_stop    = 0;

/* One tick of the timer loop, in 100 ms chunks that notice g_timer_stop. A
 * plain 1 s sleep made the timer join at shutdown wait up to a full second
 * (the visible stall when leaving a map); the Windows build has no POSIX
 * timed-wait, so this stays a sleep loop, just a finer-grained one. */
static void sleep_tick_wait(void)
{
#ifdef _WIN32
    for (int i = 0; i < 10 && !g_timer_stop; ++i)
        Sleep(100);
#else
    for (int i = 0; i < 10 && !g_timer_stop; ++i) {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 100 * 1000000L;
        nanosleep(&ts, NULL);
    }
#endif
}

/* 2 ms tick for the YIELD handshake: short enough that the ACK is seen almost
 * immediately, portable to the MSVC build (no pthread_cond_timedwait there). */
static void yield_tick_wait(void)
{
#ifdef _WIN32
    Sleep(2);
#else
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 2 * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

/* Answer the guest. Never called with g_timer_mtx held. */
static void sleep_send_done(uint16_t sender)
{
    VMCtx *to = vm_mgr_get(sender);
    if (!to) return;                  /* the VM was removed while it waited */
    msg_enqueue(to, DAVM_VM_ID_HOST, DAVM_MSG_ID_SLEEP_DONE, 0, NULL);
}

/* Forget a VM's pending delay (restart: the old image's timer must not deliver
 * a SLEEP_DONE into the new one; remove and migration release use the same
 * call). The state is the VM's own, so this is three stores. */
static void sleep_release_vm(uint16_t vm_id)
{
    VMCtx *ctx = vm_mgr_get(vm_id);
    if (!ctx) return;
    pthread_mutex_lock(&g_timer_mtx);
    ctx->sleep_used   = 0;
    ctx->sleep_left   = 0;
    ctx->sleep_due_ms = 0;
    pthread_mutex_unlock(&g_timer_mtx);
}

/* ---- VM-owned resources ------------------------------------------------
 * A paused VM never owns a live sleep timer: the guest declares SLEEP as a
 * non-migratable region, so the host can only park it at SET_MIGRATABLE, after
 * the wake-up was consumed. Nothing therefore travels with the image; the source
 * simply releases the timers when the move is committed or the VM is deleted. */
/* The move is committed: drop the source's copy of the VM's resources. */
void vm_res_release(uint16_t vm_id)
{
    sleep_release_vm(vm_id);
    /* A stopped VM owns no file handle: the guest is not running to close it,
     * and the next image must not inherit somebody else's open file. */
    file_service_release_vm(vm_id);
    /* A listener is host-owned: the VM that asked for it is gone, so its
     * registrations and sockets go too (the UDP thread closes them). */
    udp_release_vm(vm_id);
    /* The network block's sockets (imports 75..79) belong to the VM that
     * opened them; a VM that is gone cannot close them. */
    {
        VMCtx *c = vm_mgr_get(vm_id);
        if (c) net_host_release(&c->vm);
    }
}

static void sleep_request(uint16_t sender, const uint8_t *data, uint16_t len)
{
    /* one VM word: the guest stores SECS as an INT */
    const uint32_t seconds = (len >= DAVM_WORD_BYTES) ? (uint32_t)lew(data) : 0;
    if (seconds == 0) {                        /* no delay asked for: answer now */
        sleep_send_done(sender);
        return;
    }
    VMCtx *ctx = vm_mgr_get(sender);
    if (!ctx) return;                          /* the VM is gone already */
    pthread_mutex_lock(&g_timer_mtx);
    ctx->sleep_used   = 1;                     /* a repeat request replaces it */
    ctx->sleep_left   = seconds;
    ctx->sleep_due_ms = now_ms() + (uint64_t)seconds * 1000u;
    pthread_mutex_unlock(&g_timer_mtx);
}

/* One tick per second. The condvar is only there so a shutdown ends the wait at
 * once instead of up to a second later. */
static void *sleep_timer_thread(void *arg)
{
    (void)arg;
    /* One entry per VM the table can hold, so a tick can never lose an expiry
     * (the whole point of dropping the fixed table). */
    uint16_t *due = (uint16_t *)malloc((size_t)DAVM_MAX_VMS * sizeof *due);
    if (!due) return NULL;

    for (;;) {
        int n_due = 0;

        sleep_tick_wait();                     /* one second */
        const uint64_t now = now_ms();
        pthread_mutex_lock(&g_timer_mtx);
        if (g_timer_stop) {
            pthread_mutex_unlock(&g_timer_mtx);
            break;
        }
        for (int i = 0; i < vm_mgr_max_slots(); i++) {
            VMCtx *c = vm_mgr_at(i);
            if (!c || !c->used || !c->sleep_used) continue;
            if (c->sleep_left > 0) c->sleep_left--;
            /* Both conditions: the countdown is what the service promises, and the
             * deadline is what keeps a request from coming back early just because
             * it was registered just before a tick (measured: a 1 s request
             * answered after 0.46 s). */
            if (c->sleep_left == 0 && now >= c->sleep_due_ms) {
                due[n_due++] = (uint16_t)c->vm_id;
                c->sleep_used = 0;             /* clear before sending */
            }
        }
        pthread_mutex_unlock(&g_timer_mtx);

        for (int i = 0; i < n_due; i++) sleep_send_done(due[i]);
    }
    free(due);
    return NULL;
}

/* ---------- YIELD handshake (host-driven stop for migration) ----------
 * A running guest cannot be copied safely (its memory moves under the copy), and
 * a CPU VM started without a debugger ignores `pause`. So the host asks the guest
 * itself: post YIELD (msg 6) with a sequence number and wait for YIELD_ACK
 * (msg 7) echoing it. The guest runtime then waits in an IDLE loop until RESUME
 * (msg 8), which keeps its image still on every backend (see runtime.asm). */
static pthread_mutex_t g_yield_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_yield_cond = PTHREAD_COND_INITIALIZER;
static int g_yield_acked[DAVM_MAX_VMS];   /* last seq each VM acknowledged */
static int g_yield_holding[DAVM_MAX_VMS]; /* 1 = the guest sits in its yield loop */
static int g_yield_seq = 0;               /* host-side sequence counter */

static void yield_record_ack(uint16_t sender, const uint8_t *data, uint16_t len)
{
    if (sender >= DAVM_MAX_VMS)
        return;
    pthread_mutex_lock(&g_yield_mtx);
    g_yield_acked[sender] = (len >= DAVM_WORD_BYTES) ? (int)lew(data) : 0;  /* one word */
    g_yield_holding[sender] = 1;
    pthread_cond_broadcast(&g_yield_cond);
    pthread_mutex_unlock(&g_yield_mtx);
}

/* ---------- MEM host service (msg 11): FAR mappings and the data window ---
 * Every payload field is ONE 8-byte word, exactly like the SEND header, so a
 * guest can describe the whole message with one packed struct of INT fields and
 * the host reads the same bytes. (16-bit fields here were the last leftovers of
 * the old width and they only worked as long as both sides remembered the
 * packing; a DASIC STRUCT of UINT fields pads every field to 8 bytes.)
 *
 * MAP/UNMAP: [kind, dst_vm, dst_off, src_off, len] - 40 bytes. The SOURCE is
 * always the sender's own memory (see DAVM_MSG_ID_MEM in davm.h), so the host
 * never takes a claimed source id from the payload.
 * GROW: [kind, dst_vm, size] - 24 bytes, because there is nothing to move. It
 * is the ONLY way a window becomes bigger now (no instruction grows on demand),
 * the size is exact, and dst_vm must be 0 or the sender: a VM resizes its own
 * window only, while the host holds it parked.
 * The answer is 24 bytes [kind, status, field] delivered as an ordinary
 * message: field is dst_off for MAP/UNMAP and the resulting window size for
 * GROW. The sender should be sitting in IDLE waiting for it. */
#define MEM_REQ_HDR  (5 * DAVM_WORD_BYTES)
#define MEM_GROW_HDR (3 * DAVM_WORD_BYTES)

static void mem_reply(uint16_t vm_id, uint8_t kind, uint8_t status, uint64_t field)
{
    uint8_t d[3 * DAVM_WORD_BYTES];
    putwle(d + WL(0), kind);
    putwle(d + WL(1), status);
    putwle(d + WL(2), field);
    cluster_post_host_msg(vm_id, DAVM_MSG_ID_MEM, sizeof d, d);
}

/* GROW: make the sender's data window `size` bytes. The resize reallocs the
 * VM's buffer and moves its used stack, so the VM is parked first - the same
 * stop a debugger's pause takes, because a VM executing out of the block that
 * is about to be realloc'd is one instruction away from a stale pointer. A VM
 * a debugger already holds is left parked and is NOT resumed here. */
static uint8_t mem_grow(uint16_t sender, uint16_t dst_vm, uint64_t size)
{
    if (dst_vm != 0 && dst_vm != sender)
        return DAVM_MEM_BAD_REQ;          /* a VM resizes only ITS OWN window */
    VMCtx *ctx = vm_mgr_get(sender);
    if (!ctx || !ctx->used)
        return DAVM_MEM_NO_VM;
    if (size <= ctx->vm.mem_size)
        return DAVM_MEM_BAD_SIZE;         /* no shrink, and nothing to do */
    if (size > DAVM_MEM_LIMIT)
        return DAVM_MEM_BAD_SIZE;         /* DAVM_MEM_LIMIT is the only ceiling */

    const int parked = vm_park_for_service(ctx, 2000);
    if (parked < 0)
        return DAVM_MEM_BUSY;
    const uint64_t before = ctx->vm.mem_size;
    const int rc = davm_vm_resize(&ctx->vm, size);
    vm_unpark_after_service(ctx, parked);
    if (rc != 0)
        return DAVM_MEM_BAD_SIZE;
    fprintf(stderr, "[mem] vm=%u GROW: window %llu -> %llu bytes\n",
            sender, (unsigned long long)before, (unsigned long long)ctx->vm.mem_size);
    return DAVM_MEM_OK;
}

static void mem_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    if (len < MEM_GROW_HDR) {
        fprintf(stderr, "[mem] vm=%u short request (%u bytes)\n", sender, len);
        mem_reply(sender, len >= DAVM_WORD_BYTES ? (uint8_t)lew(d) : 0, DAVM_MEM_BAD_REQ, 0);
        return;
    }
    const uint8_t  kind = (uint8_t)lew(d + WL(0));
    const uint16_t dst_vm = (uint16_t)lew(d + WL(1));

    if (kind == DAVM_MEM_GROW) {
        const uint64_t size = lew(d + WL(2));
        const uint8_t  st = mem_grow(sender, dst_vm, size);
        VMCtx *ctx = vm_mgr_get(sender);
        /* the answer's third field is the window the VM really has now */
        const uint64_t now = (ctx && ctx->used) ? ctx->vm.mem_size : 0;
        fprintf(stderr, "[mem] vm=%u kind=%u GROW dst=%u size=%llu -> status %u (mem %llu)\n",
                sender, kind, dst_vm, (unsigned long long)size, st, (unsigned long long)now);
        mem_reply(sender, kind, st, now);
        return;
    }

    if (len < MEM_REQ_HDR) {
        fprintf(stderr, "[mem] vm=%u short request (%u bytes)\n", sender, len);
        mem_reply(sender, kind, DAVM_MEM_BAD_REQ, 0);
        return;
    }
    const uint16_t dst_off = (uint16_t)lew(d + WL(2));
    const uint16_t src_off = (uint16_t)lew(d + WL(3));
    const uint16_t n       = (uint16_t)lew(d + WL(4));

    uint8_t st;
    if (kind == DAVM_MEM_MAP)        st = far_map(sender, src_off, dst_vm, dst_off, n);
    else if (kind == DAVM_MEM_UNMAP) st = far_unmap(dst_vm, dst_off, n);
    else                             st = DAVM_MEM_BAD_REQ;

    fprintf(stderr, "[mem] vm=%u kind=%u dst=%u dst_off=%u src_off=%u len=%u -> status %u\n",
            sender, kind, dst_vm, dst_off, src_off, n, st);
    mem_reply(sender, kind, st, dst_off);
}

/* ---------- VM host service (msg 12): create a VM, then start it ------------
 * LOAD builds every resource the VM needs - the same cluster_start_file() the
 * command line uses, so memory, code image and the FAR section are all created -
 * but starts nothing. START launches it with cluster_launch_vm(), the entry the
 * debugger's `start` and the GPU scheduler already use. This service therefore
 * adds no step to the normal execution path: it only calls two entries that
 * existed.
 *
 * Only an id LOADed here may be STARTed. A VM has ONE owner thread, so starting
 * the same VM twice would race two threads over its state; the state table makes
 * that impossible, and it also refuses the ids of command-line VMs. */
#define VM_REQ_HDR  (2 * DAVM_WORD_BYTES)  /* kind | id/depth, then the LOAD path */
#define VM_PATH_MAX 255
/* The kinds this service answers. LOAD and START are the core's
 * (DAVM_VM_LOAD / DAVM_VM_START); SET SIZE belongs to the inbox that only a
 * scheduler-driven backend has, so it lives here with the service. The word
 * after the kind carries the requested depth / the VM to start.
 */
#define VM_SVC_SET_SIZE 3
/* GROUP LOAD: [kind][count][path...] - build `count` copies of one bin
 * with the loader LOAD uses, and answer with the FIRST id (they are handed out
 * in order). A 1024-tile grid is then one message, not 1024 round trips. */
#define VM_SVC_GROUP_LOAD 4
enum { VM_SVC_FREE = 0, VM_SVC_LOADED, VM_SVC_STARTED };
static uint8_t g_vm_svc[DAVM_MAX_VMS];   /* per VM id: state above */

static void vm_reply(uint16_t vm_id, uint8_t kind, uint8_t status, uint16_t about)
{
    uint8_t d[3 * DAVM_WORD_BYTES];
    putwle(d + WL(0), kind);
    putwle(d + WL(1), status);
    putwle(d + WL(2), about);
    cluster_post_host_msg(vm_id, DAVM_MSG_ID_VM, sizeof d, d);
}

/* Directory that a guest's RELATIVE LOAD path (msg 12) is resolved against.
 *
 * A control VM names its tiles ("life16_tile.bin") and the node would otherwise
 * open them in its own working directory, which has nothing to do with where the
 * operator's bins live. "Upload VM" sends the directory it picked the bin from,
 * so the control VM and the bins it LOADs stay next to each other no matter how
 * the node was started. Empty (the default, and what the command line and the
 * tests use) keeps the node's cwd. */
static char g_load_dir[VM_PATH_MAX + 1];

void cluster_set_load_dir(const char *dir)
{
    if (dir == NULL || dir[0] == '\0') {
        g_load_dir[0] = '\0';
        return;
    }
    snprintf(g_load_dir, sizeof g_load_dir, "%s", dir);
}

/* "C:\x", "C:/x", "\\host\share" or "/x": anything else is relative. */
static int path_is_absolute(const char *p)
{
    if (p[0] == '/' || p[0] == '\\') return 1;
    if (p[0] != '\0' && p[1] == ':') return 1;
    return 0;
}

static void vm_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    if (len < VM_REQ_HDR) {
        fprintf(stderr, "[vm] vm=%u short request (%u bytes)\n", sender, len);
        vm_reply(sender, len ? d[0] : 0, DAVM_VM_BAD_REQ, 0);
        return;
    }
    const uint8_t  kind = (uint8_t)lew(d + WL(0));
    const uint16_t id   = (uint16_t)lew(d + WL(1));
    uint8_t  st  = DAVM_VM_OK;
    uint16_t out = id;

    if (kind == DAVM_VM_LOAD) {
        char path[VM_PATH_MAX + 1];
        const uint16_t n = (uint16_t)(len - VM_REQ_HDR);
        /* The path is raw bytes: the message length is its bound, and an
         * embedded NUL would silently truncate it (never a valid file name). */
        if (n == 0 || n > VM_PATH_MAX || memchr(d + VM_REQ_HDR, 0, n) != NULL) {
            st = DAVM_VM_BAD_REQ;
        } else {
            memcpy(path, d + VM_REQ_HDR, n);
            path[n] = '\0';
            /* A relative path is the guest naming a sibling bin; look where the
             * uploaded bin came from, not in the node's cwd. */
            char full[sizeof g_load_dir + VM_PATH_MAX + 2];
            if (!path_is_absolute(path) && g_load_dir[0] != '\0')
                snprintf(full, sizeof full, "%s/%s", g_load_dir, path);
            else
                snprintf(full, sizeof full, "%s", path);
            int new_id = 0;
            if (cluster_start_file(full, 1, 0, 0, &new_id) != 0) {
                st = DAVM_VM_BAD_PATH;
            } else {
                g_vm_svc[new_id] = VM_SVC_LOADED;
                out = (uint16_t)new_id;
            }
        }
    } else if (kind == VM_SVC_GROUP_LOAD) {
        /* Same loader as LOAD, `count` times. Every id is marked LOADED, or
         * START would refuse the tiles this request just built. */
        char path[VM_PATH_MAX + 1];
        const uint16_t n = (uint16_t)(len - VM_REQ_HDR);
        static int ids[DAVM_MAX_VMS];
        if (id < 1 || n == 0 || n > VM_PATH_MAX ||
            memchr(d + VM_REQ_HDR, 0, n) != NULL) {
            st = DAVM_VM_BAD_REQ;
        } else {
            memcpy(path, d + VM_REQ_HDR, n);
            path[n] = '\0';
            char full[sizeof g_load_dir + VM_PATH_MAX + 2];
            if (!path_is_absolute(path) && g_load_dir[0] != '\0')
                snprintf(full, sizeof full, "%s/%s", g_load_dir, path);
            else
                snprintf(full, sizeof full, "%s", path);
            const int count = (int)id;
            if (cluster_start_file(full, count, 0, 0, ids) != 0) {
                st = DAVM_VM_BAD_PATH;
            } else {
                for (int i = 0; i < count; i++) g_vm_svc[ids[i]] = VM_SVC_LOADED;
                out = (uint16_t)ids[0];
                fprintf(stderr, "[vm] group load: %d x %s -> vms %u..%u\n",
                        count, full, (unsigned)ids[0],
                        (unsigned)ids[count - 1]);
            }
        }
    } else if (kind == DAVM_VM_START) {
        if (id < DAVM_VM_ID_FIRST_USER || id >= DAVM_MAX_VMS ||
            g_vm_svc[id] != VM_SVC_LOADED || !g_vms[id].used) {
            st = DAVM_VM_NO_VM;
        } else if (cluster_launch_vm((int)id) != 0) {
            st = DAVM_VM_NO_RES;
        } else {
            g_vm_svc[id] = VM_SVC_STARTED;
        }
    } else if (kind == VM_SVC_SET_SIZE) {
        /* SET SIZE: the sender resizes its OWN inbox. A 1024-tile message
         * barrier has a 1024-wide fan-in, so the control VM asks for room for
         * all of it up front instead of losing the tail. */
        const uint16_t depth = id;
        int granted = -1;
        if (depth < 1) {
            st = DAVM_VM_BAD_REQ;
        } else if (!(vm_exec_caps() & VM_EXEC_CAP_INBOX) ||
                   vm_exec()->inbox_depth == NULL) {
            st = DAVM_VM_NO_RES;
        } else if ((granted = vm_exec()->inbox_depth(vm_mgr_get(sender), depth)) < 0) {
            st = DAVM_VM_NO_RES;
        } else {
            out = (uint16_t)granted;
        }
    } else {
        st = DAVM_VM_BAD_REQ;
    }

    fprintf(stderr, "[vm] vm=%u kind=%u id=%u len=%u -> status %u (vm %u)\n",
            sender, kind, id, len, st, out);
    vm_reply(sender, kind, st, out);
}

/* ---------- FILE host service (msg 14): the VM's view of the filesystem ----
 * One message id, a kind byte per operation; the payload layouts are documented
 * in davm.h beside the other services. The file work itself lives in
 * file_service.c, which knows nothing about VMCtx: it is handed the VM id and a
 * pair of callbacks into that VM's data window (READ copies the bytes it read
 * there, WRITE copies them from there), so the Intel GPU node - which compiles
 * this same runtime - gets the service without a second implementation.
 *
 * The sender id is the only identity the service trusts: a handle is bound to
 * the VM that opened it, and a request presenting another VM's handle is
 * refused. Handles die with their VM (vm_res_release / vm_ctx_mark_halted). */
static char g_file_root[512];

/* Stall diagnostics (see watch_thread): counted on the host service thread. */
static volatile uint32_t g_fs_seen;      /* FILE requests dispatched */
static volatile uint32_t g_fs_posted;    /* FILE answers queued back to the VM */
static volatile uint32_t g_fs_kind;      /* kind of the last request */
static volatile uint32_t g_fs_lastreq;   /* its request id */

/* Root directory every guest path is resolved against; NULL/"" keeps the
 * environment's DAVM_FILE_ROOT (or the node's working directory). */
void cluster_set_file_root(const char *dir)
{
    if (dir == NULL || dir[0] == '\0') { g_file_root[0] = '\0'; return; }
    snprintf(g_file_root, sizeof g_file_root, "%s", dir);
}

static int fs_mem_read(void *user, uint32_t off, void *dst, uint32_t len)
{
    VMCtx *ctx = (VMCtx *)user;
    if (!ctx || !ctx->vm.mem) return -1;
    if ((uint64_t)off + (uint64_t)len > (uint64_t)ctx->vm.mem_size) return -1;
    memcpy(dst, ctx->vm.mem + off, len);
    return 0;
}

static int fs_mem_write(void *user, uint32_t off, const void *src, uint32_t len)
{
    VMCtx *ctx = (VMCtx *)user;
    if (!ctx || !ctx->vm.mem) return -1;
    if ((uint64_t)off + (uint64_t)len > (uint64_t)ctx->vm.mem_size) return -1;
    memcpy(ctx->vm.mem + off, src, len);
    return 0;
}

/* ---------- the FILE imports (ABI 65..74) ---------------------------------
 * file.dasic calls these instead of sending message 14: the operation runs in
 * the guest's own thread, so the bytes move straight between the file and the
 * guest's data window - no wire struct in the guest, no request id, no IDLE, no
 * interrupt. file_service_call() packs the arguments into the layout
 * file_service_request() reads, so both entry points are one implementation.
 *
 * A call answers its status (one word); handle, size and count land in the
 * guest's OUT record - four words in this order: status, handle, size, count.
 */
#define FS_IMP_PATH_MAX 2048

static int fs_imp_mem(DAVM *vm, FileSvcMem *mem)
{
    VMCtx *ctx = vm ? (VMCtx *)vm->host_ctx : NULL;
    memset(mem, 0, sizeof *mem);
    if (!ctx || !ctx->used || !ctx->vm.mem) return -1;
    mem->user  = ctx;
    mem->size  = ctx->vm.mem_size;
    mem->read  = fs_mem_read;
    mem->write = fs_mem_write;
    return 0;
}

static davm_word_t fs_imp_run(DAVM *vm, uint32_t kind, uint32_t handle, uint64_t off,
                              uint32_t len, uint32_t vmo, uint32_t mode,
                              davm_word_t path_at, davm_word_t path_len,
                              davm_word_t out_at, davm_word_t block_at)
{
    FileSvcMem mem;
    FileSvcOut o;
    uint8_t    pbuf[FS_IMP_PATH_MAX + 1];
    uint32_t   pn = 0;
    int        ready = 1;
    VMCtx     *ctx;

    o.status = DAVM_FILE_ERR_IO;
    o.handle = handle;
    o.size   = 0;
    o.count  = 0;

    /* A VM that already went away has no window to answer into. */
    if (fs_imp_mem(vm, &mem) != 0) return (davm_word_t)DAVM_FILE_ERR_IO;
    ctx = (VMCtx *)mem.user;

    if (path_len) {
        if (path_len > FS_IMP_PATH_MAX) {
            o.status = DAVM_FILE_ERR_TOO_LARGE;
            ready = 0;
        } else if (mem.read(mem.user, (uint32_t)path_at, pbuf, (uint32_t)path_len) != 0) {
            o.status = DAVM_FILE_ERR_RANGE;
            ready = 0;
        } else {
            pn = (uint32_t)path_len;
            pbuf[pn] = 0;
        }
    }

    if (ready) {
        file_service_call((uint16_t)ctx->vm_id, kind, handle, off, len, vmo, mode,
                          pn ? pbuf : NULL, (uint16_t)pn, &mem, &o);
    }

    /* The same host-side line the message path prints: with DAVM_FILE_LOG set it
     * is the evidence that the service branch ran (a guest print only proves the
     * answer arrived). req is 0 - an import has no request id. */
    static int file_log = -1;
    if (file_log < 0) file_log = (getenv("DAVM_FILE_LOG") != NULL) ? 1 : 0;
    if (file_log)
        fprintf(stderr, "[file] vm=%u kind=%u req=0 handle=%u off=%llu len=%u "
                        "-> status %u (n=%u size=%llu)\n",
                (unsigned)ctx->vm_id, (unsigned)kind, (unsigned)o.handle,
                (unsigned long long)off, (unsigned)len, (unsigned)o.status,
                (unsigned)o.count, (unsigned long long)o.size);

    uint8_t w[4 * DAVM_WORD_BYTES];
    putwle(w + WL(0), o.status);
    putwle(w + WL(1), o.handle);
    putwle(w + WL(2), o.size);
    putwle(w + WL(3), o.count);
    mem.write(mem.user, (uint32_t)out_at, w, sizeof w);
    /* A wide result (signature "W" in davm_imports.h) is the value the
     * caller reserved a block for: the position/length, LOW word first. */
    if (block_at != 0) davm_imp_set64(vm, block_at, o.size);
    return (davm_word_t)o.status;
}

static davm_word_t imp_file_open(DAVM *vm, const davm_word_t *a)
{   /* (PATH, PATH-LEN, MODE, OUT) */
    return fs_imp_run(vm, DAVM_FILE_OPEN, 0, 0, 0, 0, (uint32_t)a[2], a[0], a[1], a[3], 0);
}

/* The word that follows a 64-bit parameter at `at`: 2 words at VM_SIZE=32, 1 at
 * 64 (davm_imports.h says which entries carry one). */
#define FILE_ARG_AFTER64(at) ((at) + 64 / DAVM_WORD_BITS)

static davm_word_t imp_file_read(DAVM *vm, const davm_word_t *a)
{   /* (HANDLE, OFFSET:64, LEN, VM-OFFSET, OUT) */
    return fs_imp_run(vm, DAVM_FILE_READ, (uint32_t)a[0], davm_imp_arg64(a, 1),
                      (uint32_t)a[FILE_ARG_AFTER64(1)], (uint32_t)a[FILE_ARG_AFTER64(1) + 1],
                      0, 0, 0, a[FILE_ARG_AFTER64(1) + 2], 0);
}

static davm_word_t imp_file_write(DAVM *vm, const davm_word_t *a)
{   /* (HANDLE, OFFSET:64, LEN, VM-OFFSET, OUT) */
    return fs_imp_run(vm, DAVM_FILE_WRITE, (uint32_t)a[0], davm_imp_arg64(a, 1),
                      (uint32_t)a[FILE_ARG_AFTER64(1)], (uint32_t)a[FILE_ARG_AFTER64(1) + 1],
                      0, 0, 0, a[FILE_ARG_AFTER64(1) + 2], 0);
}

static davm_word_t imp_file_seek(DAVM *vm, const davm_word_t *a)
{   /* (OUT:64, HANDLE, OFFSET:64, ORIGIN, OUT) - the FIRST word is the caller's
     * result block (sig "WIWII"), OFFSET is signed */
    return fs_imp_run(vm, DAVM_FILE_SEEK, (uint32_t)a[1], davm_imp_arg64(a, 2),
                      0, 0, (uint32_t)a[FILE_ARG_AFTER64(2)], 0, 0,
                      a[FILE_ARG_AFTER64(2) + 1], a[0]);
}

static davm_word_t imp_file_close(DAVM *vm, const davm_word_t *a)
{   /* (HANDLE, OUT) */
    return fs_imp_run(vm, DAVM_FILE_CLOSE, (uint32_t)a[0], 0, 0, 0, 0, 0, 0, a[1], 0);
}

static davm_word_t imp_file_flush(DAVM *vm, const davm_word_t *a)
{   /* (HANDLE, OUT) */
    return fs_imp_run(vm, DAVM_FILE_FLUSH, (uint32_t)a[0], 0, 0, 0, 0, 0, 0, a[1], 0);
}

static davm_word_t imp_file_truncate(DAVM *vm, const davm_word_t *a)
{   /* (HANDLE, SIZE:64, OUT) - the new length */
    return fs_imp_run(vm, DAVM_FILE_TRUNCATE, (uint32_t)a[0], davm_imp_arg64(a, 1),
                      0, 0, 0, 0, 0, a[FILE_ARG_AFTER64(1)], 0);
}

static davm_word_t imp_file_stat(DAVM *vm, const davm_word_t *a)
{   /* (PATH, PATH-LEN, OUT) */
    return fs_imp_run(vm, DAVM_FILE_STAT, 0, 0, 0, 0, 0, a[0], a[1], a[2], 0);
}

static davm_word_t imp_file_delete(DAVM *vm, const davm_word_t *a)
{   /* (PATH, PATH-LEN, OUT) */
    return fs_imp_run(vm, DAVM_FILE_DELETE, 0, 0, 0, 0, 0, a[0], a[1], a[2], 0);
}

static davm_word_t imp_file_mkdir(DAVM *vm, const davm_word_t *a)
{   /* (PATH, PATH-LEN, OUT) */
    return fs_imp_run(vm, DAVM_FILE_MKDIR, 0, 0, 0, 0, 0, a[0], a[1], a[2], 0);
}

static davm_word_t imp_file_rename(DAVM *vm, const davm_word_t *a)
{   /* (PATH, PATH-LEN, OUT) - PATH is [len1][from][len2][to] */
    return fs_imp_run(vm, DAVM_FILE_RENAME, 0, 0, 0, 0, 0, a[0], a[1], a[2], 0);
}

/* Slots 65..74 of the node's table. Called once, from cluster_init(), before
 * the first VM exists - the table every VM points at is filled in place. */
static void fs_install_imports(void)
{
    platform_import_set(DAVM_IMP_FILE_SVC_OPEN,   "FILE-SVC-OPEN",   4, imp_file_open);
    platform_import_set(DAVM_IMP_FILE_SVC_READ,   "FILE-SVC-READ",
                        davm_imp_words(DAVM_SIG_FILE_SVC_READ),  imp_file_read);
    platform_import_set(DAVM_IMP_FILE_SVC_WRITE,  "FILE-SVC-WRITE",
                        davm_imp_words(DAVM_SIG_FILE_SVC_WRITE), imp_file_write);
    platform_import_set(DAVM_IMP_FILE_SVC_SEEK,   "FILE-SVC-SEEK",
                        davm_imp_words(DAVM_SIG_FILE_SVC_SEEK),  imp_file_seek);
    platform_import_set(DAVM_IMP_FILE_SVC_CLOSE,  "FILE-SVC-CLOSE",  2, imp_file_close);
    platform_import_set(DAVM_IMP_FILE_SVC_FLUSH,  "FILE-SVC-FLUSH",  2, imp_file_flush);
    platform_import_set(DAVM_IMP_FILE_SVC_STAT,   "FILE-SVC-STAT",   3, imp_file_stat);
    platform_import_set(DAVM_IMP_FILE_SVC_DELETE, "FILE-SVC-DELETE", 3, imp_file_delete);
    platform_import_set(DAVM_IMP_FILE_SVC_MKDIR,  "FILE-SVC-MKDIR",  3, imp_file_mkdir);
    platform_import_set(DAVM_IMP_FILE_SVC_RENAME, "FILE-SVC-RENAME", 3, imp_file_rename);
    platform_import_set(DAVM_IMP_FILE_SVC_TRUNCATE, "FILE-SVC-TRUNCATE",
                        davm_imp_words(DAVM_SIG_FILE_SVC_TRUNCATE), imp_file_truncate);
}

static void file_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    uint8_t    out[DAVM_FILE_HDR_RSP];
    VMCtx     *ctx = vm_mgr_get(sender);
    FileSvcMem mem;

    /* Stall watchdog counters: what the host saw, and what it answered. A stall
     * with seen == posted means the answer left the service; seen > posted means
     * the host never returned from a request. */
    g_fs_seen++;
    if (len >= DAVM_FILE_HDR_REQ) {
        g_fs_kind = (uint32_t)lew(d + WL(0));
        g_fs_lastreq = (uint32_t)lew(d + WL(3));    /* request_id, one word */
    }

    /* A VM that has already gone (or never existed) gets no window: READ and
     * WRITE then answer RANGE rather than touching a freed buffer. */
    mem.user  = NULL;
    mem.size  = 0;
    mem.read  = NULL;
    mem.write = NULL;
    if (ctx && ctx->used && ctx->vm.mem) {
        mem.user  = ctx;
        mem.size  = ctx->vm.mem_size;
        mem.read  = fs_mem_read;
        mem.write = fs_mem_write;
    }

    size_t n = file_service_request(sender, d, len, &mem, out, sizeof out);
    if (n == 0) {
        /* Never leave a guest waiting: an unanswered request is a frozen VM, and
         * the service is the only thing that can answer it. */
        const uint8_t  ek  = len >= 1 ? d[0] : 0;
        const uint64_t eq  = len >= DAVM_FILE_HDR_REQ ? lew(d + WL(3)) : 0;  /* request_id */
        const uint64_t eh  = len >= DAVM_FILE_HDR_REQ ? lew(d + WL(4)) : 0;  /* handle */
        memset(out, 0, DAVM_FILE_HDR_RSP);
        /* kind, flags, status, request_id, handle - one word each (davm.h). */
        putwle(out + WL(0), ek);
        putwle(out + WL(2), DAVM_FILE_ERR_BAD_REQ);
        for (int i = 0; i < DAVM_WORD_BYTES; i++) {
            out[WL(3) + i] = (uint8_t)(eq >> (8 * i));
            out[WL(4) + i] = (uint8_t)(eh >> (8 * i));
        }
        n = DAVM_FILE_HDR_RSP;
    }

    /* The HOST's own line: a guest print only proves the answer arrived, this
     * proves the service branch ran and what it decided. Opt-in: one line per
     * guest file op is thousands of lines (and a big slowdown) in a training
     * run, so it only prints when DAVM_FILE_LOG is set. */
    static int file_log = -1;
    if (file_log < 0) file_log = (getenv("DAVM_FILE_LOG") != NULL) ? 1 : 0;
    if (file_log && len >= DAVM_FILE_HDR_REQ)
        fprintf(stderr, "[file] vm=%u kind=%u req=%u handle=%u off=%llu len=%u "
                        "-> status %u (n=%u size=%llu)\n",
                sender, (unsigned)lew(d + WL(0)), (unsigned)lew(d + WL(3)), (unsigned)lew(d + WL(4)),
                (unsigned long long)lew(d + WL(5)), (unsigned)lew(d + WL(6)),
                (unsigned)lew(out + WL(2)), (unsigned)lew(out + WL(6)),
                (unsigned long long)lew(out + WL(5)));
    else if (file_log)
        fprintf(stderr, "[file] vm=%u short request (%u bytes) -> status %u\n",
                sender, len, (unsigned)lew(out + WL(2)));

    cluster_post_host_msg(sender, DAVM_MSG_ID_FILE, (uint16_t)n, out);
    g_fs_posted++;
}

#ifdef DAVM_GEMM
/* ---------- GEMM host service (msg 15): the matrix service ---------------- */
#include "gemm_service.h"

static void gemm_request(uint16_t sender, const uint8_t *d, uint16_t len)
{
    uint8_t  out[DAVM_GEMM_HDR];
    VMCtx   *ctx = vm_mgr_get(sender);
    GemmSvcMem mem;
    mem.user  = NULL;
    mem.size  = 0;
    mem.read  = NULL;
    mem.write = NULL;
    if (ctx && ctx->used && ctx->vm.mem) {
        mem.user  = ctx;
        mem.size  = ctx->vm.mem_size;
        mem.read  = fs_mem_read;
        mem.write = fs_mem_write;
    }
    size_t n = gemm_service_request(sender, d, len, &mem, out, sizeof out);
    if (n == 0) {
        memset(out, 0, sizeof out);
        /* kind and status are the first two words (gemm_service.h). */
        out[0] = len >= 1 ? d[0] : 0;
        out[8] = DAVM_GEMM_ERR_BAD;
        n = DAVM_GEMM_RSP_HDR;
    }
    cluster_post_host_msg(sender, DAVM_MSG_ID_GEMM, (uint16_t)n, out);
}
#endif

/* Optional host sink: an embedding host (the Godot GDExtension) answers the
 * message ids it owns before the CLI switch runs. It is asked FIRST, for every
 * message, and its answer decides:
 *   >0  - the sink produced `ret` bytes for `out`; they go back to the sender
 *         as a message of the same id (no case below runs);
 *    0  - consumed, no reply;
 *   -1  - the sink does not own this id: fall through to the switch below.
 * The sink runs on the host thread, so it may not touch host UI objects - it
 * stores what it must and the embedding thread drains it. */
static DavmHostSink g_host_sink;

void cluster_set_host_sink(DavmHostSink fn)
{
    g_host_sink = fn;
}

/* UI mode keeps the node's single Qt stack for the guest's window; the board
 * canvas services answer nothing instead of opening a second one. Logged once,
 * the first time it happens - a repeated line per dot would bury the log. */
static void host_refuse_in_ui_mode(const char *what)
{
    static int told = 0;
    if (told) return;
    told = 1;
    fprintf(stderr, "[host] %s refused: this node runs a UI window "
                    "(one Qt stack per process; PIXEL/DISPLAY are off in UI mode)\n", what);
}

static void host_dispatch(const HostMsg *m)
{
    if (g_host_sink) {
        uint8_t out[DAVM_MSG_MAX_BYTES];
        int r = g_host_sink((uint16_t)m->sender, m->msg_id, m->data, m->len,
                            out, (uint16_t)sizeof out);
        if (r >= 0) {
            if (r > 0)
                cluster_post_host_msg((uint16_t)m->sender, m->msg_id, (uint16_t)r, out);
            return;
        }
    }
    switch (m->msg_id) {
    case DAVM_MSG_ID_PIXEL:
        /* UI mode: the process has one Qt stack and the guest's window owns it.
         * Refused (not queued) so a program cannot end up with two windows. */
        if (davm_ui_active()) { host_refuse_in_ui_mode("PIXEL"); break; }
        /* Three VM words: 24 bytes in a 64-bit build, 12 at 32, 6 at 16. */
        if (m->len >= 3 * DAVM_WORD_BYTES)
            host_pixel((uint16_t)lew(m->data + WL(0)), (uint16_t)lew(m->data + WL(1)),
                       (uint16_t)lew(m->data + WL(2)));
        else
            fprintf(stderr, "[host] PIXEL needs three VM words (%d bytes), got %u\n",
                    3 * DAVM_WORD_BYTES, m->len);
        break;
    case DAVM_MSG_ID_PIXEL_FLUSH:
        if (davm_ui_active()) { host_refuse_in_ui_mode("PIXEL_FLUSH"); break; }
        davm_display_present();          /* SHOW: put the queued dots up now */
        break;
    case DAVM_MSG_ID_DISPLAY:
        if (davm_ui_active()) { host_refuse_in_ui_mode("DISPLAY"); break; }
        /* kind u8, then w u16, h u16. Only SETMODE (kind 1) exists today. */
        if (m->len >= 5 && m->data[0] == 1)
            davm_display_setmode(le16(m->data + 1), le16(m->data + 3));
        else
            fprintf(stderr, "[host] DISPLAY needs kind 1 + w/h, got %u bytes\n", m->len);
        break;
    case DAVM_MSG_ID_PRINT:
        host_print(m->data, m->len);
        break;
    case DAVM_MSG_ID_INPUT:
        host_input(m->sender);
        break;
    case DAVM_MSG_ID_SLEEP:
        sleep_request(m->sender, m->data, m->len);
        break;
    case DAVM_MSG_ID_YIELD_ACK:
        yield_record_ack(m->sender, m->data, m->len);
        break;
    case DAVM_MSG_ID_UDP:
        if (m->len < UDP_HDR) {
            fprintf(stderr, "[udp] vm=%u short request (%u bytes)\n", m->sender, m->len);
            break;
        }
        if (m->data[0] == DAVM_UDP_SEND)
            udp_send_request(m->sender, m->data, m->len);
        else if (m->data[0] == DAVM_UDP_LISTEN)
            udp_listen_request(m->sender, m->data, m->len);
        else if (m->data[0] == DAVM_UDP_REQUEST)
            udp_request(m->sender, m->data, m->len);
        else
            fprintf(stderr, "[udp] vm=%u unknown type %u\n", m->sender, m->data[0]);
        break;
    case DAVM_MSG_ID_MEM:
        mem_request(m->sender, m->data, m->len);
        break;
    case DAVM_MSG_ID_VM:
        vm_request(m->sender, m->data, m->len);
        break;
    case DAVM_MSG_ID_FILE:
        file_request(m->sender, m->data, m->len);
        break;
#ifdef DAVM_GEMM
    case DAVM_MSG_ID_GEMM:
        gemm_request(m->sender, m->data, m->len);
        break;
#endif
    default:
        fprintf(stderr, "[host] unknown msg_id %u from VM %u\n", m->msg_id, m->sender);
        break;
    }
}

static pthread_t  g_host_tid;
static int        g_host_started = 0;

static void *host_thread(void *arg)
{
    (void)arg;
    for (;;) {
        host_output_flush();   /* nothing left to print right now: flush the tail */
        pthread_mutex_lock(&g_host_mtx);
        while (!g_host_head && !g_host_stop)
            pthread_cond_wait(&g_host_cond, &g_host_mtx);
        if (!g_host_head && g_host_stop) {
            pthread_mutex_unlock(&g_host_mtx);
            host_output_flush();      /* final partial line (see host_print) */
            break;
        }
        HostMsg *m = g_host_head;
        g_host_head = m->next;
        if (!g_host_head) g_host_tail = NULL;
        pthread_mutex_unlock(&g_host_mtx);
        host_dispatch(m);
        free(m);
    }
    return NULL;
}

/* One routing trace per message is a debug aid, not runtime output: a drawing
 * guest sends tens of thousands of messages a second, and a line each was enough
 * to keep every reader of this stderr (the cluster manager included) spinning.
 * Set DAVM_ROUTE_LOG=1 to get them back. */
static int route_log_on(void)
{
    static int on = -1;
    if (on < 0) on = (getenv("DAVM_ROUTE_LOG") != NULL) ? 1 : 0;
    return on;
}

/* 统一消息路由：target 可为广播(0) / Host(1) / 普通 VM(256+)。 */
static void route_message(VMCtx *from, uint16_t target, uint16_t msg_id,
                          uint16_t msg_len, const uint8_t *data, uint16_t sender)
{
    if (route_log_on())
        fprintf(stderr, "[route] sender=%u target=%u id=%u len=%u\n",
                sender, target, msg_id, msg_len);
    if (target == DAVM_VM_ID_HOST) {
        host_enqueue(sender, msg_id, msg_len, data);
        return;
    }
    if (target == DAVM_VM_ID_BROADCAST) {
        /* 投递给除发送者外的所有普通 VM（每个 VM 恰好一份，不重复投递） */
        for (int i = 0; i < g_n_vms; i++) {
            VMCtx *c = VM_SLOT(DAVM_VM_ID_FIRST_USER + i);
            if (c == from) continue;
            msg_enqueue(c, sender, msg_id, msg_len, data);
        }
        return;
    }
    VMCtx *to = vm_mgr_get(target);
    if (!to) {
        fprintf(stderr, "[send] invalid target_vm_id %u (host=1, user>=%d)\n",
                target, DAVM_VM_ID_FIRST_USER);
        return;
    }
    msg_enqueue(to, sender, msg_id, msg_len, data);
}

/* Public entry for the Intel GPU scheduler: a message produced in-kernel (SEND)
 * that only the host can service. Same routing as a CPU VM's SEND, with no
 * sending VMCtx (the sender is identified by its VM id). */
void cluster_route_from_device(uint16_t sender, uint16_t target, uint16_t msg_id,
                               uint16_t msg_len, const uint8_t *data)
{
    route_message(NULL, target, msg_id, msg_len, data, sender);
}

/* Pop one pending host->VM message. The GPU backend drives its VMs inside the
 * kernel, so the ordinary davm_poll_interrupt path never runs for them; the
 * scheduler drains the same queue through this and feeds it to the device. */
/* Is a host->VM message waiting? A scheduler-driven backend checks this before
 * relaunching a VM that is waiting in IDLE; it must not consume the message. */
int cluster_has_host_msg(uint16_t vm_id)
{
    VMCtx *ctx = vm_mgr_get(vm_id);
    if (!ctx)
        return 0;
    pthread_mutex_lock(&ctx->mtx);
    const int has = ctx->queue_head != NULL;
    pthread_mutex_unlock(&ctx->mtx);
    return has;
}

/* The IDLE wake latch, for a scheduler-driven backend: 1 when a message was
 * dequeued since the last call. See the comment in debug.h - the guest's wait
 * loop checks its own flag, the VM may dispatch a message between that check
 * and IDLE, and a backend that parks on "queue empty" would then sleep for
 * ever. The CPU backend consumes the latch in davm_idle(); the GPU scheduler
 * consumes it before parking. */
int cluster_take_wake(VMCtx *ctx)
{
    if (!ctx)
        return 0;
    pthread_mutex_lock(&ctx->mtx);
    const int woke = ctx->wake_latch;
    ctx->wake_latch = 0;
    pthread_mutex_unlock(&ctx->mtx);
    return woke;
}

int cluster_take_host_msg(uint16_t vm_id, uint16_t *sender, uint16_t *msg_id,
                          uint16_t *msg_len, uint8_t *data)
{
    VMCtx *ctx = vm_mgr_get(vm_id);
    if (!ctx)
        return -1;

    Msg *m = msg_dequeue(ctx);
    if (!m)
        return -1;

    if (sender) *sender = m->sender;
    if (msg_id) *msg_id = m->msg_id;
    uint16_t n = m->msg_len;
    if (n > DAVM_MSG_MAX_BYTES) n = DAVM_MSG_MAX_BYTES;
    if (msg_len) *msg_len = n;
    if (data) memcpy(data, m->data, n);
    free(m);
    return 0;
}

/* Queue one host->VM message (the caller does not own a VMCtx). Used by the
 * migration stop handshake and by a destination's RESUME. */
void cluster_post_host_msg(uint16_t vm_id, uint16_t msg_id, uint16_t len, const uint8_t *data)
{
    route_message(NULL, vm_id, msg_id, len, data, DAVM_VM_ID_HOST);
}

/* Ask a running guest to stop and wait for it to say it has (msg 6 -> msg 7).
 * Returns 0 when the guest acknowledged the sequence number we sent, -1 on
 * timeout or when the guest runtime has no YIELD handler (an old/raw image),
 * in which case the caller must fall back to a debugger park. */
int cluster_yield_vm(uint16_t vm_id, int timeout_ms)
{
    if (!vm_mgr_get(vm_id))
        return -1;
    pthread_mutex_lock(&g_yield_mtx);
    const int seq = ++g_yield_seq;
    g_yield_acked[vm_id] = 0;
    g_yield_holding[vm_id] = 0;
    pthread_mutex_unlock(&g_yield_mtx);

    const uint8_t data[2] = { (uint8_t)(seq & 0xFF), (uint8_t)((seq >> 8) & 0xFF) };
    cluster_post_host_msg(vm_id, DAVM_MSG_ID_YIELD, 2, data);

    /* Poll instead of a timed wait: the Windows/MSVC build of this file has no
     * POSIX timed-wait (see the sleep timer above), and a 2 ms tick is far below
     * anything the handshake cares about. */
    const uint64_t deadline = now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        pthread_mutex_lock(&g_yield_mtx);
        const int acked = (g_yield_acked[vm_id] == seq);
        pthread_mutex_unlock(&g_yield_mtx);
        if (acked)
            return 0;
        if (now_ms() >= deadline)
            return -1;
        yield_tick_wait();
    }
}

/* Wake a guest that is sitting in its yield loop: RESUME (msg 8). Only a HELD
 * guest may be sent this - a message delivered to a running guest would clobber A
 * mid-computation (the interrupt dispatch puts msg_id into A). Returns 1 when a
 * RESUME was queued, 0 when the guest was not holding (nothing to do). */
int cluster_vm_resume(uint16_t vm_id)
{
    if (vm_id >= DAVM_MAX_VMS)
        return 0;
    pthread_mutex_lock(&g_yield_mtx);
    const int holding = g_yield_holding[vm_id];
    g_yield_holding[vm_id] = 0;
    pthread_mutex_unlock(&g_yield_mtx);
    if (!holding)
        return 0;
    cluster_post_host_msg(vm_id, DAVM_MSG_ID_RESUME, 0, NULL);
    return 1;
}

/* The destination of a migration learns from the image whether its guest is
 * waiting for RESUME (the source yielded it before the copy). */
void cluster_mark_yielded(uint16_t vm_id, int yielded)
{
    if (vm_id >= DAVM_MAX_VMS)
        return;
    pthread_mutex_lock(&g_yield_mtx);
    g_yield_holding[vm_id] = yielded ? 1 : 0;
    pthread_mutex_unlock(&g_yield_mtx);
}

/* ---------- SEND instruction hook ---------- */

/* The FILE service fast path. A file request is answered entirely inside the
 * host - no other VM is involved - so it does not need the host thread, the
 * queue node or the condvar wake: executing it here, in the VM's own thread,
 * puts the answer in the guest's message queue before SEND even returns and the
 * guest's wait loop then sees it on its next poll. Same message id, same wire
 * format, same reply; only the thread that does the work changes.
 *
 * DAVM_FILE_INLINE=0 selects the queued path (the host thread) again; the A/B
 * numbers are in docs/HOST-MESSAGE-LATENCY.md. */
static int fs_inline_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DAVM_FILE_INLINE");
        on = (e && e[0] == '0') ? 0 : 1;
    }
    return on;
}

/* Strong definition of the core's weak davm_msg_send: the core already copied the
 * message block out, so this only routes it through the cluster (host service,
 * single VM, broadcast). */
int davm_msg_send(DAVM *vm, uint16_t target, uint16_t msg_id, uint16_t len, const uint8_t *data)
{
    VMCtx *from = (VMCtx *)vm->host_ctx;
    uint16_t sender = from ? (uint16_t)from->vm_id : 0;

    if (from && target == DAVM_VM_ID_HOST && msg_id == DAVM_MSG_ID_FILE && fs_inline_on()) {
        file_request(sender, data, len);
        return 1;
    }
    route_message(from, target, msg_id, len, data, sender);
    return 1;
}

/* ---------- 中断原语（强定义，覆盖 vm.c 的 weak 版本） ---------- */

/* 轮询本 VM 消息队列：有消息则复制到 vm->msg_data 并返回 msg_id，否则 -1 */
int davm_poll_interrupt(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (!ctx) {
        __atomic_fetch_and(&vm->host_ev, ~(uint32_t)DAVM_EV_MSG, __ATOMIC_RELEASE);
        return -1;
    }
    /* The hot path: one volatile load. Taking ctx->mtx here (every instruction,
     * on a mutex the sender also takes) measured 38 ns of the ~100 ns an
     * instruction cost - by far the biggest per-instruction overhead. */
    if (!ctx->has_msg) return -1;
    Msg *m = msg_dequeue(ctx);
    if (!m) return -1;
    vm->msg_sender = m->sender;
    vm->msg_id  = m->msg_id;
    vm->msg_len = (m->msg_len > DAVM_MSG_MAX_BYTES) ? DAVM_MSG_MAX_BYTES : m->msg_len;
    memcpy(vm->msg_data, m->data, vm->msg_len);
    int id = (int)m->msg_id;
    free(m);
    return id;
}

/* IDLE：空队列则睡眠等待消息（省 CPU），消息到达被唤醒。
 * A pause/halt request and a remove must also break the wait: a guest sleeping in
 * SLEEP/INPUT has no message coming, and a flag-only pause would stay unhonoured
 * until the timer fired (or forever). The checkpoint after IDLE then parks it. */
void davm_idle(DAVM *vm)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    /* A thread has no message queue of its own (messages arrive as interrupts,
     * and only the VM's own context takes those), so IDLE there is a yield: it
     * must never park on the VM's queue and swallow the VM's wakeup. */
    if (vm->thread_owner) { THR_IDLE_YIELD(); return; }
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mtx);
    ctx->idle_since = now_ms();
    /* A message that the per-instruction poll already took off the queue must
     * not put us to sleep: the guest is about to re-read the flag that handler
     * just set. Consume the latch and return instead of waiting. */
    if (ctx->wake_latch) {
        ctx->wake_latch = 0;
        ctx->idle_since = 0;
        pthread_mutex_unlock(&ctx->mtx);
        return;
    }
    /* FLAG_HALT is part of the predicate, not just a comment: vm_mgr_remove()
     * sets it and broadcasts, but without this the broadcast was lost - the
     * guest went straight back to sleep, its worker never reached vm_step, and
     * the teardown parked on g_active_vms while the watchdog printed
     * "stuck in 'destroy: pool stopped'" every 3 s. */
    while (ctx->queue_head == NULL && !ctx->dbg_pause_req && !ctx->dbg_halted &&
           !(ctx->vm.flags & FLAG_HALT))
        pthread_cond_wait(&ctx->cond, &ctx->mtx);
    ctx->idle_since = 0;
    pthread_mutex_unlock(&ctx->mtx);
}

/* ---------- stall watchdog (diagnostics) --------------------------------
 * A VM that has been sitting in IDLE for seconds while the FILE service has
 * answered every request is a lost wakeup; one that is idle while the host is
 * still inside a request is a stuck host. The pc tells whether the guest is in
 * its IDLE wait at all. Off unless DAVM_WATCH is set. */
static pthread_t g_watch_tid;
static int       g_watch_started;
static volatile int g_watch_stop;
void cluster_sleep_ms(int ms);   /* defined below; the watchdog just needs the prototype */

static void *watch_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (g_watch_stop) break;
        cluster_sleep_ms(1000);
        for (int i = 0; i < DAVM_MAX_VMS; i++) {
            VMCtx *c = &g_vms[i];
            if (!c->used || !c->idle_since) continue;
            uint64_t waited = now_ms() - c->idle_since;
            if (waited < 3000) continue;
            pthread_mutex_lock(&c->mtx);
            int depth = 0;
            for (Msg *m = c->queue_head; m; m = m->next) depth++;
            pthread_mutex_unlock(&c->mtx);
            fprintf(stderr, "[watch] vm=%d idle=%llums queue=%d pc=0x%04x "
                            "seen=%u posted=%u lastkind=%u lastreq=%u flags=0x%04x\n",
                    c->vm_id, (unsigned long long)waited, depth, c->vm.pc,
                    (unsigned)g_fs_seen, (unsigned)g_fs_posted,
                    (unsigned)g_fs_kind, (unsigned)g_fs_lastreq,
                    (unsigned)c->vm.flags);
            /* Optional: dump a word of the guest's data window, e.g. the request
             * ids a guest library is waiting for. DAVM_WATCH_ADDR=0x4b56. */
            static long probe = -2;
            if (probe == -2) {
                const char *e = getenv("DAVM_WATCH_ADDR");
                probe = e ? strtol(e, NULL, 0) : -1;
            }
            if (probe >= 0 && c->vm.mem && (uint32_t)probe + 12 <= c->vm.mem_size) {
                const uint8_t *p = c->vm.mem + probe;
                fprintf(stderr, "[watch]   bytes@0x%04lx: ", probe);
                for (int k = 0; k < 12; k++) fprintf(stderr, "%02x ", p[k]);
                fprintf(stderr, "| u16 %u %u %u %u %u %u\n",
                        (unsigned)(p[0] | (p[1] << 8)), (unsigned)(p[2] | (p[3] << 8)),
                        (unsigned)(p[4] | (p[5] << 8)), (unsigned)(p[6] | (p[7] << 8)),
                        (unsigned)(p[8] | (p[9] << 8)), (unsigned)(p[10] | (p[11] << 8)));
            }
        }
    }
    return NULL;
}

/* Wake a VM blocked in davm_idle(). Broadcast (not signal): the message condvar
 * also serves paths that wait on it for other reasons. The caller sets the flag
 * BEFORE calling this, so a wakeup lost between the predicate check and the wait
 * is still caught by the predicate. */
void cluster_wake_vm(VMCtx *ctx)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mtx);
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->mtx);
}

/* Portable bounded sleep for the debugger's park timeouts. */
void cluster_sleep_ms(int ms)
{
    if (ms <= 0) return;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

/* ---------- VM thread ---------- */
void vm_ctx_mark_halted(VMCtx *ctx, int r);   /* defined below (shared with the pool) */

static void *vm_thread(void *arg)
{
    VMCtx *ctx = (VMCtx *)arg;
    int r = vm_run(&ctx->vm);
    vm_ctx_mark_halted(ctx, r);
    return NULL;
}

/* Attach the shared code image: vm->prog already points into it, and ctx->bin
 * borrows the bytes so migrate_out can still write the program image. */
static void vm_ctx_use_image(VMCtx *ctx, CodeImage *img)
{
    ctx->image    = img;
    ctx->bin      = img ? img->bytes : NULL;
    ctx->bin_size = img ? img->size : 0;
}

/* 初始化一个（calloc 清零后的）VMCtx 槽：字段 + 锁 + 消息队列 + VM。
 * enable_debug 决定该 VM 是否进入可调试状态（断点/单步）。
 * park_at_entry 决定 debug VM 是否停在入口（调试器 start 命令用，方便设断点）；
 * 命令行启动的初始 VM 传 0，正常跑。 */
static void init_vm(VMCtx *ctx, int vm_id, const char *bin_name, int instance,
                    int enable_debug, int park_at_entry)
{
    ctx->vm_id    = vm_id;
    ctx->used     = 1;
    ctx->removed  = 0;
    ctx->instance = instance;
    strncpy(ctx->bin_name, bin_name, sizeof(ctx->bin_name) - 1);
    ctx->bin_name[sizeof(ctx->bin_name) - 1] = '\0';
    ctx->image    = NULL;      /* set by vm_ctx_use_image() after vm_load */
    ctx->bin      = NULL;
    ctx->bin_size = 0;
    pthread_mutex_init(&ctx->mtx, NULL);
    pthread_cond_init(&ctx->cond, NULL);
    ctx->queue_head = ctx->queue_tail = NULL;
    ctx->has_msg = 0;
    pthread_mutex_init(&ctx->dbg_mtx, NULL);
    pthread_cond_init(&ctx->dbg_cond, NULL);
    pthread_cond_init(&ctx->dbg_resume, NULL);
    ctx->dbg_skip_break = DBG_PC_NONE;
    ctx->dbg_parked_on_break = 0;
    ctx->dbg_enabled = enable_debug;
    ctx->dbg_pause_req = 0;
    ctx->dbg_paused = park_at_entry ? 1 : 0;   /* park at entry only when requested */
    vm_init(&ctx->vm);
    /* This host maintains every event bit itself, so it starts quiet instead of
     * vm_init's ALL (that default is for platforms that never touch the word);
     * dbg_state_sync() arms the debug gate from the state just set above. */
    ctx->vm.host_ev = 0;
    dbg_state_sync(ctx);
    platform_install_imports(&ctx->vm);
    ctx->vm.host_ctx = ctx;
    ctx->farsec = NULL;                   /* far_attach() after the image is loaded */
}

/* ---------- VM manager（debug.c 通过此接口访问，不持有裸指针） ---------- */

int vm_mgr_count(void) { return g_n_vms; }

/* Slots are indexed by VM id, but live ids are NOT a dense range: `remove`
 * leaves a hole, so every lookup goes through ->used instead of arithmetic on
 * g_n_vms. */
VMCtx *vm_mgr_get(int id)
{
    if (id < DAVM_VM_ID_FIRST_USER || id >= DAVM_MAX_VMS) return NULL;
    if (!g_vms[id].used) return NULL;
    return &g_vms[id];
}

/* The VM id a DAVM belongs to, or -1. A host service that is handed the bare
 * DAVM pointer (the UI imports get one) has no other way back to the table. */
int cluster_vm_id_of(const DAVM *vm)
{
    if (!vm) return -1;
    for (int id = DAVM_VM_ID_FIRST_USER; id < DAVM_MAX_VMS; id++)
        if (g_vms[id].used && &g_vms[id].vm == vm) return id;
    return -1;
}

VMCtx *vm_mgr_at(int slot)
{
    if (slot < 0 || slot >= DAVM_MAX_VMS) return NULL;
    return &g_vms[slot];
}

int vm_mgr_max_slots(void) { return DAVM_MAX_VMS; }

/* Stop and delete a VM. The slot keeps its id (ids are never reused) but stops
 * being listed/selectable; the VM thread exits at its next step because
 * FLAG_HALT makes vm_step return HALT, and it frees the buffers on the way out
 * (mark_vm_halted) - so no other thread touches them after removal. */
int vm_mgr_remove(int id)
{
    VMCtx *ctx = vm_mgr_get(id);
    if (!ctx) return -1;
    /* A HALTED VM can still own threads (a guest that returned without
     * joining). Its window is about to be freed, so stop them now; a thread
     * stuck inside a host call means the removal must keep the window, and the
     * caller has to know (-6). A RUNNING VM is left alone here: its own halt
     * path stops the threads, where nothing else can be joining them. */
    pthread_mutex_lock(&ctx->dbg_mtx);
    const int was_halted = ctx->dbg_halted;
    pthread_mutex_unlock(&ctx->dbg_mtx);
    if (was_halted && thread_svc_live(&ctx->vm) > 0) {
        if (thread_svc_stop_all(&ctx->vm, 2000) > 0) return -6;
        thread_svc_reset(&ctx->vm);
    }
    pthread_mutex_lock(&ctx->dbg_mtx);
    ctx->used = 0;
    int already = ctx->dbg_halted;        /* VM thread already finished */
    int was_paused = ctx->dbg_paused;     /* parked OUT of the run queue */
    ctx->removed = already ? 0 : 1;
    ctx->vm.flags |= FLAG_HALT;
    ctx->dbg_halted = 1;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    dbg_state_sync(ctx);
    ctx->dbg_single_step = 0;
    dbg_state_sync(ctx);
    pthread_cond_signal(&ctx->dbg_cond);
    pthread_cond_signal(&ctx->dbg_resume);
    pthread_mutex_unlock(&ctx->dbg_mtx);
    /* A VM sleeping in IDLE (SLEEP/INPUT) has no message coming; wake it so it
     * reaches vm_step and sees FLAG_HALT instead of leaking its thread. */
    cluster_wake_vm(ctx);
    /* The VM is gone: its resources go with it. On a successful migration this
     * is the commit point - the destination has restored its own copies and the
     * source's timers must stop here, or both nodes answer the same sleep. */
    vm_res_release((uint16_t)id);
    /* Thread-pool mode: a parked VM sits OUT of the run queue, so re-submit it
     * once; the worker then observes FLAG_HALT and exits. A VM that is running
     * (or sleeping in IDLE inside a worker) must NOT be re-submitted: it already
     * holds a worker and will see FLAG_HALT itself, and a second worker on the
     * same VM would race it (double free on exit). */
    if (was_paused || !(vm_exec_caps() & VM_EXEC_CAP_IDLE_PARK))
        debug_resume_hook(ctx);
    if (already) {
        code_image_release(ctx->image);
        ctx->image = NULL;
        ctx->bin = NULL;   ctx->bin_size = 0;
        far_detach(ctx);   /* free the section and clear it out of its peers */
        davm_mem_free(ctx->vm.mem); ctx->vm.mem = NULL;
    }
    if (g_n_vms > 0) g_n_vms--;
    fprintf(stderr, "[VM %d] removed\n", id);
    return 0;
}

/* Start a halted VM again from the image it was loaded from. Same id, same
 * name, same debug setting: only the execution state is new (registers, PC, SP,
 * flags, memory, heap and the stack all come from vm_init + vm_load again).
 *
 * A running or paused VM is refused: the caller has to stop it first, which is
 * also what keeps this from resetting memory under a worker thread that is
 * still inside vm_step. dbg_halted being set is the proof that the worker (or
 * the GPU task) has returned. */
int vm_mgr_restart(int id)
{
    VMCtx *ctx = vm_mgr_get(id);
    if (!ctx || !ctx->bin || ctx->bin_size == 0)
        return -1;                        /* no retained image to start from */

    pthread_mutex_lock(&ctx->dbg_mtx);
    if (!ctx->dbg_halted) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return -2;
    }
    /* A thread still inside the VM would keep running over the window this
     * replacement is about to free. The halt path already stopped them; this is
     * the answer when one is stuck in a host call and cannot be stopped. */
    if (thread_svc_live(&ctx->vm) > 0) {
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return -5;
    }
    thread_svc_reset(&ctx->vm);   /* the fresh run reserves its own stack slices */
    /* A halt already released the VM's resources; this also covers a VM halted
     * before that rule existed. A fresh start must not meet an old timer. */
    vm_res_release((uint16_t)id);

    /* Build the fresh image aside: a load failure must leave the halted VM as
     * it was instead of a half-initialised one. */
    DAVM fresh;
    vm_init(&fresh);
    platform_install_imports(&fresh);
    fresh.host_ctx = ctx;
    if (vm_load(&fresh, ctx->bin, ctx->bin_size) != 0) {
        davm_mem_free(fresh.mem);
        pthread_mutex_unlock(&ctx->dbg_mtx);
        return -3;
    }

    davm_mem_free(ctx->vm.mem);
    ctx->vm = fresh;
    /* fresh came out of vm_init() with every host-event gate open; this host
     * drives them itself, exactly as vm_ctx_reset does. */
    ctx->vm.host_ev = 0;
    far_attach(ctx);                   /* a restart re-loads: fresh, empty section */

    ctx->dbg_halted = 0;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    ctx->dbg_single_step = 0;
    ctx->dbg_skip_break = DBG_PC_NONE;
    ctx->dbg_parked_on_break = 0;
    ctx->tp_scheduled = 0;
    dbg_state_sync(ctx);
    pthread_mutex_unlock(&ctx->dbg_mtx);

    /* Nothing from the previous run may leak into this one. */
    msg_queue_clear(ctx);
    sleep_release_vm((uint16_t)id);

    if (vm_exec_launch(ctx) != 0)
        return -4;

    fprintf(stderr, "[VM %d] started again from %s (pc=0x%04x)\n",
            id, ctx->bin_name, ctx->vm.pc);
    return 0;
}

/* 前向声明（threadpool 调度器定义在下方） */
typedef struct ThreadPool ThreadPool;
static void tp_submit(ThreadPool *tp, VMCtx *ctx);
static void vm_entered(void);
static void vm_exited(void);
static ThreadPool *g_tp;

/* 从内存中的 bin 启动 count 份 VM（调试器 start 命令经此加载）。 */
int vm_mgr_start(const char *bin_name, const uint8_t *bin, size_t bin_size,
                 int count, int enable_debug, int *out_ids)
{
    if (count < 1 || g_n_vms + count > g_max_vm) return -1;
    for (int c = 0; c < count; c++) {
        int id = g_next_id++;
        VMCtx *ctx = &g_vms[id];
        init_vm(ctx, id, bin_name, c, enable_debug, enable_debug /* park at entry */);
        CodeImage *img = code_image_get(bin, bin_size);
        if (!img) return -1;
        if (vm_load(&ctx->vm, img->bytes, img->size) != 0) {
            code_image_release(img);
            return -1;
        }
        vm_ctx_use_image(ctx, img);
        far_attach(ctx);               /* the image's FAR section, if it has one */
        fprintf(stderr, "[VM %d] loaded %s (#%d) code=%p refs=%d\n",
                id, bin_name, c, (const void *)ctx->vm.prog, img->refs);
        vm_entered();
        if (vm_exec_launch(ctx) != 0) {
            vm_exited();
            return -1;
        }
        out_ids[c] = id;
        g_n_vms++;
    }
    return 0;
}

/* 迁入：从 migration 文件恢复一个 VM。重建编译期状态（vm_load 恢复
 * export/export_var 表 + 段布局），再覆盖运行期状态（regs/PC/SP/mem/
 * heap/msg），并以 dbg_paused 停在恢复的 PC 上。线程池/1:1 两种模式都走和
 * vm_mgr_start 相同的启动路径，不会出现两个执行者同时跑同一个 VM。 */
/* The image's bin_name is only a label, and a sender may leave it empty: the
 * bench board's flash record carries no name, so every board->host image has an
 * empty one. The BIN header names the program, so fall back to it - a VM must
 * never be created without a name, because `vms` prints that field and a client
 * that parses the line strictly (ClusterClient's regex) then drops the whole VM:
 * it looks like the import never happened while select/mem/continue work. */
static void image_bin_name(const MigImage *img, const uint8_t *bin, size_t bin_size,
                           char *out, size_t cap)
{
    if (img->bin_name[0]) {
        snprintf(out, cap, "%s", img->bin_name);
        return;
    }
    if (bin_size > DAVM_BIN_NAME_LEN_OFF &&
        bin[DAVM_BIN_MAGIC_OFF] == DAVM_BIN_MAGIC_0 &&
        bin[DAVM_BIN_MAGIC_OFF + 1] == DAVM_BIN_MAGIC_1) {
        size_t n = bin[DAVM_BIN_NAME_LEN_OFF];
        if (n > bin_size - DAVM_BIN_NAME_OFF) n = bin_size - DAVM_BIN_NAME_OFF;
        if (n >= cap) n = cap - 1;
        memcpy(out, bin + DAVM_BIN_NAME_OFF, n);
        out[n] = '\0';
        if (out[0]) return;
    }
    snprintf(out, cap, "%s", "(unnamed)");
}

/* Restore a VM from an already-parsed migration image. Shared by the file and
 * the streamed (in-memory) migrate-in paths; the buffers stay owned by the
 * caller. The new VM starts parked at its restored PC. */
static int migrate_in_image(const MigImage *img, const uint8_t *bin, size_t bin_size,
                            const uint8_t *mem, int *out_id)
{
    if (g_n_vms >= g_max_vm) return -1;

    int id = g_next_id++;
    VMCtx *ctx = &g_vms[id];
    char name[sizeof(g_vms[0].bin_name)];
    image_bin_name(img, bin, bin_size, name, sizeof(name));
    init_vm(ctx, id, name, img->instance, 1 /* enable_debug */, 1 /* park at entry */);

    CodeImage *code = code_image_get(bin, bin_size);
    if (!code) return -1;
    if (vm_load(&ctx->vm, code->bytes, code->size) != 0) {
        code_image_release(code);
        return -1;
    }
    vm_ctx_use_image(ctx, code);           /* 迁入 VM 之后也能再次迁出 */

    /* 覆盖运行期状态 */
    if (img->mem_size > ctx->vm.mem_size) {
        /* The window may only grow BELOW the program window: a larger one would
         * forge guest addresses that read the image (vm_resize_to's rule). */
        if (img->mem_size > ctx->vm.cb) return -1;
        uint8_t *grown = (uint8_t *)davm_mem_realloc(ctx->vm.mem, ctx->vm.mem_size, img->mem_size);
        if (!grown) return -1;
        ctx->vm.mem = grown;
        ctx->vm.mem_size = img->mem_size;
    }
    memcpy(ctx->vm.mem, mem, img->mem_size);

    for (int i = 0; i < DAVM_REG_COUNT; i++)
        ctx->vm.reg[i] = img->reg[i];
    ctx->vm.fa = img->fa;
    ctx->vm.pc = img->pc;
    ctx->vm.sp = img->sp;          /* offset inside the segment */
    ctx->vm.ss = img->ss;          /* the sender's segment base; offsets are portable */
    ctx->vm.flags = img->flags;
    ctx->vm.heap_ptr = img->heap_ptr;
    /* sp/stack_top are data-segment offsets: the image's mem_size covers the
     * receiver's db too, so the top is mem_size - db - 1 (db came from vm_load
     * above, i.e. from the bin's own reloc version). */
    ctx->vm.stack_top = davm_stack_cap(&ctx->vm);   /* capacity: DAVM_STACK_SIZE */
    ctx->vm.msg_id = img->msg_id;
    ctx->vm.msg_len = img->msg_len;
    memcpy(ctx->vm.msg_data, img->msg_data, sizeof(img->msg_data));
    ctx->vm.interrupt_base = img->interrupt_base;

    /* 迁移断点表（continue 行为一致）；parked_on_break 由第一次 davm_debug_check
     * 根据 PC 上的断点重算。 */
    ctx->dbg_n_breaks = img->dbg_n_breaks;
    memcpy(ctx->dbg_breaks, img->dbg_breaks, sizeof(img->dbg_breaks));

    /* Restore the state the image was taken from. init_vm() created the VM
     * parked (park_at_entry=1), which is what a paused source needs; a running
     * source must run again and a halted one must stay halted. */
    if (img->run_state == MIG_RUN_RUNNING) {
        ctx->dbg_paused = 0;
        ctx->dbg_pause_req = 0;
    } else if (img->run_state == MIG_RUN_HALTED) {
        ctx->dbg_paused = 0;
        ctx->dbg_pause_req = 0;
        ctx->vm.flags |= FLAG_HALT;   /* vm_step stops it on the first step */
    }
    dbg_state_sync(ctx);

    vm_entered();
    if (img->run_state == MIG_RUN_HALTED) {
        /* The image is already finished: there is nothing to run and nothing to
         * unpark. Launching it and letting the first checkpoint notice FLAG_HALT
         * would make a debugger that reads `regs` right after MIGRATE-IN see
         * "running" for a VM that is already dead (and would allocate a device
         * slot for it). Mark it halted here, exactly as a finished VM is. */
        vm_ctx_mark_halted(ctx, 0);
    } else if (vm_exec_launch(ctx) != 0) {
        vm_exited();
        return -1;
    }

    *out_id = id;
    g_n_vms++;
    /* Rebuild the VM's resources for its new id (sleep timers keep counting the
     * remaining seconds; nothing depends on the source's clock). */
    fprintf(stderr, "[VM %d] migrated in from %s (pc=0x%04x sp=0x%04x mem=%u%s)\n",
           id, name, img->pc, img->sp, img->mem_size,
           img->yielded ? ", guest holding for RESUME" : "");
    /* A guest that the source parked with YIELD is still waiting for RESUME in
     * its idle loop; remember that so the next continue wakes it. A RUNNING
     * source was only held for the copy: release it now, or the destination
     * would sit in the yield loop while the user expects it to run. */
    cluster_mark_yielded((uint16_t)id, img->yielded ? 1 : 0);
    if (img->yielded && img->run_state == MIG_RUN_RUNNING)
        cluster_vm_resume((uint16_t)id);
    return 0;
}

int vm_mgr_migrate_in(const char *file, int *out_id)
{
    MigImage img;
    uint8_t *bin = NULL, *mem = NULL;
    size_t bin_size = 0;
    if (mig_load(file, &img, &bin, &bin_size, &mem) != 0)
        return -1;
    int rc = migrate_in_image(&img, bin, bin_size, mem, out_id);
    free(bin);
    free(mem);
    return rc;
}

int vm_mgr_migrate_in_mem(const uint8_t *buf, size_t len, int *out_id)
{
    MigImage img;
    uint8_t *bin = NULL, *mem = NULL;
    size_t bin_size = 0;
    if (mig_load_mem(buf, len, &img, &bin, &bin_size, &mem) != 0)
        return -1;
    int rc = migrate_in_image(&img, bin, bin_size, mem, out_id);
    free(bin);
    free(mem);
    return rc;
}

/* 活跃 VM 计数（threadpool 模式的 main 用来等待所有 VM 退出；1:1 模式用 join） */
static int g_active_vms = 0;
static pthread_mutex_t g_active_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_active_cond = PTHREAD_COND_INITIALIZER;

static void vm_entered(void)
{
    pthread_mutex_lock(&g_active_mtx);
    g_active_vms++;
    pthread_mutex_unlock(&g_active_mtx);
}

static void vm_exited(void)
{
    pthread_mutex_lock(&g_active_mtx);
    g_active_vms--;
    if (g_active_vms == 0)
        pthread_cond_signal(&g_active_cond);
    pthread_mutex_unlock(&g_active_mtx);
}

/* 标记 VM 终止（halted/error），唤醒可能停在它上面的调试器。1:1 与 threadpool
 * 两种模式共用。 */
/* Measurement hook: how long the VM itself ran, from the pool start to the
 * halt. A node's wall time also contains start-up and the one-second sleep
 * tick that release the timer thread, which is longer than a short benchmark,
 * so DAVM_RUN_TIME=1 prints the part that matters. */
static uint64_t g_run_start_us;
static int run_time_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DAVM_RUN_TIME") ? 1 : 0;
    return on;
}
static uint64_t now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    static int have;
    if (!have) { QueryPerformanceFrequency(&f); have = 1; }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e6 / (double)f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
#endif
}

void vm_ctx_mark_halted(VMCtx *ctx, int r)
{
    pthread_mutex_lock(&ctx->dbg_mtx);
    ctx->dbg_halted = 1;
    ctx->dbg_paused = 0;
    ctx->dbg_pause_req = 0;
    pthread_cond_signal(&ctx->dbg_cond);
    pthread_cond_signal(&ctx->dbg_resume);
    int removed = ctx->removed;
    ctx->removed = 0;
    pthread_mutex_unlock(&ctx->dbg_mtx);
    /* The guest's last PRINT may still be in the output queue: drain it before
     * the status line, or a reader that merges stdout and stderr sees the
     * status line inside the guest's text. */
    host_output_flush();
    outq_drain(200);
    fprintf(stderr, "[VM %d] %s (#%d) exit code=%d pc=0x%04x\n",
           ctx->vm_id, ctx->bin_name, ctx->instance, r, ctx->vm.pc);
    if (run_time_on())
        fprintf(stderr, "[time] vm=%d run_us=%llu\n", ctx->vm_id,
                (unsigned long long)(now_us() - g_run_start_us));
    /* A thread cannot outlive the VM it runs inside: its data window is about to
     * be released (or replaced by a restart), and a clone still executing over
     * it is a use-after-free. This runs on the VM's own thread, after the run
     * loop returned, so nothing else can be joining those threads. */
    {
        const int live = thread_svc_live(&ctx->vm);
        if (live > 0) {
            const int left = thread_svc_stop_all(&ctx->vm, 2000);
            if (left == 0)
                fprintf(stderr, "[thread] VM %d halted with %d live thread(s); stopped them "
                                "(THREAD-JOIN before returning - a thread cannot outlive its VM)\n",
                        ctx->vm_id, live);
            else
                fprintf(stderr, "[thread] VM %d halted with %d thread(s) stuck in a host call; "
                                "its image and memory are kept\n", ctx->vm_id, left);
        }
        if (thread_svc_live(&ctx->vm) == 0)
            thread_svc_reset(&ctx->vm);
    }
    /* A halted VM owns no live host resource: stop forwarding UDP to a VM that
     * nobody runs (its queue would otherwise grow without bound). */
    udp_release_vm((uint16_t)ctx->vm_id);
    /* Same rule for the file service: a halted VM's handles are closed here,
     * which is what makes "the VM exits, the file is released" observable. */
    file_service_release_vm((uint16_t)ctx->vm_id);
    /* Same for the network block's sockets. */
    net_host_release(&ctx->vm);
    if (removed && thread_svc_live(&ctx->vm) == 0) {
        /* Deleted VM: this thread was its last user. (With a thread still alive
         * the window is kept: freeing it would pull the memory out from under a
         * clone that is inside a host call.) */
        code_image_release(ctx->image);
        ctx->image = NULL;
        ctx->bin = NULL;   ctx->bin_size = 0;
        far_detach(ctx);   /* free the section and clear it out of its peers */
        davm_mem_free(ctx->vm.mem); ctx->vm.mem = NULL;
    }
    vm_exited();
}

/* ---------- 线程池执行模式（threadpool mode） ---------- */

struct ThreadPool {
    VMCtx *queue[DAVM_MAX_VMS];   /* FIFO 环形队列（最多 DAVM_MAX_VMS 个 VM） */
    int    head, tail, count;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;         /* 队列非空信号 */
    int    waiters;               /* workers blocked in cond_wait (guarded by mtx).
                                   * Signaling with no waiter costs a kernel call
                                   * (about 11 us on Windows) and a VM that hands
                                   * itself its next quantum pays it every batch:
                                   * that was 55 ns of a 100 ns instruction. */
    pthread_t *workers;
    int    n_workers;
    int    batch_size;            /* 每个调度任务执行的指令数 */
    volatile int stop;
};

/* g_tp 已在前向声明区声明（tentative，默认 NULL）。 */

static void tp_submit(ThreadPool *tp, VMCtx *ctx)
{
    pthread_mutex_lock(&tp->mtx);
    if (ctx->tp_scheduled) { pthread_mutex_unlock(&tp->mtx); return; }  /* 防重复入队 */
    ctx->tp_scheduled = 1;
    tp->queue[tp->tail] = ctx;
    tp->tail = (tp->tail + 1) % DAVM_MAX_VMS;
    tp->count++;
    if (tp->waiters) pthread_cond_signal(&tp->cond);
    pthread_mutex_unlock(&tp->mtx);
}

static VMCtx *tp_dequeue(ThreadPool *tp)
{
    pthread_mutex_lock(&tp->mtx);
    while (tp->count == 0 && !tp->stop) {
        tp->waiters++;                 /* submit only signals if somebody waits */
        pthread_cond_wait(&tp->cond, &tp->mtx);
        tp->waiters--;
    }
    if (tp->count == 0) { pthread_mutex_unlock(&tp->mtx); return NULL; }  /* 停止 */
    VMCtx *ctx = tp->queue[tp->head];
    tp->head = (tp->head + 1) % DAVM_MAX_VMS;
    tp->count--;
    ctx->tp_scheduled = 0;
    pthread_mutex_unlock(&tp->mtx);
    return ctx;
}

/* A worker that just finished its quantum keeps the VM when nobody else is
 * waiting. Re-submitting it wakes ANOTHER worker - three of four are parked in
 * cond_wait - and that worker takes it, so the VM bounces between threads every
 * batch: 11 us of wall clock per 200 instructions on Windows, i.e. half the
 * throughput of the same VM on one thread. Taking it back is one queue-empty
 * test and no wakeup; a VM that really is waiting still wins, because a
 * non-empty queue makes this return 0 and the normal submit path runs. */
static int tp_keep_if_idle(ThreadPool *tp, VMCtx *ctx)
{
    if (ctx->removed || !ctx->used || (ctx->vm.flags & FLAG_HALT))
        return 0;
    pthread_mutex_lock(&tp->mtx);
    const int idle = (tp->count == 0 && !tp->stop);
    pthread_mutex_unlock(&tp->mtx);
    return idle;
}

static void *tp_worker(void *arg)
{
    ThreadPool *tp = (ThreadPool *)arg;
    for (;;) {
        VMCtx *ctx = tp_dequeue(tp);
        if (!ctx) break;   /* tp_stop */
    run_more:
        ;
        int r = vm_run_batch(&ctx->vm, tp->batch_size);
        /* A UI guest owns the thread that created its window: Qt objects belong
         * to one thread, so once a window exists this VM must never go back to
         * the queue - finish it here, on this thread, with the same loop the 1:1
         * backend uses (vm_run also handles debugger pauses and resumes). */
        if (davm_ui_pinned(ctx->vm_id) &&
            (r == VM_RUN_CONTINUE || r == VM_RUN_PAUSED))
            r = vm_run(&ctx->vm);
        switch (r) {
        case VM_RUN_CONTINUE:
            if (tp_keep_if_idle(tp, ctx))
                goto run_more;         /* its next quantum without a handoff */
            tp_submit(tp, ctx);        /* 继续运行：重新入队 */
            break;
        case VM_RUN_HALT:
        case VM_RUN_ERROR:
            vm_ctx_mark_halted(ctx, r);    /* finished: do not requeue */
            break;
        case VM_RUN_PAUSED:
            /* 暂停：不入队，等调试器 resume（debug_resume_hook 重新入队） */
            break;
        case VM_RUN_IDLE:
            /* A platform that parks IDLE without blocking would report it here; the
             * CPU backend cannot (its davm_idle() blocks until a message), so this
             * is a safety net: the VM is runnable again as soon as it is requeued. */
            tp_submit(tp, ctx);
            break;
        }
    }
    return NULL;
}

static void tp_start(ThreadPool *tp)
{
    tp->workers = (pthread_t *)malloc((size_t)tp->n_workers * sizeof(pthread_t));
    for (int i = 0; i < tp->n_workers; i++)
        pthread_create(&tp->workers[i], NULL, tp_worker, tp);
}

static void tp_stop(ThreadPool *tp)
{
    pthread_mutex_lock(&tp->mtx);
    tp->stop = 1;
    pthread_cond_broadcast(&tp->cond);
    pthread_mutex_unlock(&tp->mtx);
    for (int i = 0; i < tp->n_workers; i++)
        pthread_join(tp->workers[i], NULL);
    free(tp->workers);
}

/* Called after the debugger resumes a VM (continue / step). Goes through the
 * execution backend: the CPU backend re-queues the VM in thread-pool mode (1:1
 * mode was already woken by davm_debug_wait); the GPU backend pokes its
 * scheduler thread. */
void debug_resume_hook(VMCtx *ctx)
{
    vm_exec_notify(ctx);
}

/* ================= execution backend =================
 *
 * Default (CPU): one thread per VM, or the thread pool when one was started.
 * The Intel GPU cluster server installs its own VmExec before serving, which is
 * the only difference between a CPU node and a GPU node.
 */

void vm_ctx_enter(void) { vm_entered(); }
void vm_ctx_exit(void)  { vm_exited(); }

static int cpu_exec_launch(VMCtx *ctx)
{
    if (g_tp) {
        tp_submit(g_tp, ctx);   /* thread pool: enqueue, do not create a thread */
        return 0;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, vm_thread, ctx) != 0)
        return -1;
    pthread_detach(t);          /* dynamic VMs are fire-and-forget */
    return 0;
}

static void cpu_exec_notify(VMCtx *ctx)
{
    if (!g_tp) return;
    /* A UI guest is pinned to the thread that owns its window and runs the
     * uninterrupted vm_run() loop there; re-queueing it would move it to
     * another worker and Qt would then be used from the wrong thread. Its own
     * debug wait is what the resume wakes. */
    if (davm_ui_pinned(ctx->vm_id)) return;
    tp_submit(g_tp, ctx);
}

static const VmExec g_cpu_exec = {
    "cpu",
    VM_EXEC_CAP_STEP | VM_EXEC_CAP_BREAK | VM_EXEC_CAP_PARK |
    VM_EXEC_CAP_ALLOC | VM_EXEC_CAP_FREE |
    VM_EXEC_CAP_IDLE_PARK,   /* davm_idle() blocks the VM thread until a message */
    cpu_exec_launch,
    cpu_exec_notify,
    NULL,           /* on_message: a CPU VM waiting in davm_idle() is woken by the queue itself */
    NULL            /* inbox_depth: a CPU node has no device inbox */
};

static const VmExec *g_exec = &g_cpu_exec;

void          vm_exec_install(const VmExec *exec) { if (exec) g_exec = exec; }
const VmExec *vm_exec(void)          { return g_exec; }
const char   *vm_exec_name(void)     { return g_exec->name; }
unsigned      vm_exec_caps(void)     { return g_exec->caps; }
int           vm_exec_launch(VMCtx *ctx) { return g_exec->launch ? g_exec->launch(ctx) : -1; }
void          vm_exec_notify(VMCtx *ctx) { if (g_exec->notify) g_exec->notify(ctx); }
void          vm_exec_on_message(VMCtx *ctx) { if (g_exec->on_message) g_exec->on_message(ctx); }

static int load_file(VMCtx *ctx, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "error: cannot open %s\n", path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > DAVM_BIN_MAX) {
        fprintf(stderr, "error: program too large\n");
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz ? (size_t)sz : 1);
    if (!buf) { fclose(f); return -1; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    CodeImage *code = code_image_get(buf, n);
    free(buf);
    if (!code) return -1;
    if (vm_load(&ctx->vm, code->bytes, code->size) != 0) {
        code_image_release(code);
        return -1;
    }
    vm_ctx_use_image(ctx, code);
    far_attach(ctx);                   /* the image's FAR section, if it has one */
    return 0;
}

/* ---------- cluster entry API (used by the CLI entries, not by debug.c) ---------- */

int cluster_init(int max_vm)
{
    if (max_vm < 1) max_vm = 1;
    if (max_vm > CLUSTER_VM_CAPACITY) max_vm = CLUSTER_VM_CAPACITY;
    /* The FILE imports live in the node's own table, which every VM installs
     * by pointer: fill the slots before the first VM exists (a slot nobody
     * fills answers "not implemented on this node"). */
    fs_install_imports();
    /* Slots 75..79: the network block (one FCALLR per UDP system call). */
    net_install_imports();
    g_vms = (VMCtx *)calloc(DAVM_MAX_VMS, sizeof(VMCtx));
    if (!g_vms) return -1;
    g_max_vm = max_vm;
    return 0;
}

/* Start `count` copies of a bin FILE (same path/instance semantics as the
 * command line: instance = copy index). Returns 0 on success, -1 when the file
 * cannot be loaded or the cluster VM limit would be exceeded. */
int cluster_start_file(const char *path, int count, int enable_debug, int park_at_entry, int *out_ids)
{
    if (count < 1 || g_n_vms + count > g_max_vm) return -1;
    for (int c = 0; c < count; c++) {
        int id = g_next_id++;
        VMCtx *ctx = &g_vms[id];
        init_vm(ctx, id, path, c, enable_debug, park_at_entry);
        if (load_file(ctx, path) != 0) return -1;
        fprintf(stderr, "[VM %d] loaded %s (#%d)\n", id, path, c);
        vm_entered();
        if (out_ids) out_ids[c] = id;
        g_n_vms++;
    }
    return 0;
}

/* Launch a VM that cluster_start_file() just loaded (see cluster.h). */
int cluster_launch_vm(int id)
{
    if (!g_vms || id < 0 || id >= DAVM_MAX_VMS) return -1;
    return vm_exec_launch(&g_vms[id]);
}

int cluster_start_host_service(void)
{
    if (g_host_started) return 0;
#ifdef DAVM_GEMM
    /* The GEMM service owns the SYCL queue and the tensor table: bring it up
     * once, before any VM can ask for it. A node without a GPU keeps running
     * (every GEMM request then answers ERR_DEV). */
    gemm_service_init();
#endif
    out_writer_start();          /* stdout writes never run on the service thread */
    /* A previous cluster_stop_host_service() left the stop flag set; clear it or
     * a restarted service's thread exits before it dispatches anything (an
     * embedded host that creates its runtime twice would lose every HELLO). */
    g_host_stop = 0;
    if (pthread_create(&g_host_tid, NULL, host_thread, NULL) != 0) return -1;
    g_host_started = 1;

    /* The UDP listener thread owns every listening socket; it starts with the
     * host service and is joined in cluster_stop_host_service(). */
    udp_start();

    /* The sleep timers run next to the host service (they are fed by the same
     * message loop), so every node gets them the moment it has a host service -
     * CPU and GPU nodes alike, with identical semantics. */
    g_timer_stop = 0;
    if (pthread_create(&g_timer_tid, NULL, sleep_timer_thread, NULL) == 0)
        g_timer_started = 1;

    /* The file service has no thread of its own - the host thread calls it -
     * but it owns the root directory and the handle table, so it starts and
     * stops with the service that can reach it. */
    if (file_service_init(g_file_root[0] ? g_file_root : NULL, 0, 0) != 0)
        fprintf(stderr, "[file] service disabled (see the line above)\n");

    /* Diagnostics only: DAVM_WATCH=1 prints the state of a VM that has been
     * waiting in IDLE for more than 3 s, once a second, until it moves. */
    if (!g_watch_started && getenv("DAVM_WATCH") != NULL) {
        g_watch_stop = 0;
        if (pthread_create(&g_watch_tid, NULL, watch_thread, NULL) == 0)
            g_watch_started = 1;
    }
    return 0;
}

/* DAVM_STOP_TRACE=1 prints each join of the shutdown sequence: a join that
 * never returns is otherwise invisible (an embedder's teardown just hangs). */
static int stop_trace_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DAVM_STOP_TRACE") ? 1 : 0;
    return on;
}
#define STOPTRACE(...) do { if (stop_trace_on()) { fprintf(stderr, "[stop] " __VA_ARGS__); fflush(stderr); } } while (0)

void cluster_stop_host_service(void)
{
    if (!g_host_started) return;
    STOPTRACE("host: signal\n");
    pthread_mutex_lock(&g_host_mtx);
    g_host_stop = 1;
    pthread_cond_signal(&g_host_cond);
    pthread_mutex_unlock(&g_host_mtx);
    STOPTRACE("host: join\n");
    pthread_join(g_host_tid, NULL);
    g_host_started = 0;
    STOPTRACE("host: joined\n");
    out_writer_stop();   /* no more producers: the writer may go */
    STOPTRACE("out_writer: stopped\n");

    /* The host thread is gone, so no UDP_SEND can race the tx socket; now the
     * listener thread closes its sockets and exits. */
    udp_stop_service();
    STOPTRACE("udp: stopped\n");

    if (g_timer_started) {
        pthread_mutex_lock(&g_timer_mtx);
        g_timer_stop = 1;      /* the timer thread notices after the current tick */
        pthread_mutex_unlock(&g_timer_mtx);
        STOPTRACE("timer: join\n");
        pthread_join(g_timer_tid, NULL);
        g_timer_started = 0;
    }

    if (g_watch_started) {
        g_watch_stop = 1;
        pthread_join(g_watch_tid, NULL);
        g_watch_started = 0;
    }

    STOPTRACE("file service: shutdown\n");
    file_service_shutdown();
    STOPTRACE("stopped\n");
}

void cluster_run_1to1(int total)
{
    if (total <= 0) return;
    pthread_t *threads = (pthread_t *)malloc((size_t)total * sizeof(pthread_t));
    if (!threads) { fprintf(stderr, "error: out of memory\n"); return; }
    for (int i = 0; i < total; i++)
        pthread_create(&threads[i], NULL, vm_thread, &g_vms[DAVM_VM_ID_FIRST_USER + i]);
    for (int i = 0; i < total; i++)
        pthread_join(threads[i], NULL);
    free(threads);
}

/* The pool lives here (not on the caller's stack) so it can be started before a
 * node blocks waiting for the control plane and stopped at shutdown. */
static ThreadPool g_pool;
static int        g_pool_active = 0;

void cluster_pool_start(int n_workers, int batch_size)
{
    if (g_pool_active) return;
    memset(&g_pool, 0, sizeof(g_pool));
    g_pool.n_workers  = n_workers < 1 ? 1 : n_workers;
    g_pool.batch_size = batch_size < 1 ? 1 : batch_size;
    pthread_mutex_init(&g_pool.mtx, NULL);
    pthread_cond_init(&g_pool.cond, NULL);
    g_tp = &g_pool;
    g_pool_active = 1;
    g_run_start_us = now_us();
    fprintf(stderr, "[threadpool] %d workers, batch=%d\n", g_pool.n_workers, g_pool.batch_size);
    tp_start(&g_pool);
}

void cluster_pool_submit_initial(int total)
{
    if (!g_pool_active) return;
    for (int i = 0; i < total; i++)
        tp_submit(&g_pool, &g_vms[DAVM_VM_ID_FIRST_USER + i]);
}

void cluster_pool_wait_and_stop(void)
{
    if (!g_pool_active) return;
    /* run until every VM exited */
    pthread_mutex_lock(&g_active_mtx);
    while (g_active_vms > 0)
        pthread_cond_wait(&g_active_cond, &g_active_mtx);
    pthread_mutex_unlock(&g_active_mtx);
    tp_stop(&g_pool);
    g_tp = NULL;
    g_pool_active = 0;
    pthread_mutex_destroy(&g_pool.mtx);
    pthread_cond_destroy(&g_pool.cond);
}

void cluster_run_threadpool(int total, int n_workers, int batch_size)
{
    cluster_pool_start(n_workers, batch_size);
    cluster_pool_submit_initial(total);
    cluster_pool_wait_and_stop();
}

void cluster_free(void)
{
    if (!g_vms) return;
    for (int i = DAVM_VM_ID_FIRST_USER; i < DAVM_VM_ID_FIRST_USER + g_n_vms; i++) {
        pthread_mutex_destroy(&g_vms[i].mtx);
        pthread_cond_destroy(&g_vms[i].cond);
        pthread_mutex_destroy(&g_vms[i].dbg_mtx);
        pthread_cond_destroy(&g_vms[i].dbg_cond);
        pthread_cond_destroy(&g_vms[i].dbg_resume);
        davm_mem_free(g_vms[i].vm.mem);
        /* the bin bytes are owned by the shared code image, not by the VM */
        code_image_release(g_vms[i].image);
        g_vms[i].image = NULL;
        g_vms[i].bin = NULL;
        g_vms[i].bin_size = 0;
    }
    free(g_vms);
    g_vms = NULL;
    g_n_vms = 0;
}
