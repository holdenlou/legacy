/*
 * Cluster runtime API shared by the two CLI entries of the DAVM x86 Linux node:
 *
 *   x86linux/main.c          `davm`                  run bins (optional --debug-port)
 *   cluster-server/main.c    `davm-cluster-server`   cluster node (--port, --max-vm)
 *
 * Everything that the two entries need from the runtime lives here; the rest of
 * cluster.c stays private (message queues, Host service, thread pool).
 * The debugger never uses this header — it goes through debug.h's vm_mgr_*.
 */
#ifndef DAVM_CLUSTER_H
#define DAVM_CLUSTER_H

#include "davm.h"
#include "debug.h"
#include "migration.h"

#ifdef __cplusplus
extern "C" {
#endif

/* VM table: one slot per VM ID (0 = broadcast, 1 = Host, 2..255 reserved,
 * 256+ user VMs). Handed out as a stable pointer (allocated once). */
extern VMCtx *g_vms;
extern int    g_n_vms;      /* number of user VMs in this cluster */
extern int    g_next_id;    /* next free user VM ID */
extern int    g_max_vm;     /* runtime user-VM limit (--max-vm) */
#define VM_SLOT(id) (&g_vms[(id)])

/* Hard table bound; g_max_vm is clamped to it by cluster_init(). */
#define CLUSTER_VM_CAPACITY (DAVM_MAX_VMS - DAVM_VM_ID_FIRST_USER)

/* Allocate the VM table and set the cluster's user-VM limit (0 = ok). */
int  cluster_init(int max_vm);

/* Start `count` copies of a bin file; 0 = ok, -1 = load error / limit reached. */
int  cluster_start_file(const char *path, int count, int enable_debug, int park_at_entry, int *out_ids);

/* Directory a guest's relative LOAD path (msg 12) resolves against: the folder
 * the control client uploaded its bin from. NULL/"" restores the node's cwd. */
void cluster_set_load_dir(const char *dir);

/* Root directory of the FILE host service (msg 14): every guest path is
 * resolved under it and no request may leave it. NULL/"" means "take the
 * environment's DAVM_FILE_ROOT, else the node's working directory". Call it
 * before cluster_start_host_service(); the service opens no file of its own. */
void cluster_set_file_root(const char *dir);

/* Start a VM that cluster_start_file() loaded. The CPU node's CLI path follows
 * the load with cluster_run_1to1/threadpool (which start every VM itself), but a
 * scheduler-driven backend (the GPU node) runs only what vm_exec_launch() handed
 * it - without this, a bin named on the command line was loaded and never run. */
int  cluster_launch_vm(int id);

/* The id of the VM a DAVM belongs to, or -1 when it is not in the table. */
int  cluster_vm_id_of(const DAVM *vm);

/* Host message service (VM ID 1: PIXEL / PRINT / INPUT). */
void host_output_flush(void);   /* flush a partial PRINT line (see cluster.c) */
/* Optional sink for host-bound messages: a host that embeds this runtime (the
 * Godot GDExtension) owns its own message ids and answers them here instead of
 * letting the CLI switch below swallow them.
 *   ret > 0  - `ret` bytes were written to out[]; they are queued back to the
 *              sending VM as a message of the same id;
 *   ret = 0  - handled, no reply;
 *   ret < 0  - not mine, continue with the built-in service.
 * Runs on the host thread: it must not touch the embedder's UI or main-thread
 * state, only store into something the main thread drains. NULL restores the
 * plain CLI behaviour. */
typedef int (*DavmHostSink)(uint16_t vm_id, uint16_t msg_id,
                            const uint8_t *data, uint16_t len,
                            uint8_t *out, uint16_t out_cap);
void cluster_set_host_sink(DavmHostSink fn);
/* Hand one reader the VM output captured since its `*cursor` (0 if nothing new).
 * Bounded chunk; a cursor left behind the capture window is clamped. Used by the
 * debugger's `out` command so a frontend can show VM output for a node it did not
 * spawn (see the capture buffer in cluster.c). */
size_t host_output_take(size_t *cursor, char *dst, size_t max);
/* Mirror bytes into the same capture window (for a backend that writes the VM
 * output stream itself, e.g. the GPU node's flush_output). */
void   host_output_capture(const char *buf, size_t len);
int  cluster_start_host_service(void);
void cluster_stop_host_service(void);

/* Wake a VM blocked in davm_idle() (a guest waiting for SLEEP_DONE, INPUT, a
 * peer message, ...): broadcast its message condvar. A pause/halt/remove that
 * only sets a flag would otherwise wait for the next message to reach the VM. */
void cluster_wake_vm(VMCtx *ctx);

/* Portable millisecond sleep, used by the debugger's bounded park waits (the
 * Windows and POSIX difference stays in cluster.c). */
void cluster_sleep_ms(int ms);

/* ---- VM-owned resources (migration) --------------------------------------
 * A resource belongs to one VM and has a type; the type decides what the two
 * payload words mean. Today only sleep timers exist (VM_RES_SLEEP: a = seconds
 * left, b = 0). The lifecycle is the migration's:
 *   export  - while the VM is stopped, copy its resources into the image;
 *   restore - on the destination, recreate them for the new VM id;
 *   release - on the source, once the move is committed (the VM is removed).
 * The source keeps its resources until release, so a failed migration leaves
 * them working; a successful one drops them with the source VM. */
#define VM_RES_SLEEP 1u
void vm_res_release(uint16_t vm_id);
/* 1 + `why` when the VM holds a host resource that cannot migrate (today: a UDP
 * listen socket). migrate_out refuses instead of dropping it silently. */
int  vm_res_migration_error(uint16_t vm_id, char *why, size_t why_size);

/* Route a message produced on the device (an in-kernel SEND that the host must
 * service: the Host/service VM, broadcast, or an unknown target) through the
 * ordinary cluster path. `sender` is the sending VM id. The Intel GPU scheduler
 * drains its whole outbound queue through this in one pass per quantum, so it
 * never needs a per-message kernel submit. */
void cluster_route_from_device(uint16_t sender, uint16_t target, uint16_t msg_id,
                               uint16_t msg_len, const uint8_t *data);

/* Pop one pending host->VM message for a VM whose execution the caller drives
 * itself (the GPU scheduler: a device VM cannot call davm_poll_interrupt).
 * Same queue and same order a CPU VM sees. 0 = popped, -1 = queue empty. */
int cluster_take_host_msg(uint16_t vm_id, uint16_t *sender, uint16_t *msg_id,
                          uint16_t *msg_len, uint8_t *data);
/* Is a host->VM message waiting for vm_id? Non-destructive: a scheduler-driven
 * backend uses it to decide whether a VM waiting in IDLE may be relaunched. */
int cluster_has_host_msg(uint16_t vm_id);

/* Consume a VM's IDLE wake latch: 1 when a message was dequeued for it since the
 * last call. A scheduler-driven backend (Intel GPU) must not park a VM that the
 * in-kernel poll has just served: the queue is empty again, so the guest would
 * sleep for ever after the flag its handler set. The CPU backend consumes the
 * same latch inside davm_idle(). */
int cluster_take_wake(VMCtx *ctx);

/* Queue one host->VM message (target = vm_id, sender = Host). */
void cluster_post_host_msg(uint16_t vm_id, uint16_t msg_id, uint16_t len, const uint8_t *data);

/* Migration stop handshake: post YIELD (msg 6, seq in data[0]) and wait for the
 * guest's YIELD_ACK (msg 7). 0 = the guest is in its idle loop and will not
 * advance until RESUME (msg 8); -1 = timeout or no handler in the guest. */
int  cluster_yield_vm(uint16_t vm_id, int timeout_ms);

/* Wake a guest that is holding in its yield loop (RESUME, msg 8). Only a held
 * guest is sent it: a message delivered to a running guest clobbers A. 1 = sent. */
int  cluster_vm_resume(uint16_t vm_id);

/* Tell a freshly imported VM whether its guest is waiting for RESUME. */
void cluster_mark_yielded(uint16_t vm_id, int yielded);

/* Run the initial VMs to completion (both execution modes). */
void cluster_run_1to1(int total);
void cluster_run_threadpool(int total, int n_workers, int batch_size);

/* Thread-pool lifecycle, split out because a cluster node must have the pool
 * RUNNING while it waits for the control plane: otherwise protocol-launched VMs
 * (vm_mgr_start) take the "private thread" path and the pool is never used.
 * A node that starts with no VMs therefore does:
 *   cluster_pool_start(workers, batch);  ... serve TCP ...  cluster_pool_wait_and_stop(); */
void cluster_pool_start(int n_workers, int batch_size);
void cluster_pool_submit_initial(int total);
void cluster_pool_wait_and_stop(void);

/* Destroy per-VM sync objects and free the table. */
void cluster_free(void);

#ifdef __cplusplus
}
#endif

#endif /* DAVM_CLUSTER_H */
