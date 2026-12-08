/*
 * DAVM host file service - two entry points over one implementation: the
 * synchronous host imports 65..74 (what dasic/runtime/file.dasic calls) and
 * the older one-message-id wire (FILE, 14), kept for guests built before them.
 *
 * The wire layout, the kinds, the modes and the status codes are the DAVM_FILE_*
 * block in davm.h - this header is only the host-side entry point.
 *
 * A backend supplies access to the calling VM's data window through FileSvcMem,
 * because READ writes the bytes it read there and WRITE reads them from there
 * (file data never travels inside a message, nor across the import ABI). That
 * is the only thing the service needs to know about a VM, which is what lets
 * the CPU node and the Intel GPU node share this file unchanged.
 *
 * There is no in-memory image of a file: every READ and WRITE goes to the FILE,
 * and FILE FLUSH (DAVM_FILE_FLUSH) is the durability point - fflush, cut the
 * file to the length this handle wrote, fsync. CLOSE does the same.
 *
 *   if (file_service_init(NULL, 0, 0) != 0) { ... }   // env, or defaults
 *   // the imports (65..74), from the guest's thread:
 *   file_service_call(vm_id, DAVM_FILE_READ, h, off, len, vm_off, 0, NULL, 0,
 *                     &mem, &answer);
 *   // the message path (14, still supported):
 *   n = file_service_request(vm_id, data, len, &mem, rsp, sizeof rsp);
 *   cluster_post_host_msg(vm_id, DAVM_MSG_ID_FILE, (uint16_t)n, rsp);
 *   file_service_release_vm(vm_id);           // VM stopped: close everything
 *
 * Configuration (an argument wins; 0 or NULL means "take the environment, else
 * the default"):
 *   root          DAVM_FILE_ROOT      default "." - the node's working directory
 *   chunk         DAVM_FILE_CHUNK     default 4096, clamped to 256..4 MiB
 *   max_handles   DAVM_FILE_HANDLES   default 256, clamped to 4..65535
 */
#ifndef DAVM_FILE_SERVICE_H
#define DAVM_FILE_SERVICE_H

#include <stdint.h>
#include <stddef.h>

#include "davm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct FileSvcMem {
    void    *user;    /* the caller's VM handle (a VMCtx*, a GPU slot, ...) */
    uint32_t size;    /* bytes in that VM's data window */
    /* Copy `len` bytes of the window at `off` into dst / from src.
     * Return 0 on success, non-zero when the range is not inside the window. */
    int (*read)(void *user, uint32_t off, void *dst, uint32_t len);
    int (*write)(void *user, uint32_t off, const void *src, uint32_t len);
} FileSvcMem;

/* The answer of one synchronous call: the same four values the message path's
 * answer header carries, one VM word each. */
typedef struct FileSvcOut {
    uint16_t status;   /* DAVM_FILE_OK or a DAVM_FILE_ERR_* */
    uint32_t handle;   /* OPEN: the new handle; otherwise the request's */
    uint64_t size;     /* OPEN/STAT: size, SEEK: position, FLUSH: length on disk */
    uint32_t count;    /* READ/WRITE: bytes moved, STAT: the file type */
} FileSvcOut;

/* 0 = ready, -1 = the root is unusable or memory is short (a line is logged). */
int  file_service_init(const char *root, uint32_t chunk, uint32_t max_handles);
void file_service_shutdown(void);

/* Handle one request payload and write the answer header into `out`.
 * Returns the answer length (DAVM_FILE_HDR_RSP), or 0 when `out_cap` is too
 * small. Never returns without a status: an unknown kind is BAD_REQ, a broken
 * request keeps its request_id when it had one. */
size_t file_service_request(uint16_t vm_id, const uint8_t *req, uint16_t req_len,
                            const FileSvcMem *mem, uint8_t *out, size_t out_cap);

/* One synchronous call (the host imports 65..74): the operation's arguments,
 * the caller's window, and `out` for the four answer values. `path` is the
 * caller's path bytes (RENAME: the packed two-name block), never NUL
 * terminated on the way in. Returns DAVM_FILE_HDR_RSP, or 0 when `out` is NULL.
 * The same service, handle table and status codes as file_service_request(). */
size_t file_service_call(uint16_t vm_id, uint32_t kind, uint32_t handle,
                         uint64_t offset, uint32_t length, uint32_t vm_offset,
                         uint32_t mode, const uint8_t *path, uint16_t path_len,
                         const FileSvcMem *mem, FileSvcOut *out);

/* Close every handle this VM still owns (stop/remove/restart/migration). */
void file_service_release_vm(uint16_t vm_id);

const char *file_service_root(void);
uint32_t    file_service_chunk(void);

#ifdef __cplusplus
}
#endif

#endif /* DAVM_FILE_SERVICE_H */
