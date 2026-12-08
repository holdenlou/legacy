/*
 * DAVM host file service - the FILE operations of a guest, as two entry points
 * over ONE implementation: the synchronous host imports 65..74 (what
 * dasic/runtime/file.dasic calls now) and the older one-message-id wire
 * (FILE, 14) that still serves any guest built before that.
 *
 * This module is deliberately free of DAVM types: it sees a VM id, the
 * operation's arguments and a "guest memory" callback pair (FileSvcMem). The
 * caller (x86linux/cluster.c) is what knows a VMCtx, and the Intel GPU node -
 * which compiles the same cluster runtime - gets the service without a second
 * copy.
 *
 * Design points that are easy to get wrong:
 *
 *  - No C struct is ever memcpy'd to or from the guest: the wire is read and
 *    written field by field, little endian, with explicit lengths.
 *  - Handles are HOST-side state. A guest only ever holds a number; it never
 *    sees a file descriptor. file_service_request() refuses a handle presented
 *    by a different VM, and file_service_release_vm() closes whatever a VM
 *    still had open when it stopped.
 *  - Byte ranges are 64-bit everywhere (file size, offsets). The VM is 16-bit,
 *    its data window is at most 32 KB, and neither fact constrains the HOST
 *    filesystem: a READ/WRITE is looped over the handle's chunk buffer, so a
 *    guest can read a 5 GB file in 4 KB pieces.
 *  - There is no in-memory image of a file any more: every READ and WRITE goes
 *    to the FILE, and FLUSH is the durability point (fflush + fsync). The
 *    whole-file cache this service used to keep was a speed layer for the
 *    message path; a synchronous call made it unnecessary and it owned 300
 *    lines plus a node-wide byte budget.
 *  - Locking: the handle table has ONE mutex, but it is held only for a lookup
 *    or an insert, never across IO. Each handle has its own mutex, so IO on
 *    different handles never serialises. WRITEs to the same path additionally
 *    take one of FS_STRIPES locks (keyed by the path), which is the documented
 *    consistency rule for overlapping writes - not a global lock.
 */
#if !defined(_WIN32)
#  ifndef _XOPEN_SOURCE
#    define _XOPEN_SOURCE 700         /* realpath: XSI, not in _POSIX_C_SOURCE */
#  endif
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L   /* fseeko/ftello/posix_memalign */
#  endif
#  ifndef _FILE_OFFSET_BITS
#    define _FILE_OFFSET_BITS 64      /* large files on 32-bit hosts */
#  endif
#endif

#include "file_service.h"


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <pthread.h>

#ifdef _WIN32
#  include <direct.h>
#  include <io.h>
#  define FS_STAT_T       struct _stati64
#  define fs_stat(p, s)   _stati64((p), (s))
#  define fs_mkdir(p)     _mkdir(p)
#  define FS_ISDIR(m)     (((m) & _S_IFMT) == _S_IFDIR)
#  define fs_seek(f, o)   _fseeki64((f), (int64_t)(o), SEEK_SET)
#  define fs_seek_end(f)  _fseeki64((f), 0, SEEK_END)
#  define fs_tell(f)      ((int64_t)_ftelli64(f))
#  define fs_truncate(f, n) (_chsize_s(_fileno(f), (__int64)(n)) == 0 ? 0 : -1)
#  define fs_sync(f)      (_commit(_fileno(f)) == 0 ? 0 : -1)
#  define fs_remove(p)    remove(p)
#  define fs_rename(a, b)  rename((a), (b))
#  define FS_SEP(c)       ((c) == '/' || (c) == '\\')
#else
#  include <unistd.h>
#  define FS_STAT_T       struct stat
#  define fs_stat(p, s)   stat((p), (s))
#  define fs_mkdir(p)     mkdir((p), 0755)
#  define FS_ISDIR(m)     S_ISDIR(m)
#  define fs_seek(f, o)   fseeko((f), (off_t)(o), SEEK_SET)
#  define fs_seek_end(f)  fseeko((f), 0, SEEK_END)
#  define fs_tell(f)      ((int64_t)ftello(f))
#  define fs_truncate(f, n) (ftruncate(fileno(f), (off_t)(n)) == 0 ? 0 : -1)
#  define fs_sync(f)      (fsync(fileno(f)) == 0 ? 0 : -1)
#  define fs_remove(p)    remove(p)
#  define fs_rename(a, b)  rename((a), (b))
#  define FS_SEP(c)       ((c) == '/')
#endif

/* Longest relative path a request may name, and the absolute form we build. */
#define FS_PATH_MAX   900
#define FS_FULL_MAX   1400
#define FS_STRIPES    64
#define FS_BUF_MAX    (4u * 1024u * 1024u)   /* ceiling for the chunk setting */
#define FS_CALL_PATH_MAX 2048               /* one call's path block (RENAME: 2) */

typedef struct FsHandle {
    int      used;            /* published in the table (false again on close) */
    int      closing;         /* close started: free when refs drops to 0 */
    int      refs;            /* operations in flight on this handle */
    uint16_t vm_id;           /* the ONE VM that may use it */
    uint32_t value;           /* the number the guest holds (generation|index) */
    uint16_t generation;
    FILE    *fp;
    uint8_t  mode;
    uint64_t pos;             /* this handle's own cursor (SEEK, APPEND) */
    uint64_t written_end;     /* highest byte this handle has written, or the
                               * size it saw at OPEN: FLUSH cuts the file there,
                               * which is what the old whole-file image did */
    int      dirty;           /* 1 = a WRITE put bytes through this handle */
    uint8_t *buf;             /* this handle's chunk buffer (g_chunk bytes) */
    char     path[FS_PATH_MAX];   /* root-relative, for the stripe lock + logs */
    pthread_mutex_t mtx;
} FsHandle;

