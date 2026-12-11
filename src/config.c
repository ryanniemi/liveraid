#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#define DEFAULT_BLOCK_SIZE (256 * 1024)
#define MAX_BLOCK_KIB      (16 * 1024)      /* 16 MiB */

/* Strip leading/trailing whitespace in-place, return pointer to start. */
static char *trim(char *s)
{
    char *end;
    while (isspace((unsigned char)*s))
        s++;
    if (*s == '\0')
        return s;
    end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end))
        *end-- = '\0';
    return s;
}

/* Parse a whole decimal number; trailing characters are an error. */
static int parse_long(const char *s, long *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

/*
 * A drive name is stored in the content file and intent log as a field of
 * a pipe-delimited record, and in header lines read with %63s.  Keep it to
 * printable characters that need no escaping.
 */
static int valid_drive_name(const char *n)
{
    if (strlen(n) >= sizeof(((lr_drive_conf *)0)->name))
        return 0;
    for (const unsigned char *c = (const unsigned char *)n; *c; c++)
        if (*c < 0x21 || *c == 0x7f || *c == '|' || *c == '\\')
            return 0;
    return 1;
}

/* Compare two paths, ignoring trailing slashes. */
static int same_path(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    while (la > 1 && a[la - 1] == '/') la--;
    while (lb > 1 && b[lb - 1] == '/') lb--;
    return la == lb && memcmp(a, b, la) == 0;
}

int config_load(const char *path, lr_config *cfg)
{
    FILE *f;
    char line[4096];
    int lineno = 0;
    int seen_mountpoint = 0, seen_blocksize = 0, seen_placement = 0;
    int seen_threads = 0, seen_interval = 0, seen_minfree = 0;

    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size       = DEFAULT_BLOCK_SIZE;
    cfg->placement_policy = LR_PLACE_MOSTFREE;
    cfg->parity_threads   = 1;
    cfg->min_free_bytes   = (uint64_t)4096 << 20;

    f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "config: cannot open '%s': %s\n", path, strerror(errno));
        return -1;
    }

