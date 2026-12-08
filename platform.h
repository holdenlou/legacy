#ifndef DAVM_IMP_PLATFORM_H
#define DAVM_IMP_PLATFORM_H

/* x86 Linux 平台配置：标准 stdio，desktop 默认内存（无需缩减）。
 * 本头文件先于 davm.h 被包含，宏通过 davm.h 的 #ifndef 保护生效。 */
#ifndef DAVM_INITIAL_MEM
#define DAVM_INITIAL_MEM 4096
#endif
#ifndef DAVM_GROW_MEM
#define DAVM_GROW_MEM    4096
#endif

/* DavmImportFn (platform_import_set). The macros above must stay before this
 * include: davm.h turns them into its own defaults. */
#include "davm.h"

/* 平台 API */
#ifdef __cplusplus
extern "C" {
#endif
void platform_init(void);
/* FCALLR: install the platform's synchronous host-import table on a VM that has
 * just been vm_init()'d. Returns the number of imports installed. */
int  platform_install_imports(struct DAVM *vm);
/* Fill one fixed ABI slot of that table (1..DAVM_IMP_COUNT). A service that
 * owns its slots but lives in another file - the file service in cluster.c -
 * calls this once, before the first VM is created; a slot nobody fills stays
 * NULL and answers "not implemented on this node" if a guest calls it. */
void platform_import_set(int idx, const char *name, int nargs, DavmImportFn fn);

/* The words after the image path on the host's command line, handed to the
 * guest through CLI-ARGC / CLI-ARGV (ABI 89..90). davm.exe calls this before
 * the first VM starts; every other host leaves the block empty. */
void platform_set_cli_args(int argc, char **argv);

/* The thread service (davm_imports.h 81..88). A backend that does not call
 * this leaves the block NULL, so a guest's FCALLR reports "not implemented". */
void thread_svc_install(void);
/* How many threads of `vm` are alive right now (0 for a single-context VM).
 * Migration and pause use it: a thread is host state. */
int  thread_svc_live(DAVM *vm);
/* Halt every thread of `vm` and wait up to `timeout_ms` for it to leave the VM.
 * Returns the number still alive (0 = all gone; a thread stuck inside a host
 * call cannot be interrupted). Called by the halt/remove path, where the VM's
 * window is about to be freed or replaced. */
int  thread_svc_stop_all(DAVM *vm, int timeout_ms);
/* Drop `vm`'s thread slot once nothing is live, so the next VM that reuses this
 * context reserves its stack slices from scratch. */
void thread_svc_reset(DAVM *vm);
#ifdef __cplusplus
}
#endif

#endif /* DAVM_IMP_PLATFORM_H */