static pthread_mutex_t g_tbl_mtx = PTHREAD_MUTEX_INITIALIZER;
static FsHandle *g_tbl = NULL;
static int       g_cap = 0;        /* slots allocated */
static int       g_live = 0;       /* handles currently open */
static char      g_root[FS_FULL_MAX];
static uint32_t  g_chunk = 4096;
static int       g_ready = 0;
static pthread_mutex_t g_stripe[FS_STRIPES];
static int       g_stripe_ready = 0;

/* ---------- little endian helpers (the wire, never a struct) ---------- */

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One VM word (davm.h): 8 bytes at VM_SIZE=64, 4 at 32. The FILE header is an
 * array of these, so field i sits at i * DAVM_WORD_BYTES and the host and the
 * guest agree byte for byte in both builds. */
static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < DAVM_WORD_BYTES; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;         p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < DAVM_WORD_BYTES; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* One field of the wire: field i sits at i VM words (davm.h, FILE). A narrow
 * field (kind, mode) is a word too - its low bytes hold it - so every read
 * below is the same call and no offset is ever hand-computed. */
#define FW_REQ_KIND       0
#define FW_REQ_FLAGS      1
#define FW_REQ_STATUS     2
#define FW_REQ_ID         3
#define FW_REQ_HANDLE     4
#define FW_REQ_OFFSET     5
#define FW_REQ_LENGTH     6
#define FW_REQ_VM_OFFSET  7
#define FW_REQ_MODE       8
#define FW_REQ_PATH_LEN   9

static uint64_t fw(const uint8_t *d, int i) { return le64(d + DAVM_WORD_BYTES * i); }

/* One answer header, always the same 7 words: unused fields are 0. */
static size_t rsp(uint8_t *out, size_t cap, uint8_t kind, uint16_t status,
                  uint32_t reqid, uint32_t handle, uint64_t size, uint32_t count)
{
    if (cap < DAVM_FILE_HDR_RSP) return 0;
    memset(out, 0, DAVM_FILE_HDR_RSP);
    put64(out + DAVM_WORD_BYTES * 0, kind);
    put64(out + DAVM_WORD_BYTES * 1, 0);          /* flags */
    put64(out + DAVM_WORD_BYTES * 2, status);
    put64(out + DAVM_WORD_BYTES * 3, reqid);
    put64(out + DAVM_WORD_BYTES * 4, handle);
    put64(out + DAVM_WORD_BYTES * 5, size);
    put64(out + DAVM_WORD_BYTES * 6, count);
    return DAVM_FILE_HDR_RSP;
}

/* ---------- errno -> status ---------- */

static uint16_t io_status(int e)
{
    switch (e) {
    case ENOENT:  return DAVM_FILE_ERR_NOENT;
    case ENOTDIR: return DAVM_FILE_ERR_NOTDIR;
    case EACCES:  return DAVM_FILE_ERR_ACCESS;
    case EPERM:   return DAVM_FILE_ERR_ACCESS;
    case EEXIST:  return DAVM_FILE_ERR_EXISTS;
    case ENOSPC:  return DAVM_FILE_ERR_NO_SPACE;
#ifdef EFBIG
    case EFBIG:   return DAVM_FILE_ERR_TOO_LARGE;
#endif
#ifdef EISDIR
    case EISDIR:  return DAVM_FILE_ERR_ISDIR;
#endif
#ifdef ENAMETOOLONG
    case ENAMETOOLONG: return DAVM_FILE_ERR_BAD_REQ;
#endif
    default:      return DAVM_FILE_ERR_IO;
    }
}

/* ---------- paths ---------- */

static int path_canon(const char *in, char *out, size_t cap)
{
#ifdef _WIN32
    return _fullpath(out, in, cap) ? 0 : -1;
#else
    (void)cap;                         /* glibc sizes it with PATH_MAX */
    return realpath(in, out) ? 0 : -1;
#endif
}

static int path_inside_root(const char *p)
{
    size_t rl = strlen(g_root);
    if (rl == 0) return 0;
#ifdef _WIN32
    if (_strnicmp(p, g_root, rl) != 0) return 0;
#else
    if (strncmp(p, g_root, rl) != 0) return 0;
#endif
    if (p[rl] == '\0') return 1;
    return FS_SEP(p[rl]) ? 1 : 0;
}

/* A guest path: relative, '/'-separated, no empty/'.'/'..' component, no
 * backslash, no drive letter, no control byte. Rejecting ".." outright is the
 * simplest rule that cannot be walked around. */
static uint16_t rel_check(const char *rel)
{
    size_t n = strlen(rel);
    if (n == 0 || n >= FS_PATH_MAX) return DAVM_FILE_ERR_BAD_REQ;
    if (FS_SEP(rel[0])) return DAVM_FILE_ERR_ACCESS;
    if (n >= 2 && rel[1] == ':') return DAVM_FILE_ERR_ACCESS;

    const char *s = rel;
    for (;;) {
        const char *e = s;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - s);
        if (len == 0) return DAVM_FILE_ERR_BAD_REQ;            /* empty component */
        if (len == 1 && s[0] == '.') return DAVM_FILE_ERR_BAD_REQ;
        if (len == 2 && s[0] == '.' && s[1] == '.') return DAVM_FILE_ERR_ACCESS;
        for (const char *q = s; q < e; q++) {
            unsigned char c = (unsigned char)*q;
            if (c < 0x20 || c == '\\' || c == ':') return DAVM_FILE_ERR_ACCESS;
        }
        if (*e == '\0') break;
        s = e + 1;
        if (*s == '\0') return DAVM_FILE_ERR_BAD_REQ;          /* trailing '/' */
    }
    return DAVM_FILE_OK;
}