#define CFG_FAIL(...) do { fprintf(stderr, __VA_ARGS__); fclose(f); return -1; } while (0)

    while (fgets(line, sizeof(line), f)) {
        char *p, *key, *rest;
        lineno++;

        size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n' && !feof(f))
            CFG_FAIL("config:%d: line too long\n", lineno);

        /* A comment starts with '#' at the beginning of the line or after
         * white space, so a '#' inside a path is kept. */
        for (p = line; *p; p++) {
            if (*p == '#' && (p == line || isspace((unsigned char)p[-1]))) {
                *p = '\0';
                break;
            }
        }

        p = trim(line);
        if (*p == '\0')
            continue;

        /* Split on first whitespace */
        key = p;
        rest = key;
        while (*rest && !isspace((unsigned char)*rest))
            rest++;
        if (*rest) {
            *rest++ = '\0';
            rest = trim(rest);
        }

        if (strcmp(key, "data") == 0) {
            /* data NAME DIR */
            char *name = rest;
            char *dir  = rest;
            while (*dir && !isspace((unsigned char)*dir))
                dir++;
            if (*dir) {
                *dir++ = '\0';
                dir = trim(dir);
            }
            if (!*name || !*dir)
                CFG_FAIL("config:%d: bad 'data' line — expected: data NAME DIR\n",
                         lineno);
            if (!valid_drive_name(name))
                CFG_FAIL("config:%d: bad drive name '%s': at most 63 printable "
                         "characters, no '|' or '\\'\n", lineno, name);
            if (dir[0] != '/')
                CFG_FAIL("config:%d: data directory '%s' must be an absolute "
                         "path\n", lineno, dir);
            if (strlen(dir) >= PATH_MAX - 1)
                CFG_FAIL("config:%d: data directory path too long\n", lineno);
            if (cfg->drive_count >= LR_DRIVE_MAX)
                CFG_FAIL("config:%d: too many drives\n", lineno);
            for (unsigned i = 0; i < cfg->drive_count; i++) {
                if (strcmp(cfg->drives[i].name, name) == 0)
                    CFG_FAIL("config:%d: drive name '%s' is used twice\n",
                             lineno, name);
                if (same_path(cfg->drives[i].dir, dir))
                    CFG_FAIL("config:%d: data directory '%s' is used twice\n",
                             lineno, dir);
            }
            lr_drive_conf *dc = &cfg->drives[cfg->drive_count++];
            snprintf(dc->name, sizeof(dc->name), "%s", name);
            snprintf(dc->dir,  sizeof(dc->dir),  "%s", dir);

        } else if (strcmp(key, "parity") == 0) {
            /* parity LEVEL PATH  e.g.:  parity 1 /mnt/p1/liveraid.parity */
            char *endp;
            long level = strtol(rest, &endp, 10);
            char *path = trim(endp);
            if (endp == rest || !isspace((unsigned char)*endp) ||
                level < 1 || level > LR_LEV_MAX || !*path)
                CFG_FAIL("config:%d: bad 'parity' line — expected: parity "
                         "LEVEL(1-%d) PATH\n", lineno, LR_LEV_MAX);
            if (path[0] != '/')
                CFG_FAIL("config:%d: parity path '%s' must be an absolute "
                         "path\n", lineno, path);
            if (strlen(path) >= PATH_MAX - 16)
                CFG_FAIL("config:%d: parity path too long\n", lineno);
            if (cfg->parity_path[level - 1][0] != '\0')
                CFG_FAIL("config:%d: parity level %ld is given twice\n",
                         lineno, level);
            snprintf(cfg->parity_path[level - 1], PATH_MAX, "%s", path);

        } else if (strcmp(key, "content") == 0) {
            if (!*rest)
                CFG_FAIL("config:%d: 'content' needs a path\n", lineno);
            if (rest[0] != '/')
                CFG_FAIL("config:%d: content path '%s' must be an absolute "
                         "path\n", lineno, rest);
            /* Room for the .bitmap.tmp, .lock, .log and .ctrl names. */
            if (strlen(rest) >= PATH_MAX - 16)
                CFG_FAIL("config:%d: content path too long\n", lineno);
            if (cfg->content_count >= 8)
                CFG_FAIL("config:%d: too many content paths\n", lineno);
            snprintf(cfg->content_paths[cfg->content_count++],
                     PATH_MAX, "%s", rest);

        } else if (strcmp(key, "mountpoint") == 0) {
            if (!*rest)
                CFG_FAIL("config:%d: 'mountpoint' needs a path\n", lineno);
            if (rest[0] != '/')
                CFG_FAIL("config:%d: mountpoint '%s' must be an absolute "
                         "path\n", lineno, rest);
            if (seen_mountpoint++)
                CFG_FAIL("config:%d: 'mountpoint' is given twice\n", lineno);
            snprintf(cfg->mountpoint, PATH_MAX, "%s", rest);

        } else if (strcmp(key, "blocksize") == 0) {
            long val;
            if (parse_long(rest, &val) != 0 || val <= 0 || val > MAX_BLOCK_KIB)
                CFG_FAIL("config:%d: bad blocksize: a number of KiB from 1 to "
                         "%d\n", lineno, MAX_BLOCK_KIB);
            if (seen_blocksize++)
                CFG_FAIL("config:%d: 'blocksize' is given twice\n", lineno);
            cfg->block_size = (uint32_t)(val * 1024);

        } else if (strcmp(key, "placement") == 0) {
            if (seen_placement++)
                CFG_FAIL("config:%d: 'placement' is given twice\n", lineno);
            if (strcmp(rest, "mostfree") == 0)
                cfg->placement_policy = LR_PLACE_MOSTFREE;
            else if (strcmp(rest, "roundrobin") == 0)
                cfg->placement_policy = LR_PLACE_ROUNDROBIN;
            else if (strcmp(rest, "lfs") == 0)
                cfg->placement_policy = LR_PLACE_LFS;
            else if (strcmp(rest, "pfrd") == 0)
                cfg->placement_policy = LR_PLACE_PFRD;
            else {
                fprintf(stderr, "config:%d: unknown placement policy '%s'\n",
                        lineno, rest);
                fclose(f);
                return -1;
            }
        } else if (strcmp(key, "parity_threads") == 0) {
            long val;
            if (parse_long(rest, &val) != 0 || val < 1 || val > 64)
                CFG_FAIL("config:%d: parity_threads must be between 1 and 64\n",
                         lineno);
            if (seen_threads++)
                CFG_FAIL("config:%d: 'parity_threads' is given twice\n", lineno);
            cfg->parity_threads = (unsigned)val;

        } else if (strcmp(key, "bitmap_interval") == 0) {
            long val;
            if (parse_long(rest, &val) != 0 || val < 1 || val > 86400)
                CFG_FAIL("config:%d: bitmap_interval must be between 1 and "
                         "86400\n", lineno);
            if (seen_interval++)
                CFG_FAIL("config:%d: 'bitmap_interval' is given twice\n", lineno);
            cfg->bitmap_interval_s = (unsigned)val;

        } else if (strcmp(key, "minfree") == 0) {
            long val;
            if (parse_long(rest, &val) != 0 || val < 0 || val > (1L << 30))
                CFG_FAIL("config:%d: minfree must be a number of MiB between 0 "
                         "and 1073741824\n", lineno);
            if (seen_minfree++)
                CFG_FAIL("config:%d: 'minfree' is given twice\n", lineno);
            cfg->min_free_bytes = (uint64_t)val << 20;

        } else {
            fprintf(stderr, "config:%d: unknown directive '%s'\n", lineno, key);
            /* non-fatal: ignore */
        }
    }

