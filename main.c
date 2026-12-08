/*
 * davm - the standalone DAVM host.
 *
 *   davm [options] prog.bin [arg ...]
 *
 * One program image, the WHOLE foreign interface set (the general imports, the
 * UI/graphics runtime, the UI host's file and tool block, the FILE service, the
 * network block and the thread service), and no control plane: there is no TCP
 * port, no cluster CLI, no debug server. Running a program is this binary's
 * only job.
 *
 * Options:
 *   --steps FILE      drive the guest's window with a UI script (DAVM_UI_SCRIPT)
 *   --headless        no visible window (the Qt host goes offscreen); a script
 *                     must end the run
 *   --file-root DIR   root of the FILE service (default: the working directory)
 *   --trace           log every host call (DAVM_UI_TRACE)
 *   --help            this text
 *
 * The words after the image path are the guest's command line: CLI-ARGC and
 * CLI-ARGV (ABI 89..90) read them. Debugging is dasic-dbg's job - this host has
 * no debug server, and adding one back would bring the control plane with it.
 */
#include "platform.h"
#include "davm.h"
#include "cluster.h"
#include "Display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s [--steps FILE] [--headless] [--file-root DIR] [--trace] <prog.bin> [arg ...]\n"
        "\n"
        "  Runs one DAVM image with the full foreign interface set.\n"
        "  The words after prog.bin are the guest's command line (CLI-ARGC/ARGV).\n",
        argv0);
}

static void env_set(const char *k, const char *v)
{
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

/* Copy the directory part of a path (no trailing separator) into buf. */
static const char *dir_of(const char *p, char *buf, size_t n)
{
    const char *sep = NULL;
    for (const char *q = p; *q; q++)
        if (*q == '/' || *q == '\\') sep = q;
    if (sep == NULL || sep == p) return NULL;
    const size_t len = (size_t)(sep - p);
    if (len + 1 >= n) return NULL;
    memcpy(buf, p, len);
    buf[len] = '\0';
    return buf;
}

int main(int argc, char **argv)
{
    const char *bin = NULL;
    const char *steps = NULL;
    const char *file_root = NULL;
    int headless = 0;
    int trace = 0;
    char *guest_argv[64];
    int guest_argc = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(a, "--steps") == 0 && i + 1 < argc) { steps = argv[++i]; continue; }
        if (strcmp(a, "--file-root") == 0 && i + 1 < argc) { file_root = argv[++i]; continue; }
        if (strcmp(a, "--headless") == 0) { headless = 1; continue; }
        if (strcmp(a, "--trace") == 0) { trace = 1; continue; }
        if (a[0] == '-' && bin == NULL) {
            fprintf(stderr, "davm: unknown option %s\n", a);
            usage(argv[0]);
            return 2;
        }
        if (bin == NULL) bin = a;
        else if (guest_argc < (int)(sizeof guest_argv / sizeof guest_argv[0]))
            guest_argv[guest_argc++] = argv[i];
    }
    if (bin == NULL) {
        usage(argv[0]);
        return 2;
    }

    platform_init();
    if (trace) env_set("DAVM_UI_TRACE", "1");
    if (headless) {
        env_set("QT_QPA_PLATFORM", "offscreen");   /* the Qt host */
        env_set("DAVM_UI_HEADLESS", "1");         /* the Win32 host */
    }
    if (steps != NULL) env_set("DAVM_UI_SCRIPT", steps);
    /* The guest's working directory is the host's: a UI script's shot paths and
     * the FILE service both resolve against it. */

    char load_dir[1024];
    if (cluster_init(1) != 0) {
        fprintf(stderr, "davm: out of memory\n");
        return 1;
    }
    FILE *cf = fopen(bin, "rb");
    if (cf == NULL) {
        fprintf(stderr, "davm: cannot open %s\n", bin);
        cluster_free();
        return 1;
    }
    fclose(cf);
    cluster_set_load_dir(dir_of(bin, load_dir, sizeof load_dir));
    cluster_set_file_root(file_root);

    if (cluster_start_file(bin, 1, 0, 0, NULL) != 0) {
        fprintf(stderr, "davm: cannot start %s\n", bin);
        cluster_free();
        return 1;
    }
    platform_set_cli_args(guest_argc, guest_argv);

    /* VM ID 1: the message service (PRINT / PIXEL / INPUT). The imports are the
     * fast path; this keeps a guest that still uses SEND working. */
    cluster_start_host_service();

    cluster_run_1to1(1);

    cluster_stop_host_service();
    cluster_free();
    host_output_flush();

    /* Stop the display window's Qt thread here, while its event loop is still
     * healthy - the atexit handler is only a backstop. */
    davm_display_shutdown();
    return 0;
}