/*
 * Turn the request's path bytes into an absolute path under the root.
 *
 * The parent directory is canonicalised (realpath) and must land inside the
 * root; the last component is appended to it afterwards. That is what keeps a
 * symlinked directory from walking out of the root, while still allowing a
 * CREATE of a name that does not exist yet. When the target itself exists it
 * is canonicalised too, which catches a final symlink pointing elsewhere.
 */
static uint16_t path_resolve(const uint8_t *raw, uint16_t raw_len, int must_exist,
                             char *out, size_t cap, int *exists_out)
{
    char rel[FS_PATH_MAX];
    char parent[FS_PATH_MAX];
    char cand[FS_FULL_MAX];
    char cparent[FS_FULL_MAX];

    if (raw_len == 0 || raw_len >= FS_PATH_MAX) return DAVM_FILE_ERR_BAD_REQ;
    if (memchr(raw, 0, raw_len) != NULL) return DAVM_FILE_ERR_BAD_REQ;
    memcpy(rel, raw, raw_len);
    rel[raw_len] = '\0';

    uint16_t st = rel_check(rel);
    if (st != DAVM_FILE_OK) return st;

    const char *slash = strrchr(rel, '/');
    const char *base;
    if (slash) {
        size_t plen = (size_t)(slash - rel);
        memcpy(parent, rel, plen);
        parent[plen] = '\0';
        base = slash + 1;
    } else {
        parent[0] = '\0';
        base = rel;
    }

    size_t need = strlen(g_root) + 1 + strlen(parent) + 1;
    if (need > sizeof cand) return DAVM_FILE_ERR_BAD_REQ;
    if (parent[0] != '\0') {
        strcpy(cand, g_root);
        strcat(cand, "/");
        strcat(cand, parent);
    } else {
        strcpy(cand, g_root);
    }

    if (path_canon(cand, cparent, sizeof cparent) != 0)
        return DAVM_FILE_ERR_NOENT;
    if (!path_inside_root(cparent))
        return DAVM_FILE_ERR_ACCESS;

    if (strlen(cparent) + 1 + strlen(base) + 1 > cap) return DAVM_FILE_ERR_BAD_REQ;
    strcpy(out, cparent);
    strcat(out, "/");
    strcat(out, base);

    FS_STAT_T sb;
    int ex = (fs_stat(out, &sb) == 0);
    if (exists_out) *exists_out = ex;
    if (ex) {
        char cfull[FS_FULL_MAX];
        if (path_canon(out, cfull, sizeof cfull) != 0) return DAVM_FILE_ERR_IO;
        if (!path_inside_root(cfull)) return DAVM_FILE_ERR_ACCESS;
    } else if (must_exist) {
        return DAVM_FILE_ERR_NOENT;
    }
    return DAVM_FILE_OK;
}

/* ---------- handle table ---------- */

/* Must be called with g_tbl_mtx held. */
static void h_maybe_free_locked(FsHandle *h)
{
    if (h->used || !h->closing || h->refs != 0) return;
    pthread_mutex_destroy(&h->mtx);
    free(h->buf);
    memset(h, 0, sizeof *h);
    g_live--;
}

/* Install a new handle for vm_id. Returns the guest-visible value, 0 on
 * failure (0 is never a valid handle, so it doubles as "no handle"). */
static uint32_t h_install(uint16_t vm_id, FILE *fp, uint8_t mode, const char *rel,
                          uint64_t size)
{
    uint32_t value = 0;
    pthread_mutex_lock(&g_tbl_mtx);
    if (g_live >= g_cap && g_cap >= (int)((uint32_t)0xFFFF)) {
        pthread_mutex_unlock(&g_tbl_mtx);
        return 0;
    }
    int idx = -1;
    for (int i = 0; i < g_cap; i++)
        if (!g_tbl[i].used && !g_tbl[i].closing) { idx = i; break; }
    if (idx < 0) {
        /* grow: the table is small (handles are per VM, not per request) */
        int ncap = g_cap ? g_cap * 2 : 16;
        if (ncap > 0xFFFF) ncap = 0xFFFF;
        if (ncap <= g_cap) { pthread_mutex_unlock(&g_tbl_mtx); return 0; }
        FsHandle *n = (FsHandle *)realloc(g_tbl, (size_t)ncap * sizeof *n);
        if (!n) { pthread_mutex_unlock(&g_tbl_mtx); return 0; }
        memset(n + g_cap, 0, (size_t)(ncap - g_cap) * sizeof *n);
        g_tbl = n;
        idx = g_cap;
        g_cap = ncap;
    }
    /* One chunk buffer per handle, not one per node: two VMs on two threads
     * used to share it, which interleaved their bytes across a 4 KB copy. */
    uint8_t *buf = (uint8_t *)malloc(g_chunk ? g_chunk : 4096);
    if (!buf) { pthread_mutex_unlock(&g_tbl_mtx); return 0; }
    FsHandle *h = &g_tbl[idx];
    uint16_t gen = (uint16_t)(h->generation + 1);
    if (gen == 0) gen = 1;                 /* generation 0 is reserved */
    memset(h, 0, sizeof *h);
    h->generation = gen;
    h->value = ((uint32_t)gen << 16) | (uint32_t)(idx + 1);
    h->vm_id = vm_id;
    h->fp = fp;
    h->mode = mode;
    h->written_end = size;
    h->buf = buf;
    snprintf(h->path, sizeof h->path, "%s", rel);
    pthread_mutex_init(&h->mtx, NULL);
    h->used = 1;
    g_live++;
    value = h->value;
    pthread_mutex_unlock(&g_tbl_mtx);
    return value;
}

