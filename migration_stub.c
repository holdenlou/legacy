/*
 * x86linux migration: NOT BUILT in davm64 yet.
 *
 * davm64 keeps a single backend (this one), so there is no second host to move
 * a VM to and the snapshot format was left behind with the 16-bit tree. The
 * four entry points stay so the debugger and the cluster control plane link;
 * every one of them refuses instead of producing an image nobody can read.
 */
#include "migration.h"

#include <stdio.h>

static int mig_unbuilt(void)
{
    fprintf(stderr, "migration: not supported by this (64-bit) backend yet\n");
    return -1;
}

int mig_save(const char *file, const MigImage *img,
             const uint8_t *bin, size_t bin_size, const uint8_t *mem)
{
    (void)file; (void)img; (void)bin; (void)bin_size; (void)mem;
    return mig_unbuilt();
}

int mig_load(const char *file, MigImage *img,
             uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out)
{
    (void)file; (void)img; (void)bin_out; (void)bin_size_out; (void)mem_out;
    return mig_unbuilt();
}

int mig_save_mem(uint8_t **out, size_t *out_len, const MigImage *img,
                 const uint8_t *bin, size_t bin_size, const uint8_t *mem)
{
    (void)out; (void)out_len; (void)img; (void)bin; (void)bin_size; (void)mem;
    return mig_unbuilt();
}

int mig_load_mem(const uint8_t *buf, size_t len, MigImage *img,
                 uint8_t **bin_out, size_t *bin_size_out, uint8_t **mem_out)
{
    (void)buf; (void)len; (void)img; (void)bin_out; (void)bin_size_out; (void)mem_out;
    return mig_unbuilt();
}
