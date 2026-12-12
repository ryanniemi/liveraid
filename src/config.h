#ifndef LR_CONFIG_H
#define LR_CONFIG_H

#include <stdint.h>
#include <limits.h>

/* Parity coefficients are a Cauchy matrix over GF(2^8): data drive j uses
 * field element j, parity level p uses element LR_DRIVE_MAX + p (see
 * parity_gen_matrix).  All elements must be distinct bytes, so
 * LR_DRIVE_MAX + LR_LEV_MAX <= 256. */
#define LR_LEV_MAX    6
#define LR_DRIVE_MAX  (256 - LR_LEV_MAX)  /* = 250 */

/* A set of drives, by index. */
typedef struct { uint64_t w[(LR_DRIVE_MAX + 63) / 64]; } lr_dmask;

static inline void dm_set(lr_dmask *m, unsigned d)
{ m->w[d / 64] |= 1ull << (d % 64); }
static inline int  dm_test(const lr_dmask *m, unsigned d)
{ return (m->w[d / 64] >> (d % 64)) & 1; }
static inline int  dm_empty(const lr_dmask *m)
{
    for (unsigned i = 0; i < sizeof(m->w) / sizeof(m->w[0]); i++)
        if (m->w[i])
            return 0;
    return 1;
}
static inline void dm_or(lr_dmask *m, const lr_dmask *o)
{
    for (unsigned i = 0; i < sizeof(m->w) / sizeof(m->w[0]); i++)
        m->w[i] |= o->w[i];
}
static inline unsigned dm_count(const lr_dmask *m)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof(m->w) / sizeof(m->w[0]); i++)
        n += (unsigned)__builtin_popcountll(m->w[i]);
    return n;
}

#define LR_PLACE_MOSTFREE   0
#define LR_PLACE_ROUNDROBIN 1
#define LR_PLACE_LFS        2   /* least free space: fill fullest drive first */
#define LR_PLACE_PFRD       3   /* probabilistic: weighted random by free space */

typedef struct {
    char name[64];
    char dir[PATH_MAX];
} lr_drive_conf;

typedef struct {
    lr_drive_conf  drives[LR_DRIVE_MAX];
    unsigned       drive_count;

    char           parity_path[LR_LEV_MAX][PATH_MAX];
    unsigned       parity_levels;

    char           content_paths[8][PATH_MAX];
    unsigned       content_count;

    char           mountpoint[PATH_MAX];   /* used when none is given on the
                                            * command line; may be empty */

    uint32_t       block_size;      /* bytes, multiple of 64 */
    int            placement_policy;
    unsigned       parity_threads;      /* parallel threads for parity drain (default 1) */
    unsigned       bitmap_interval_s;   /* seconds between metadata+bitmap saves (0 = default 300) */
    uint64_t       min_free_bytes;      /* placement floor: a drive with less
                                         * free space takes new files only when
                                         * every drive has less (default 4 GiB) */
    unsigned       drive_timeout_s;     /* a call into a drive made while the
                                         * file table is locked waits this long
                                         * before the drive is treated as hung
                                         * (default 30; 0 = no limit, and the
                                         * calls are made in place) */
} lr_config;

/* Parse config file at path into cfg.  Returns 0 on success, -1 on error. */
int config_load(const char *path, lr_config *cfg);

/* Print config to stderr for debugging. */

#endif /* LR_CONFIG_H */