/* Look a handle up for vm_id and take a reference on it. NULL = not usable. */
static FsHandle *h_get(uint16_t vm_id, uint32_t value)
{
    uint32_t idx = (value & 0xFFFFu);
    if (idx == 0 || idx > (uint32_t)g_cap) return NULL;
    FsHandle *h = &g_tbl[idx - 1];
    pthread_mutex_lock(&g_tbl_mtx);
    if (!h->used || h->closing || h->value != value || h->vm_id != vm_id) {
        pthread_mutex_unlock(&g_tbl_mtx);
        return NULL;
    }
    h->refs++;
    pthread_mutex_unlock(&g_tbl_mtx);
    return h;
}

static void h_put(FsHandle *h)
{
    pthread_mutex_lock(&g_tbl_mtx);
    if (h->refs > 0) h->refs--;
    h_maybe_free_locked(h);
    pthread_mutex_unlock(&g_tbl_mtx);
}

/* ---------- putting a handle's bytes on disk ---------- */

/* Put this handle's bytes on the disk. This is FLUSH, and CLOSE does it too, so
 * a program that never flushes still gets a correct file. Called with h->mtx
 * held and h->fp set. */
static int fs_flush(FsHandle *h)
{
    if (!h->fp) return -1;
    /* Nothing was written through this handle: there is no tail to cut and
     * nothing to sync, and a read-only FILE must not be truncated at all. */
    if (!h->dirty) return fflush(h->fp) == 0 ? 0 : -1;
    if (fflush(h->fp) != 0) return -1;
    /* Cut a tail longer than what this handle wrote, so the file holds exactly
     * the bytes the program produced (the whole-file image did the same). */
    if (fs_truncate(h->fp, (int64_t)h->written_end) != 0) return -1;
    if (fs_sync(h->fp) != 0) return -1;    /* FLUSH means on disk, not in a buffer */
    h->dirty = 0;
    return 0;
}

/* Unpublish a handle and close its FILE once no operation is inside it. */
static int h_close(FsHandle *h)
{
    FILE *fp;
    pthread_mutex_lock(&g_tbl_mtx);
    if (!h->used) { pthread_mutex_unlock(&g_tbl_mtx); return -1; }
    h->used = 0;
    h->closing = 1;
    pthread_mutex_unlock(&g_tbl_mtx);

    /* Wait for an operation already inside this handle (it holds h->mtx), and
     * put its bytes on disk before the file goes away: a guest that never asked
     * for FLUSH still gets everything it wrote. */
    pthread_mutex_lock(&h->mtx);
    int flushed = 1;
    if (h->fp) flushed = fs_flush(h) == 0;
    fp = h->fp;
    h->fp = NULL;
    pthread_mutex_unlock(&h->mtx);

    int rc = 0;
    if (fp) rc = fclose(fp);
    if (!flushed) rc = -1;

    pthread_mutex_lock(&g_tbl_mtx);
    h_maybe_free_locked(h);
    pthread_mutex_unlock(&g_tbl_mtx);
    return rc == 0 ? 0 : -1;
}

static uint32_t stripe_of(const char *path)
{
    uint32_t hv = 2166136261u;
    for (const char *p = path; *p; p++) { hv ^= (uint8_t)*p; hv *= 16777619u; }
    return hv % FS_STRIPES;
}

/* ---------- configuration ---------- */

static uint32_t env_u32(const char *name, uint32_t dflt)
{
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    long n = strtol(v, NULL, 10);
    if (n <= 0) return dflt;
    return (uint32_t)n;
}

int file_service_init(const char *root, uint32_t chunk, uint32_t max_handles)
{
    if (g_ready) return 0;

    const char *r = (root && *root) ? root : getenv("DAVM_FILE_ROOT");
    if (!r || !*r) r = ".";

    if (path_canon(r, g_root, sizeof g_root) != 0) {
        fprintf(stderr, "[file] root not found: %s\n", r);
        return -1;
    }
    FS_STAT_T sb;
    if (fs_stat(g_root, &sb) != 0 || !FS_ISDIR(sb.st_mode)) {
        fprintf(stderr, "[file] root is not a directory: %s\n", g_root);
        return -1;
    }
    size_t rl = strlen(g_root);
#ifdef _WIN32
    while (rl > 3 && FS_SEP(g_root[rl - 1])) g_root[--rl] = '\0';
#else
    while (rl > 1 && FS_SEP(g_root[rl - 1])) g_root[--rl] = '\0';
#endif

    if (chunk == 0) chunk = env_u32("DAVM_FILE_CHUNK", 4096);
    if (chunk < 256) chunk = 256;
    if (chunk > FS_BUF_MAX) chunk = FS_BUF_MAX;
    g_chunk = chunk;

    if (max_handles == 0) max_handles = env_u32("DAVM_FILE_HANDLES", 256);
    if (max_handles < 4) max_handles = 4;
    if (max_handles > 0xFFFF) max_handles = 0xFFFF;

    g_tbl = (FsHandle *)calloc(max_handles, sizeof *g_tbl);
    if (!g_tbl) {
        fprintf(stderr, "[file] out of memory (handles=%u chunk=%u)\n",
                (unsigned)max_handles, (unsigned)g_chunk);
        return -1;
    }
    g_cap = (int)max_handles;

    if (!g_stripe_ready) {
        for (int i = 0; i < FS_STRIPES; i++) pthread_mutex_init(&g_stripe[i], NULL);
        g_stripe_ready = 1;
    }

    g_ready = 1;
    fprintf(stderr, "[file] service ready: root=%s chunk=%u handles=%u\n",
            g_root, (unsigned)g_chunk, (unsigned)max_handles);
    return 0;
}

