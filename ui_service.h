#ifndef DAVM_X86LINUX_UI_SERVICE_H
#define DAVM_X86LINUX_UI_SERVICE_H

/* The UI host service of the x86linux node: the UI/graphics imports and the
 * file/tool block come from the host shell (gfx/host/ui_shell.h), whose backend
 * is the Qt window on Linux and the Win32 one on Windows - a DASIC UI program
 * runs the same on both.
 *
 * The guest owns the window's thread: the FIRST UI call of a VM creates the
 * window on that VM's thread (one per process), and from then on that thread is
 * the GUI thread - UI-WAIT pumps the window system inside the call, which is
 * what lets a guest sit in the wait without burning a core.
 *
 * Consequences the node enforces (see cluster.c):
 *   - ONE window per process: a second VM asking for UI gets -1 per import.
 *   - PIXEL / PIXEL_FLUSH / DISPLAY are refused while a window exists: one
 *     process has one window stack, and in UI mode the UI window owns it.
 *   - A VM that owns the window cannot migrate (a window is host state).
 *   - A debugger pause still reaches a guest parked in UI-WAIT: the wait poll
 *     below ends the wait with DAVM_UI_EV_IDLE, the guest ignores it and the
 *     VM returns to its instruction loop where the pause is honoured.
 */
#include "davm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fill tab[5..14] with the ten UI imports (ABI index 6..15). */
void davm_ui_fill_imports(DavmImport *tab);

/* Install the host hooks: the UI-WAIT poll (debugger pause) and the
 * DAVM_UI_SCRIPT step driver. Idempotent; call it when a VM's imports are
 * installed. */
void davm_ui_install_hooks(void);

/* 1 while this process has a UI window. */
int davm_ui_active(void);

/* The VM that opened the window, or -1 when there is none. */
int davm_ui_vm_id(void);

/* 1 when this VM owns the window: it must not be handed to another thread
 * (a window belongs to the thread that created it), and it cannot migrate. */
int davm_ui_pinned(int vm_id);

/* The argv UI-HOST-RUN starts: this executable plus these flags, with the
 * guest's path appended. A cluster node passes --port/--max-vm so the program
 * gets a node of its own; davm.exe passes nothing (the default). */
void davm_ui_set_run_prefix(const char *const *argv, int argc);

#ifdef __cplusplus
}
#endif

#endif /* DAVM_X86LINUX_UI_SERVICE_H */
