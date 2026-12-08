/*
 * davm-cluster-server — one DAVM cluster node.
 *
 * A cluster node owns a fixed-size VM table and speaks the DAVM TCP debug
 * protocol (see debug.h): start/stop VMs, list/query them, regs/sections/mem,
 * step/breakpoints, VM export/import (migration) and VM-to-VM SEND.
 * The control plane talks to it over TCP, so the node may run on another
 * machine.
 *
 * It also hosts the UI framework's ten services (FCALLR 6..15): a DASIC UI
 * guest opens a Qt window on its own VM thread and the same code that runs in
 * the node's Qt host (gfx/backend-qt) draws it, so the IDE can run a UI
 * program on a plain node. A window makes the process a "UI mode" node: PIXEL /
 * DISPLAY are refused, that VM is pinned to its thread and it cannot migrate.
 *
 *   davm-cluster-server --port 9001 --max-vm 256 [--workers N] [--batch N]
 *                       [<bin[@count]> ...]
 *
 * --port    TCP debug/control port (0 = disabled)
 * --max-vm  maximum number of user VMs this cluster may run
 *
 * VMs always execute on the thread pool (1 VM != 1 OS thread): a cluster node is
 * sized for many VMs, and the pool is the only mode the control plane manages.
 *
 * With no bin arguments the node starts empty and waits for the control plane
 * to launch VMs through the protocol (`start`), which is the normal mode.
 *
 * All VM/thread/debug behaviour lives in the shared runtime (cluster.c, debug.c,
 * migration.c) and the core's vm.c, which the Makefile compiles in place from
 * ../../davm; this file only parses the command line.
 */
#include "platform.h"
#include "davm.h"
#include "debug.h"
#include "cluster.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s --port <port> --max-vm <n> [--workers N] "
            "[--batch N] [--file-root DIR] [<bin[@count]> ...]\n"
            "  --port <port>    TCP debug/control port (0 = disabled)\n"
            "  --max-vm <n>     maximum number of user VMs (default %d)\n"
            "  --file-root DIR  root of the FILE host service (default: "
            "DAVM_FILE_ROOT, else the cwd)\n",
            prog, CLUSTER_VM_CAPACITY);
}

int main(int argc, char **argv)
{
    platform_init();

    int port = 0;
    int max_vm = CLUSTER_VM_CAPACITY;
    int n_workers = 4;
    int batch_size = 200;
    int show_help = 0;
    const char *file_root = NULL;

    typedef struct { char path[512]; int count; } BinSpec;
    static BinSpec specs[64];
    int n_specs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) { port = atoi(argv[++i]); continue; }
        if (strcmp(argv[i], "--max-vm") == 0 && i + 1 < argc) {
            max_vm = atoi(argv[++i]);
            if (max_vm < 1) max_vm = 1;
            if (max_vm > CLUSTER_VM_CAPACITY) max_vm = CLUSTER_VM_CAPACITY;
            continue;
        }
        if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            n_workers = atoi(argv[++i]);
            if (n_workers < 1) n_workers = 1;
            continue;
        }
        if (strcmp(argv[i], "--batch") == 0 && i + 1 < argc) {
            batch_size = atoi(argv[++i]);
            if (batch_size < 1) batch_size = 1;
            continue;
        }
        if (strcmp(argv[i], "--file-root") == 0 && i + 1 < argc) { file_root = argv[++i]; continue; }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { show_help = 1; continue; }
        if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown option %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
        /* '@' separates an optional copy count (see x86linux/main.c for why '@') */
        char *at = strrchr(argv[i], '@');
        int has_count = 0;
        if (at && at[1] != '\0') {
            has_count = 1;
            for (const char *p = at + 1; *p; p++)
                if (*p < '0' || *p > '9') { has_count = 0; break; }
        }
        if (has_count) {
            size_t plen = (size_t)(at - argv[i]);
            if (plen >= sizeof(specs[n_specs].path)) plen = sizeof(specs[n_specs].path) - 1;
            memcpy(specs[n_specs].path, argv[i], plen);
            specs[n_specs].path[plen] = '\0';
            specs[n_specs].count = atoi(at + 1);
            if (specs[n_specs].count < 1) specs[n_specs].count = 1;
        } else {
            snprintf(specs[n_specs].path, sizeof(specs[n_specs].path), "%s", argv[i]);
            specs[n_specs].count = 1;
        }
        n_specs++;
        if (n_specs >= 64) break;
    }

    if (show_help) { usage(argv[0]); return 0; }

    if (cluster_init(max_vm) != 0) {
        fprintf(stderr, "error: out of memory\n");
        return 1;
    }

    /* The FILE service resolves every guest path under this directory. */
    cluster_set_file_root(file_root);

    int debug_on = port > 0;
    for (int i = 0; i < n_specs; i++) {
        if (cluster_start_file(specs[i].path, specs[i].count, debug_on, 0, NULL) != 0) {
            fprintf(stderr, "error: cannot start %s (max-vm %d?)\n", specs[i].path, g_max_vm);
            return 1;
        }
    }
    int total = g_n_vms;

    cluster_start_host_service();

    if (debug_server_start(port) != 0) {
        fprintf(stderr, "error: failed to start cluster server on port %d (in use?)\n", port);
        return 1;
    }
    fprintf(stderr, "davm-cluster-server: port=%d max-vm=%d vms=%d mode=threadpool\n",
            port, g_max_vm, total);

    /* The pool is started BEFORE the node blocks, so VMs launched later over the
     * protocol (`start`) are scheduled on it instead of each getting a private
     * thread - a cluster node is sized for many VMs, not for one thread each. */
    cluster_pool_start(n_workers, batch_size);
    cluster_pool_submit_initial(total);

    /* No command-line VMs: keep the node alive for the control plane. The pool
     * workers stay parked in the run queue until a `start` submits a VM. */
    if (total == 0) {
        pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        pthread_cond_t  c = PTHREAD_COND_INITIALIZER;
        pthread_mutex_lock(&m);
        for (;;) pthread_cond_wait(&c, &m);   /* never signaled */
    }

    cluster_pool_wait_and_stop();

    cluster_stop_host_service();
    cluster_free();
    return 0;
}
