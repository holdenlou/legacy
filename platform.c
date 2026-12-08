#include "platform.h"
#include "ui_service.h"
#include "debug.h"          /* VMCtx: where the guest callback lives */
#include "davm.h"
#include "davm_imports.h"

#include <string.h>
#include <stdint.h>
#include <stdio.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

/* ===== FCALLR: the synchronous host-import table =========================
 * The FAST host path. The guest executes `FCALLR idx` (2 bytes) and the VM calls
 * the handler right there, in the interpreter's thread: no message, no queue, no
 * park - tens of nanoseconds instead of a message round trip. The numbers are
 * the ABI constants of davm/include/davm_imports.h and must never be renumbered.
 *
 * Contract (enforced by review, not by the VM): never block, never re-enter the
 * VM, never keep a pointer into guest memory, only words travel. Anything that
 * can block or must be migratable stays on the SEND path.
 *
 * A 2-byte word (VM_SIZE=16) truncates MILLIS/MICROS by design - a 16-bit guest
 * should take deltas or use RAND/ABI. */
static uint64_t imp_now_us(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart * 1000000ull) / (uint64_t)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
#endif
}

static davm_word_t imp_millis(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    return (davm_word_t)(imp_now_us() / 1000ull);
}

static davm_word_t imp_micros(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    return (davm_word_t)imp_now_us();
}

static davm_word_t imp_rand(DAVM *vm, const davm_word_t *args)
{
    const uint32_t limit = (uint32_t)args[0];
    if (limit == 0) return 0;
    uint32_t x = vm->import_rand;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;      /* xorshift32 */
    vm->import_rand = x;
    return (davm_word_t)(x % limit);
}

static davm_word_t imp_abi(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    return (davm_word_t)DAVM_IMP_COUNT;
}

/* CBREG(CB): the guest hands this node a function to call back. The address
 * stays in the VM context; davm_call_addr() drives it whenever this host wants
 * (a timer, a device event, a script entry point) - no EXPORT, nothing linked.
 * The core cannot keep it, because "when to call back" is host policy. */
static davm_word_t imp_cbreg(DAVM *vm, const davm_word_t *args)
{
    VMCtx *ctx = (VMCtx *)vm->host_ctx;
    if (!ctx) return (davm_word_t)-1;
    /* A code label is a program-space OFFSET (what vm->pc holds). Outside the
     * image it is not a function, and the host must not be made to jump into
     * guest data. */
    if (args[0] >= vm->code_len + vm->rodata_len + vm->interrupt_len)
        return (davm_word_t)-1;
    ctx->guest_cb = args[0];
    return 0;
}

/* 1..5 are this node's own general imports; 6..15 (UI-RECT .. UI-LOG) are the
 * block davm_ui_fill_imports() copies in - the same handlers the standalone UI
 * backend uses, so a UI guest runs here without a second implementation. The
 * table is filled once and lives as long as the VMs that point at it. */
static DavmImport g_host_imports[DAVM_IMP_COUNT] = {
    { "MILLIS", 0, imp_millis },
    { "MICROS", 0, imp_micros },
    { "RAND",   1, imp_rand   },
    { "ABI",    0, imp_abi    },
    { "CBREG",  1, imp_cbreg  },
};

/* ---- the host's command line (ABI 89..90) -------------------------------
 * davm.exe is the only host that sets these: the words after the image path
 * belong to the guest, and a program that names its input on the command line
 * (a tool, a test, the IDE's own CLI) reads them here. No copy is made - the
 * host keeps its argv alive for the whole run. */
static int    g_cli_argc = 0;
static char **g_cli_argv = NULL;

void platform_set_cli_args(int argc, char **argv)
{
    if (argc < 0) argc = 0;
    g_cli_argc = argc;
    g_cli_argv = argv;
}

static davm_word_t imp_cli_argc(DAVM *vm, const davm_word_t *args)
{
    (void)vm; (void)args;
    return (davm_word_t)g_cli_argc;
}