void file_service_shutdown(void)
{
    if (!g_ready) return;
    for (int i = 0; i < g_cap; i++) {
        FsHandle *h = &g_tbl[i];
        pthread_mutex_lock(&g_tbl_mtx);
        const int used = h->used;
        pthread_mutex_unlock(&g_tbl_mtx);
        /* h_close puts the handle's bytes on disk and closes the FILE. */
        if (used) h_close(h);
    }
    free(g_tbl); g_tbl = NULL;
    g_cap = 0; g_live = 0;
    g_ready = 0;
}

const char *file_service_root(void) { return g_ready ? g_root : ""; }
uint32_t file_service_chunk(void) { return g_chunk; }

/* ---------- operations ---------- */

/* One file operation, DECODED. The FCALLR path fills this straight from its
 * arguments; the (legacy) message path fills it from a request record. Every
 * operation reads the values from here, so a 64-bit offset is never re-encoded
 * into VM words on the import path - that is what truncated it at 4 GiB in a
 * 32-bit build. `path` is `path_len` bytes and is NOT NUL-terminated. */
typedef struct {
    uint32_t       handle;
    uint64_t       off;
    uint32_t       len;
    uint32_t       vm_off;
    uint32_t       mode;
    const uint8_t *path;
    uint32_t       path_len;
} FileSvcReq;

static uint16_t op_open(uint16_t vm_id, const FileSvcReq *rq,
                        uint32_t *out_handle, uint64_t *out_size)
{
    const uint16_t mode = (uint16_t)rq->mode;
    const char *fmode;
    int must_exist;

    switch (mode) {
    case DAVM_FILE_MODE_READ:       fmode = "rb";  must_exist = 1; break;
    case DAVM_FILE_MODE_WRITE:      fmode = "r+b"; must_exist = 1; break;
    case DAVM_FILE_MODE_READ_WRITE: fmode = "r+b"; must_exist = 1; break;
    case DAVM_FILE_MODE_CREATE:     fmode = "w+b"; must_exist = 0; break;
    case DAVM_FILE_MODE_APPEND:
        /* Deliberately NOT "a+b": O_APPEND would put every write at the end,
         * and op_write has to seek to the position it computed itself. APPEND
         * is emulated there (off = end of file). */
        fmode = "r+b"; must_exist = 0;
        break;
    default: return DAVM_FILE_ERR_BAD_REQ;
    }

    char full[FS_FULL_MAX];
    int exists = 0;
    uint16_t st = path_resolve(rq->path, rq->path_len, must_exist, full, sizeof full, &exists);
    if (st != DAVM_FILE_OK) return st;

    /* A directory is never a file handle, whatever the mode. */
    FS_STAT_T sb;
    if (exists && fs_stat(full, &sb) == 0 && FS_ISDIR(sb.st_mode))
        return DAVM_FILE_ERR_ISDIR;

    errno = 0;
    FILE *fp = fopen(full, fmode);
    /* APPEND opens an existing file read/write (see above); a missing one is
     * created here rather than by O_APPEND. */
    if (!fp && mode == DAVM_FILE_MODE_APPEND) fp = fopen(full, "w+b");
    if (!fp) return io_status(errno);

    int64_t size = 0;
    if (fs_seek_end(fp) != 0) { fclose(fp); return DAVM_FILE_ERR_IO; }
    size = fs_tell(fp);
    if (size < 0) size = 0;
    if (fs_seek(fp, 0) != 0) { fclose(fp); return DAVM_FILE_ERR_IO; }

    const char *base = full;
    /* the root-relative name, for the stripe lock and the log */
    {
        size_t rl = strlen(g_root);
        base = (strncmp(full, g_root, rl) == 0 && FS_SEP(full[rl])) ? full + rl + 1 : full;
    }
    char rel[FS_PATH_MAX];
    if (strlen(base) >= sizeof rel) { fclose(fp); return DAVM_FILE_ERR_BAD_REQ; }
    strcpy(rel, base);

    uint32_t hv = h_install(vm_id, fp, (uint8_t)mode, rel, (uint64_t)size);
    if (hv == 0) { fclose(fp); return DAVM_FILE_ERR_IO; }

    *out_handle = hv;
    *out_size = (uint64_t)size;
    return DAVM_FILE_OK;
}

static uint16_t op_read(uint16_t vm_id, const FileSvcReq *rq, const FileSvcMem *mem,
                        uint32_t *out_handle, uint32_t *out_count, uint64_t *out_pos)
{
    const uint32_t value = rq->handle;
    const uint64_t off = rq->off;
    const uint32_t want = rq->len;
    const uint32_t vm_off = rq->vm_off;
    *out_handle = value;
    *out_count = 0;
    *out_pos = off;

    if (want == 0) return DAVM_FILE_OK;
    if (!mem || !mem->read || !mem->write) return DAVM_FILE_ERR_BAD_REQ;
    if ((uint64_t)vm_off + (uint64_t)want > (uint64_t)mem->size) return DAVM_FILE_ERR_RANGE;

    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;

    uint32_t done = 0;
    uint16_t st = DAVM_FILE_OK;

    pthread_mutex_lock(&h->mtx);
    if (!h->fp) {
        st = DAVM_FILE_ERR_HANDLE;
    } else if (fs_seek(h->fp, off) != 0) {
        st = DAVM_FILE_ERR_RANGE;
    } else {
        while (done < want) {
            uint32_t n = want - done;
            if (n > g_chunk) n = g_chunk;
            size_t got = fread(h->buf, 1, n, h->fp);
            if (got > 0 && mem->write(mem->user, vm_off + done, h->buf, (uint32_t)got) != 0) {
                st = DAVM_FILE_ERR_RANGE;
                break;
            }
            done += (uint32_t)got;
            if (got < n) {                 /* EOF (or a read error, checked below) */
                if (ferror(h->fp)) st = io_status(errno);
                break;
            }
        }
        /* A READ is POSITIONAL: it must not move this handle's cursor, or two
         * sequential reads would depend on each other's sizes. */
        fs_seek(h->fp, h->pos);
    }
    pthread_mutex_unlock(&h->mtx);

    h_put(h);
    *out_count = done;
    *out_pos = off + done;
    return st;
}

