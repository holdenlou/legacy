/*
 * ui_service.cpp - the x86linux node's UI host service (see ui_service.h).
 *
 * It is the CLUSTER's half of the contract, and nothing else:
 *
 *   - the UI-WAIT poll, so a debugger pause on a guest parked in the wait is
 *     honoured (the wait returns DAVM_UI_EV_IDLE, the guest ignores it, the VM
 *     gets back to an instruction boundary and parks there);
 *   - the VM id of the window's owner, for the migration refusal in cluster.c.
 *
 * The window itself, the event pump, the graphics runtime, the file service and
 * the step driver are the shell (gfx/host/ui_shell.h): this file names no
 * toolkit, so the same code serves the Qt cluster node and the Win32 davm.exe.
 */
#include "ui_service.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cluster.h"
#include "davm_imports.h"
#include "debug.h"

#include "gfx.h"
#include "gfx_bind.h"
#include "ui_shell.h"

static int g_ui_vm_id = -1;      /* the VM that owns the window */

/* Called by the shell between event-loop turns. Nonzero ends the wait: the
 * guest is parked by the interpreter's own checkpoint right after. */
static int node_ui_poll(void *arg)
{
    VMCtx *ctx = (VMCtx *)arg;
    if (ctx == nullptr) return 0;
    const int stop = (ctx->dbg_pause_req || ctx->vm.pause_pending ||
                      ctx->dbg_halted || (ctx->vm.flags & FLAG_HALT)) ? 1 : 0;
    if (stop && std::getenv("DAVM_UI_TRACE"))
        std::fprintf(stderr, "[ui] debugger stop: leaving UI-WAIT (UI_EV_IDLE)\n");
    return stop;
}

/* Called once, right after the window was created on this VM's thread. The
 * graphics runtime is already installed there (ui_shell_install_gfx). */
static void node_ui_ready(UiShell *host, DAVM *vm)
{
    const int id = cluster_vm_id_of(vm);
    VMCtx *ctx = id >= 0 ? vm_mgr_get(id) : nullptr;
    g_ui_vm_id = id;
    ui_shell_set_poll(host, node_ui_poll, ctx);
    std::fprintf(stderr, "[ui] window open (VM %d); PIXEL/DISPLAY disabled for this node\n", id);
}

extern "C" void davm_ui_fill_imports(DavmImport *tab)
{
    if (tab == nullptr) return;
    /* ABI 6..58: the graphics runtime's table (the UI block and the GFX block
     * are one contiguous run), installed before any window exists - its
     * handlers ask the host's window hook for the window on the first call.
     * Slots 1..5 stay the platform's own (MILLIS .. CBREG). Clipped to the
     * slots this table has: a stale object must not overrun it. */
    int n = 0;
    const DavmImport *gfx = gfx_bind_entry_table(&n);
    const int first = 5;                       /* 0-based slot of ABI 6 */
    if (n > first) {
        int cnt = n - first;
        if (cnt > DAVM_IMP_COUNT - first) {
            std::fprintf(stderr, "[ui] graphics table truncated: %d entries, %d slots\n",
                         cnt, DAVM_IMP_COUNT - first);
            cnt = DAVM_IMP_COUNT - first;
        }
        std::memcpy(&tab[first], gfx + first, sizeof(DavmImport) * (size_t)cnt);
    }

    /* ABI 59..64: the UI host's file and tool service (an IDE opens files and
     * runs what it built). */
    std::memcpy(&tab[DAVM_IMP_UI_FS_READ - 1], ui_shell_fs_table(),
                sizeof(DavmImport) * UI_SHELL_FS_COUNT);

    /* ABI 91: start a whole command line (davm.exe <bin> --steps ...). It sits
     * outside the 59..64 run because 65 is the FILE service. */
    const DavmImport *rc = ui_shell_run_cmd_import();
    if (rc != nullptr && DAVM_IMP_UI_HOST_RUN_CMD >= 1 &&
        DAVM_IMP_UI_HOST_RUN_CMD <= DAVM_IMP_COUNT) {
        tab[DAVM_IMP_UI_HOST_RUN_CMD - 1] = *rc;
    }

    /* ABI 94..96: mkdir for a build directory, and the tool service's ASYNC
     * half - a command on a host thread that the guest polls from its frame
     * loop, so a build no longer freezes the window. They follow every other
     * host service, so they are installed as one block of their own. */
    int njob = 0;
    const DavmImport *jobs = ui_shell_job_table();
    if (jobs != nullptr) {
        njob = UI_SHELL_JOB_COUNT;
        if (DAVM_IMP_UI_FS_MKDIR >= 1 && DAVM_IMP_UI_FS_MKDIR + njob - 1 <= DAVM_IMP_COUNT)
            std::memcpy(&tab[DAVM_IMP_UI_FS_MKDIR - 1], jobs, sizeof(DavmImport) * (size_t)njob);
        else
            std::fprintf(stderr, "[ui] tool job table does not fit: %d..%d\n",
                         DAVM_IMP_UI_FS_MKDIR, DAVM_IMP_UI_FS_MKDIR + njob - 1);
    }

    /* ABI 92..93: draw provenance - which control a command belongs to, and the
     * last frame's per-control pixel totals (the drawing runtime's own block,
     * appended after every host service). */
    int ntag = 0;
    const DavmImport *tag = gfx_bind_tag_table(&ntag);
    if (tag != nullptr && ntag > 0 && DAVM_IMP_GFX_TAG >= 1 &&
        DAVM_IMP_GFX_TAG + ntag - 1 <= DAVM_IMP_COUNT) {
        std::memcpy(&tab[DAVM_IMP_GFX_TAG - 1], tag, sizeof(DavmImport) * (size_t)ntag);
    }
}

/* A graphics guest can start with GFX-BEGIN, i.e. before any UI import has
 * brought the window up (ui_shell_ensure is what creates it). gfx_bind asks
 * here for that lazy bring-up so the first frame has a backend to paint into. */
static int node_gfx_ensure_window(DAVM *vm)
{
    UiShell *h = ui_shell_ensure(vm);
    if (h == nullptr) return -1;
    /* A graphics guest never calls UI-WINDOW, so nothing would ever show the
     * window: the frames were composed into a window that stayed hidden. */
    static bool shown = false;
    if (!shown) {
        ui_shell_show(h);
        shown = true;
        std::fprintf(stderr, "[ui] graphics guest: window shown (VM %d)\n",
                     cluster_vm_id_of(vm));
    }
    return 0;
}

extern "C" void davm_ui_install_hooks(void)
{
    ui_shell_set_ready_hook(node_ui_ready);
    /* No run hook: UI-HOST-RUN starts this executable with the run prefix the
     * binary set (the node adds --port/--max-vm, davm.exe adds nothing) and the
     * path the guest asked for - a window is one per process. */
    ui_shell_set_run_hook(nullptr);
    gfx_bind_set_window_hook(node_gfx_ensure_window);
}

extern "C" void davm_ui_set_run_prefix(const char *const *argv, int argc)
{
    ui_shell_set_run_prefix(argv, argc);
}

extern "C" int davm_ui_active(void)
{
    return ui_shell_active();
}

extern "C" int davm_ui_vm_id(void)
{
    return ui_shell_active() ? g_ui_vm_id : -1;
}

/* 1 when this VM owns the window: it must stay on the thread that created it
 * (the toolkit owns its window per thread), so the pool may not hand it to
 * another worker - see tp_worker() in cluster.c. */
extern "C" int davm_ui_pinned(int vm_id)
{
    return (g_ui_vm_id >= 0 && vm_id == g_ui_vm_id) ? 1 : 0;
}