static davm_word_t imp_cli_argv(DAVM *vm, const davm_word_t *args)
{
    const long i = (long)args[0];
    const uint32_t at  = (uint32_t)args[1];
    const uint32_t max = (uint32_t)args[2];
    if (vm == NULL || g_cli_argv == NULL) return (davm_word_t)-1;
    if (i < 0 || i >= g_cli_argc) return (davm_word_t)-1;
    if (max == 0) return 0;
    const char *s = g_cli_argv[i];
    size_t n = strlen(s);
    if (n > (size_t)(max - 1)) n = (size_t)(max - 1);
    /* the destination is a byte range of the guest's data window */
    if ((uint64_t)at + (uint64_t)n + 1ull > (uint64_t)vm->mem_size) return (davm_word_t)-1;
    memcpy(vm->mem + at, s, n);
    vm->mem[at + n] = 0;
    return (davm_word_t)n;
}

/* Install the table on a freshly created VM. Call it right after vm_init(): a
 * VM without imports traps on every FCALLR with a clear message. */
int platform_install_imports(DAVM *vm)
{
    /* The UI block opens the window lazily, on the first UI call, so a node
     * that never runs a UI guest pays nothing for it. */
    davm_ui_fill_imports(g_host_imports);
    davm_ui_install_hooks();
    /* Threads (81..88): a second execution context inside this VM, sharing its
     * memory. Installed here, so every host backend that links this file has
     * them and the GPU/AVR backends simply do not. */
    thread_svc_install();
    /* The host's command line (89..90): empty unless the host set it. */
    platform_import_set(DAVM_IMP_CLI_ARGC, "CLI-ARGC", 0, imp_cli_argc);
    platform_import_set(DAVM_IMP_CLI_ARGV, "CLI-ARGV", 3, imp_cli_argv);
    return davm_set_imports(vm, g_host_imports, DAVM_IMP_COUNT);
}

/* A service outside this file fills its own slots (see platform.h). The slots
 * are already zeroed, so an index is either a real handler or "not
 * implemented"; the table itself never moves. */
void platform_import_set(int idx, const char *name, int nargs, DavmImportFn fn)
{
    if (idx < 1 || idx > DAVM_IMP_COUNT) return;
    g_host_imports[idx - 1].name  = name;
    g_host_imports[idx - 1].nargs = (uint8_t)nargs;
    g_host_imports[idx - 1].fn    = fn;
}

/* x86 Linux：标准 stdio 已可用（getchar/putchar/fprintf 走标准流）。
 * 无需绑定，platform_init 保持接口一致留空实现。 */
void platform_init(void)
{
}

/* ===== Harvard program space ============================================
 * code, rodata and the interrupt section live OUTSIDE vm->mem: the cluster
 * keeps one bin image per UUID and every VM of that image points vm->prog at
 * it, so instruction fetch, immediates and rodata reads use only that buffer. vm->mem
 * holds just the data segment (db = 0), which is what the loader's
 * davm_prog_ram_size(d) / davm_prog_place() pair below produces.
 *
 * These override the weak von Neumann defaults in vm.c. */
uint8_t davm_prog_read8(const DAVM *vm, uint64_t addr)
{
    return vm->prog[addr];
}

uint64_t davm_prog_read64(const DAVM *vm, uint64_t addr)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)vm->prog[addr + (uint64_t)i] << (8 * i);
    return v;
}

uint64_t davm_prog_ram_size(uint32_t code_len, uint32_t rodata_len,
                            uint32_t data_len, uint32_t interrupt_len)
{
    (void)code_len; (void)rodata_len; (void)interrupt_len;
    return data_len;                    /* only the data segment needs vm->mem */
}

void davm_prog_place(DAVM *vm, const uint8_t *code, const uint8_t *rodata,
                     const uint8_t *interrupt, const uint8_t *data,
                     uint32_t code_len, uint32_t rodata_len,
                     uint32_t interrupt_len, uint32_t data_len)
{
    (void)rodata; (void)interrupt; (void)code_len; (void)rodata_len; (void)interrupt_len;
    /* code + rodata + interrupt are contiguous in the image, so the default
     * interrupt base (code_len + rodata_len) still holds. */
    vm->prog = code;
    /* code+rodata+interrupt live in one host buffer that a plain load can read:
     * the VM's fetch path indexes it directly instead of calling
     * davm_prog_read8() once per operand byte. */
    vm->code = code;
    if (data_len)
        memcpy(vm->mem, data, data_len);
}

uint64_t davm_prog_heap_base(uint64_t heap_base, uint32_t code_len,
                             uint32_t rodata_len, uint32_t data_len,
                             uint32_t interrupt_len)
{
    (void)code_len; (void)rodata_len; (void)data_len; (void)interrupt_len;
    return heap_base;                   /* heap_base is a data-segment offset */
}