static uint16_t op_write(uint16_t vm_id, const FileSvcReq *rq, const FileSvcMem *mem,
                         uint32_t *out_handle, uint32_t *out_count, uint64_t *out_pos)
{
    const uint32_t value = rq->handle;
    uint64_t off = rq->off;
    const uint32_t have = rq->len;
    const uint32_t vm_off = rq->vm_off;
    *out_handle = value;
    *out_count = 0;
    *out_pos = off;

    if (have == 0) return DAVM_FILE_OK;
    if (!mem || !mem->read) return DAVM_FILE_ERR_BAD_REQ;
    if ((uint64_t)vm_off + (uint64_t)have > (uint64_t)mem->size) return DAVM_FILE_ERR_RANGE;

    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;

    uint32_t done = 0;
    uint16_t st = DAVM_FILE_OK;
    const uint32_t stripe = stripe_of(h->path);

    /* Same-path writes are serialised on one stripe lock; different files never
     * wait for each other. Overlapping ranges: the request served last wins. */
    pthread_mutex_lock(&g_stripe[stripe]);
    pthread_mutex_lock(&h->mtx);
    if (!h->fp) {
        st = DAVM_FILE_ERR_HANDLE;
    } else {
        if (h->mode == DAVM_FILE_MODE_APPEND) {
            if (fs_seek_end(h->fp) != 0) st = DAVM_FILE_ERR_IO;
            off = (uint64_t)(fs_tell(h->fp) < 0 ? 0 : fs_tell(h->fp));
        } else if (fs_seek(h->fp, off) != 0) {
            st = DAVM_FILE_ERR_RANGE;
        }
        while (st == DAVM_FILE_OK && done < have) {
            uint32_t n = have - done;
            if (n > g_chunk) n = g_chunk;
            if (mem->read(mem->user, vm_off + done, h->buf, n) != 0) {
                st = DAVM_FILE_ERR_RANGE;
                break;
            }
            size_t put = fwrite(h->buf, 1, n, h->fp);
            done += (uint32_t)put;
            if (put < n) { st = io_status(errno ? errno : ENOSPC); break; }
        }
        if (h->fp) {
            fflush(h->fp);                 /* another handle sees it at once */
            /* Positional like READ: only SEEK and APPEND move the cursor. */
            h->pos = (h->mode == DAVM_FILE_MODE_APPEND) ? off + done : h->pos;
            fs_seek(h->fp, h->pos);
            /* FLUSH cuts the file here, so track the highest byte written. */
            if (done) h->dirty = 1;
            if (off + done > h->written_end) h->written_end = off + done;
        }
    }
    pthread_mutex_unlock(&h->mtx);
    pthread_mutex_unlock(&g_stripe[stripe]);

    h_put(h);
    *out_count = done;
    *out_pos = off + done;
    return st;
}

static uint16_t op_seek(uint16_t vm_id, const FileSvcReq *rq, uint32_t *out_handle,
                        uint64_t *out_size)
{
    const uint32_t value = rq->handle;
    const int64_t arg = (int64_t)rq->off;      /* signed: CURRENT may go back */
    const uint16_t origin = (uint16_t)rq->mode;
    *out_handle = value;
    *out_size = 0;

    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;

    uint16_t st = DAVM_FILE_OK;
    int64_t pos = 0;
    pthread_mutex_lock(&h->mtx);
    if (!h->fp) {
        st = DAVM_FILE_ERR_HANDLE;
    } else {
        int64_t base;
        switch (origin) {
        case DAVM_FILE_SEEK_BEGIN:   base = 0; break;
        case DAVM_FILE_SEEK_CURRENT: base = fs_tell(h->fp); break;
        case DAVM_FILE_SEEK_END:
            if (fs_seek_end(h->fp) != 0) { st = DAVM_FILE_ERR_IO; break; }
            base = fs_tell(h->fp);
            break;
        default:
            st = DAVM_FILE_ERR_BAD_REQ;
            base = 0;
            break;
        }
        if (st == DAVM_FILE_OK) {
            pos = base + arg;
            if (base < 0 || pos < 0) st = DAVM_FILE_ERR_RANGE;
            else if (fs_seek(h->fp, pos) != 0) st = DAVM_FILE_ERR_RANGE;
            else h->pos = (uint64_t)pos;
        }
    }
    pthread_mutex_unlock(&h->mtx);
    h_put(h);
    if (st == DAVM_FILE_OK) *out_size = (uint64_t)pos;
    return st;
}

static uint16_t op_close(uint16_t vm_id, const FileSvcReq *rq)
{
    const uint32_t value = rq->handle;
    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;
    /* h_close unpublishes it first, so a second CLOSE gets ERR_HANDLE. */
    int rc = h_close(h);
    h_put(h);
    return rc == 0 ? DAVM_FILE_OK : DAVM_FILE_ERR_IO;
}