#undef CFG_FAIL
    fclose(f);

    /* Compute parity_levels from assigned slots; error on gaps */
    {
        int highest = -1, i;
        for (i = 0; i < LR_LEV_MAX; i++)
            if (cfg->parity_path[i][0] != '\0')
                highest = i;
        for (i = 0; i <= highest; i++) {
            if (cfg->parity_path[i][0] == '\0') {
                fprintf(stderr, "config: parity levels have a gap — "
                        "parity %d is missing\n", i + 1);
                return -1;
            }
        }
        cfg->parity_levels = (unsigned)(highest + 1);
    }

    /* Validate */
    if (cfg->drive_count == 0) {
        fprintf(stderr, "config: no data drives defined\n");
        return -1;
    }
    if (cfg->content_count == 0) {
        fprintf(stderr, "config: no content file defined\n");
        return -1;
    }

    /* No two of the files liveraid writes may be the same file. */
    {
        const char *paths[LR_LEV_MAX + 8];
        const char *what[LR_LEV_MAX + 8];
        unsigned n = 0;
        for (unsigned i = 0; i < cfg->parity_levels; i++) {
            paths[n] = cfg->parity_path[i]; what[n++] = "parity";
        }
        for (unsigned i = 0; i < cfg->content_count; i++) {
            paths[n] = cfg->content_paths[i]; what[n++] = "content";
        }
        for (unsigned i = 0; i < n; i++)
            for (unsigned k = i + 1; k < n; k++)
                if (same_path(paths[i], paths[k])) {
                    fprintf(stderr, "config: '%s' is given as both a %s and "
                                    "a %s path\n", paths[i], what[i], what[k]);
                    return -1;
                }
        for (unsigned i = 0; i < n; i++)
            for (unsigned d = 0; d < cfg->drive_count; d++)
                if (same_path(paths[i], cfg->drives[d].dir)) {
                    fprintf(stderr, "config: '%s' is given as both a %s path "
                                    "and a data directory\n", paths[i], what[i]);
                    return -1;
                }
    }

    return 0;
}

void config_dump(const lr_config *cfg)
{
    unsigned i;
    fprintf(stderr, "=== liveraid config ===\n");
    fprintf(stderr, "  block_size: %u bytes\n", cfg->block_size);
    fprintf(stderr, "  mountpoint: %s\n", cfg->mountpoint);
    for (i = 0; i < cfg->drive_count; i++)
        fprintf(stderr, "  drive[%u]: name=%s dir=%s\n",
                i, cfg->drives[i].name, cfg->drives[i].dir);
    for (i = 0; i < cfg->parity_levels; i++)
        fprintf(stderr, "  parity[%u]: %s\n", i, cfg->parity_path[i]);
    for (i = 0; i < cfg->content_count; i++)
        fprintf(stderr, "  content[%u]: %s\n", i, cfg->content_paths[i]);
    const char *placement = "mostfree";
    if (cfg->placement_policy == LR_PLACE_ROUNDROBIN) placement = "roundrobin";
    else if (cfg->placement_policy == LR_PLACE_LFS)   placement = "lfs";
    else if (cfg->placement_policy == LR_PLACE_PFRD)  placement = "pfrd";
    fprintf(stderr, "  placement: %s\n", placement);
}