static uint16_t op_truncate(uint16_t vm_id, const FileSvcReq *rq, uint64_t *out_size)
{
    const uint32_t value = rq->handle;
    const uint64_t want = rq->off;             /* the new length */
    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;

    pthread_mutex_lock(&h->mtx);
    uint16_t st = DAVM_FILE_ERR_HANDLE;
    if (h->fp) {
        st = DAVM_FILE_ERR_IO;
        /* The bytes are positional: flush what a WRITE left in the stdio
         * buffer first, or the cut would lose them. */
        if (fflush(h->fp) == 0 && fs_truncate(h->fp, (int64_t)want) == 0 &&
            fs_sync(h->fp) == 0) {
            /* written_end follows the cut: a later FLUSH truncates to it, so a
             * file this handle shrank must not grow back on close. */
            h->written_end = want;
            if (h->pos > want) h->pos = want;
            h->dirty = 0;
            *out_size = want;
            st = DAVM_FILE_OK;
        }
    }
    pthread_mutex_unlock(&h->mtx);
    h_put(h);
    return st;
}

static uint16_t op_flush(uint16_t vm_id, const FileSvcReq *rq, uint64_t *out_size)
{
    const uint32_t value = rq->handle;
    FsHandle *h = h_get(vm_id, value);
    if (!h) return DAVM_FILE_ERR_HANDLE;

    pthread_mutex_lock(&h->mtx);
    uint16_t st = DAVM_FILE_ERR_HANDLE;
    if (h->fp) {
        st = fs_flush(h) == 0 ? DAVM_FILE_OK : DAVM_FILE_ERR_IO;
        if (st == DAVM_FILE_OK)
            *out_size = h->written_end;
    }
    pthread_mutex_unlock(&h->mtx);
    h_put(h);
    return st;
}

static uint16_t op_stat(const FileSvcReq *rq, uint64_t *out_size, uint32_t *out_type)
{
    char full[FS_FULL_MAX];
    uint16_t st = path_resolve(rq->path, rq->path_len, 1, full, sizeof full, NULL);
    if (st != DAVM_FILE_OK) return st;

    FS_STAT_T sb;
    if (fs_stat(full, &sb) != 0) return io_status(errno);
    *out_size = (uint64_t)sb.st_size;
    if (FS_ISDIR(sb.st_mode))            *out_type = DAVM_FILE_TYPE_DIR;
    else if ((sb.st_mode & 0170000) == 0100000) *out_type = DAVM_FILE_TYPE_FILE;
    else                                 *out_type = DAVM_FILE_TYPE_OTHER;
    return DAVM_FILE_OK;
}

static uint16_t op_delete(const FileSvcReq *rq)
{
    char full[FS_FULL_MAX];
    uint16_t st = path_resolve(rq->path, rq->path_len, 1, full, sizeof full, NULL);
    if (st != DAVM_FILE_OK) return st;

    FS_STAT_T sb;
    if (fs_stat(full, &sb) != 0) return io_status(errno);
    if (FS_ISDIR(sb.st_mode)) return DAVM_FILE_ERR_ISDIR;   /* no rmdir here */
    if (fs_remove(full) != 0) return io_status(errno);
    return DAVM_FILE_OK;
}

static uint16_t op_rename(const FileSvcReq *rq)
{
    /* the payload block is [len1 u16][from][len2 u16][to]: two paths, each length
     * explicit, because a path may contain any byte the filesystem allows */
    const uint8_t *blk = rq->path;
    const uint32_t plen = rq->path_len;
    if (plen < 4) return DAVM_FILE_ERR_BAD_REQ;
    const uint16_t l1 = le16(blk);
    if ((uint32_t)2 + l1 + 2 > plen) return DAVM_FILE_ERR_BAD_REQ;
    const uint16_t l2 = le16(blk + 2 + l1);
    if ((uint32_t)2 + l1 + 2 + l2 > plen) return DAVM_FILE_ERR_BAD_REQ;

    char from[FS_FULL_MAX];
    char to[FS_FULL_MAX];
    uint16_t st = path_resolve(blk + 2, l1, 1, from, sizeof from, NULL);
    if (st != DAVM_FILE_OK) return st;
    st = path_resolve(blk + 2 + l1 + 2, l2, 0, to, sizeof to, NULL);
    if (st != DAVM_FILE_OK) return st;

    /* the target must be free: a commit renames a finished temporary onto an unused
     * name, and overwriting a good file on purpose is a mistake, not a feature */
    FS_STAT_T sb;
    if (fs_stat(to, &sb) == 0) return DAVM_FILE_ERR_EXISTS;
    if (fs_rename(from, to) != 0) return io_status(errno);
    return DAVM_FILE_OK;
}

static uint16_t op_mkdir(const FileSvcReq *rq)
{
    char full[FS_FULL_MAX];
    int exists = 0;
    uint16_t st = path_resolve(rq->path, rq->path_len, 0, full, sizeof full, &exists);
    if (st != DAVM_FILE_OK) return st;
    if (exists) return DAVM_FILE_ERR_EXISTS;
    if (fs_mkdir(full) != 0) return io_status(errno);
    return DAVM_FILE_OK;
}

/* ---------- the one place a kind is dispatched ----------------------------- */

typedef struct {
    uint16_t status;
    uint32_t handle;
    uint64_t size;
    uint32_t count;
} FileSvcResult;

/* Run one operation. Both entry points come here: the import path with values
 * straight from the guest, the message path with values decoded from a record.
 * The RESULT is values too - formatting it into words is each entry point's own
 * business, so a 64-bit size is never squeezed through a word on the way here. */
static void file_service_do(uint16_t vm_id, uint8_t kind, const FileSvcReq *rq,
                            const FileSvcMem *mem, FileSvcResult *res)
{
    res->status = DAVM_FILE_ERR_BAD_REQ;
    res->handle = rq->handle;
    res->size   = 0;
    res->count  = 0;
    if (!g_ready) { res->status = DAVM_FILE_ERR_IO; return; }

    switch (kind) {
    case DAVM_FILE_OPEN: {
        uint32_t hv = 0;
        res->status = op_open(vm_id, rq, &hv, &res->size);
        res->handle = hv;
        break;
    }
    case DAVM_FILE_READ:
        res->status = op_read(vm_id, rq, mem, &res->handle, &res->count, &res->size);
        break;
    case DAVM_FILE_WRITE:
        res->status = op_write(vm_id, rq, mem, &res->handle, &res->count, &res->size);
        break;
    case DAVM_FILE_SEEK:
        res->status = op_seek(vm_id, rq, &res->handle, &res->size);
        break;
    case DAVM_FILE_CLOSE:
        res->status = op_close(vm_id, rq);
        break;
    case DAVM_FILE_FLUSH:
        res->status = op_flush(vm_id, rq, &res->size);
        break;
    case DAVM_FILE_TRUNCATE:
        res->status = op_truncate(vm_id, rq, &res->size);
        break;
    case DAVM_FILE_STAT: {
        uint32_t type = 0;
        res->status = op_stat(rq, &res->size, &type);
        res->count = type;
        break;
    }
    case DAVM_FILE_DELETE:
        res->status = op_delete(rq);
        break;
    case DAVM_FILE_MKDIR:
        res->status = op_mkdir(rq);
        break;
    case DAVM_FILE_RENAME:
        res->status = op_rename(rq);
        break;
    default:
        break;
    }
}

/* ---------- the message entry point (kind 14, legacy) --------------------- */

/* DAVM_FILE_HDR_REQ is an array of VM words, so a 32-bit build reads a 64-bit
 * field as its low word. Nothing in the tree sends this any more - file.dasic
 * is FCALLR - and the import path below does not go through it. */
size_t file_service_request(uint16_t vm_id, const uint8_t *req, uint16_t req_len,
                            const FileSvcMem *mem, uint8_t *out, size_t out_cap)
{
    if (out_cap < DAVM_FILE_HDR_RSP) return 0;

    /* The kind is the low byte of the first word (little endian), so a short
     * request can still be answered with the right kind. */
    const uint8_t kind = req_len >= 1 ? req[0] : 0;
    if (req_len < DAVM_FILE_HDR_REQ)
        return rsp(out, out_cap, kind, DAVM_FILE_ERR_BAD_REQ, 0, 0, 0, 0);

    FileSvcReq rq;
    rq.handle   = (uint32_t)fw(req, FW_REQ_HANDLE);
    rq.off      = fw(req, FW_REQ_OFFSET);
    rq.len      = (uint32_t)fw(req, FW_REQ_LENGTH);
    rq.vm_off   = (uint32_t)fw(req, FW_REQ_VM_OFFSET);
    rq.mode     = (uint32_t)fw(req, FW_REQ_MODE);
    rq.path_len = (uint32_t)fw(req, FW_REQ_PATH_LEN);
    rq.path     = req + DAVM_FILE_HDR_REQ;
    if ((uint32_t)DAVM_FILE_HDR_REQ + rq.path_len > (uint32_t)req_len)
        return rsp(out, out_cap, kind, DAVM_FILE_ERR_BAD_REQ, 0, 0, 0, 0);

    FileSvcResult res;
    file_service_do(vm_id, kind, &rq, mem, &res);
    return rsp(out, out_cap, kind, res.status, (uint32_t)fw(req, FW_REQ_ID),
               res.handle, res.size, res.count);
}

/* ---------- the synchronous entry point (host imports 65..74) ------------- */

/* One file operation, called from the guest's own thread by the FCALLR block.
 * The values arrive as C types, so a 64-bit offset stays 64-bit at every VM
 * width: there is no record to pack it into on this path. Returns the answer
 * length (0 when `out` was NULL). */
size_t file_service_call(uint16_t vm_id, uint32_t kind, uint32_t handle,
                         uint64_t offset, uint32_t length, uint32_t vm_offset,
                         uint32_t mode, const uint8_t *path, uint16_t path_len,
                         const FileSvcMem *mem, FileSvcOut *out)
{
    if (!out) return 0;
    out->status = DAVM_FILE_ERR_BAD_REQ;
    out->handle = handle;
    out->size   = 0;
    out->count  = 0;

    FileSvcReq rq;
    rq.handle   = handle;
    rq.off      = offset;
    rq.len      = length;
    rq.vm_off   = vm_offset;
    rq.mode     = mode;
    rq.path     = path;
    rq.path_len = path_len;

    FileSvcResult res;
    file_service_do(vm_id, (uint8_t)kind, &rq, mem, &res);

    out->status = res.status;
    out->handle = res.handle;
    out->size   = res.size;
    out->count  = res.count;
    return DAVM_FILE_HDR_RSP;
}

void file_service_release_vm(uint16_t vm_id)
{
    if (!g_ready || !g_tbl) return;

    int closed = 0;
    for (int i = 0; i < g_cap; i++) {
        FsHandle *h = &g_tbl[i];
        pthread_mutex_lock(&g_tbl_mtx);
        int mine = h->used && h->vm_id == vm_id;
        pthread_mutex_unlock(&g_tbl_mtx);
        if (!mine) continue;
        if (h_close(h) == 0) closed++;
    }
    if (closed)
        fprintf(stderr, "[file] vm=%u: closed %d handle(s) on exit\n",
                (unsigned)vm_id, closed);
}
