#include "test_harness.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char CONF[512];                       /* set in main (test_path) */

static void write_conf(const char *body)
{
    FILE *f = fopen(CONF, "w");
    fputs(body, f);
    fclose(f);
}

/* ------------------------------------------------------------------ */

static void test_minimal_valid(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.drive_count, 1);
    ASSERT_STR_EQ(cfg.drives[0].name,    "d0");
    ASSERT_STR_EQ(cfg.drives[0].dir,     "/tmp/d0");
    ASSERT_INT_EQ(cfg.content_count, 1);
    ASSERT_STR_EQ(cfg.content_paths[0],  "/tmp/lr.content");
    ASSERT_STR_EQ(cfg.mountpoint,        "/tmp/lr_mount");
}

/* Default blocksize, placement, parity_threads, bitmap_interval_s when not specified. */
static void test_defaults(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.block_size,         256 * 1024);
    ASSERT_INT_EQ(cfg.placement_policy,   LR_PLACE_MOSTFREE);
    ASSERT_INT_EQ(cfg.parity_threads,     1);
    ASSERT_INT_EQ(cfg.parity_levels,      0);
    ASSERT_INT_EQ(cfg.bitmap_interval_s,  0); /* 0 = runtime default (300s) */
    ASSERT_INT_EQ(cfg.drive_timeout_s,    30);
}

/* All four placement policy strings accepted. */
static void test_placement_policies(void)
{
    const char *names[]    = { "roundrobin", "lfs", "pfrd", "mostfree" };
    int         expected[] = { LR_PLACE_ROUNDROBIN, LR_PLACE_LFS,
                                LR_PLACE_PFRD, LR_PLACE_MOSTFREE };
    for (int i = 0; i < 4; i++) {
        char buf[512];
        snprintf(buf, sizeof(buf),
            "data d0 /tmp/d0\ncontent /tmp/lr.content\n"
            "mountpoint /tmp/lr_mount\nplacement %s\n",
            names[i]);
        write_conf(buf);
        lr_config cfg;
        ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
        ASSERT_INT_EQ(cfg.placement_policy, expected[i]);
    }
}

static void test_parity_single_level(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "parity 1 /tmp/parity1\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.parity_levels, 1);
    ASSERT_STR_EQ(cfg.parity_path[0], "/tmp/parity1");
}

static void test_parity_two_levels(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "parity 1 /tmp/parity1\n"
        "parity 2 /tmp/parity2\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.parity_levels, 2);
    ASSERT_STR_EQ(cfg.parity_path[0], "/tmp/parity1");
    ASSERT_STR_EQ(cfg.parity_path[1], "/tmp/parity2");
}

/* parity 1 and parity 3 with no parity 2 → gap error. */
static void test_parity_gap_error(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "parity 1 /tmp/parity1\n"
        "parity 3 /tmp/parity3\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

static void test_no_drives_error(void)
{
    write_conf(
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

static void test_no_content_error(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

/* The mountpoint can come from the command line instead. */
static void test_no_mountpoint_ok(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_STR_EQ(cfg.mountpoint, "");
}

static void test_bad_blocksize_zero(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "blocksize 0\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

/* UINT32_MAX/1024 = 4194303; one more is over the limit. */
static void test_bad_blocksize_too_large(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "blocksize 4194304\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

static void test_blocksize_valid(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "blocksize 512\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.block_size, 512 * 1024);
}

static void test_bad_parity_threads_zero(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "parity_threads 0\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

static void test_bad_parity_threads_too_large(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "parity_threads 65\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

/* Unknown directives print a warning but do not fail. */
static void test_unknown_directive_nonfatal(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "futurekeyword somevalue\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.drive_count, 1);
}

/* Comments and blank lines are stripped before parsing. */
static void test_comments_and_blank_lines(void)
{
    write_conf(
        "# this is a comment\n"
        "\n"
        "  data d0 /tmp/d0  # inline comment\n"
        "\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.drive_count, 1);
    ASSERT_STR_EQ(cfg.drives[0].name, "d0");
}

static void test_multiple_drives(void)
{
    write_conf(
        "data alpha /mnt/disk1\n"
        "data beta  /mnt/disk2\n"
        "data gamma /mnt/disk3\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.drive_count, 3);
    ASSERT_STR_EQ(cfg.drives[0].name, "alpha");
    ASSERT_STR_EQ(cfg.drives[1].name, "beta");
    ASSERT_STR_EQ(cfg.drives[2].name, "gamma");
}

static void test_bitmap_interval_valid(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "bitmap_interval 60\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_INT_EQ(cfg.bitmap_interval_s, 60);
}

static void test_bad_bitmap_interval_zero(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "bitmap_interval 0\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

static void test_bad_bitmap_interval_too_large(void)
{
    write_conf(
        "data d0 /tmp/d0\n"
        "content /tmp/lr.content\n"
        "mountpoint /tmp/lr_mount\n"
        "bitmap_interval 86401\n"
    );
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

/* drive_timeout: 0 (no limit) to 3600 seconds, given once. */
static void test_drive_timeout(void)
{
    static const struct { const char *line; int rc; unsigned want; } cases[] = {
        { "drive_timeout 0\n",    0, 0    },
        { "drive_timeout 5\n",    0, 5    },
        { "drive_timeout 3600\n", 0, 3600 },
        { "drive_timeout 3601\n", -1, 0   },
        { "drive_timeout -1\n",   -1, 0   },
        { "drive_timeout 2s\n",   -1, 0   },
        { "drive_timeout\n",      -1, 0   },
        { "drive_timeout 5\ndrive_timeout 6\n", -1, 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char body[512];
        snprintf(body, sizeof(body),
                 "data d0 /tmp/d0\ncontent /tmp/lr.content\n"
                 "mountpoint /tmp/lr_mount\n%s", cases[i].line);
        write_conf(body);
        lr_config cfg;
        ASSERT_INT_EQ(config_load(CONF, &cfg), cases[i].rc);
        if (cases[i].rc == 0)
            ASSERT_INT_EQ(cfg.drive_timeout_s, cases[i].want);
    }
}

static int load_body(const char *body)
{
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s", body);
    write_conf(buf);
    lr_config cfg;
    return config_load(CONF, &cfg);
}

static void test_relative_paths_refused(void)
{
    ASSERT_INT_EQ(load_body("data d0 tmp/d0\ncontent /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ncontent lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ncontent /tmp/lr.content\n"
                            "parity 1 p1\n"), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ncontent /tmp/lr.content\n"
                            "mountpoint mnt\n"), -1);
}

static void test_drive_names_checked(void)
{
    ASSERT_INT_EQ(load_body("data a|b /tmp/d0\ncontent /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data a\\b /tmp/d0\ncontent /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ndata d0 /tmp/d1\n"
                            "content /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ndata d1 /tmp/d0/\n"
                            "content /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data 0123456789012345678901234567890123456789"
                            "012345678901234567890123 /tmp/d0\n"
                            "content /tmp/lr.content\n"), -1);
    ASSERT_INT_EQ(load_body("data 012345678901234567890123456789012345678901"
                            "23456789012345678901 /tmp/d0\n"
                            "content /tmp/lr.content\n"), 0);   /* 63 bytes */
}

static void test_repeats_and_collisions_refused(void)
{
    const char *base = "data d0 /tmp/d0\ncontent /tmp/lr.content\n";
    char buf[512];
    snprintf(buf, sizeof(buf), "%sparity 1 /tmp/p1\nparity 1 /tmp/p2\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity 1 /tmp/p1\nparity 2 /tmp/p1\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity 1 /tmp/lr.content\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sblocksize 64\nblocksize 128\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%smountpoint /a\nmountpoint /b\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    ASSERT_INT_EQ(load_body("data d0 /tmp/d0\ncontent\n"), -1);
}

static void test_numbers_must_be_whole(void)
{
    const char *base = "data d0 /tmp/d0\ncontent /tmp/lr.content\n";
    char buf[512];
    snprintf(buf, sizeof(buf), "%sblocksize 64k\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity_threads 4x\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sblocksize 16385\n", base);     /* > 16 MiB */
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity 1x /tmp/p1\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
}

/* Lines with a field missing or out of range, and the limits on drives and
 * content paths. */
static void test_bad_lines_and_limits(void)
{
    const char *base = "data d0 /tmp/d0\ncontent /tmp/lr.content\n";
    char buf[512];
    snprintf(buf, sizeof(buf), "%sparity 7 /tmp/p7\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity 0 /tmp/p0\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sparity 1\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%sdata d1\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);
    snprintf(buf, sizeof(buf), "%splacement bogus\n", base);
    ASSERT_INT_EQ(load_body(buf), -1);

    /* LR_DRIVE_MAX drives load; one more is refused. */
    static char big[LR_DRIVE_MAX * 40 + 256];
    for (unsigned extra = 0; extra <= 1; extra++) {
        int n = snprintf(big, sizeof(big), "content /tmp/lr.content\n");
        for (unsigned d = 0; d < LR_DRIVE_MAX + extra; d++)
            n += snprintf(big + n, sizeof(big) - n, "data d%u /tmp/d%u\n", d, d);
        write_conf(big);
        lr_config *cfg = malloc(sizeof(*cfg));
        ASSERT(cfg != NULL);
        ASSERT_INT_EQ(config_load(CONF, cfg), extra ? -1 : 0);
        free(cfg);
    }

    /* Eight content paths load; a ninth is refused. */
    for (unsigned extra = 0; extra <= 1; extra++) {
        int n = snprintf(big, sizeof(big), "data d0 /tmp/d0\n");
        for (unsigned c = 0; c < 8 + extra; c++)
            n += snprintf(big + n, sizeof(big) - n, "content /tmp/c%u/lr.content\n", c);
        write_conf(big);
        lr_config *cfg = malloc(sizeof(*cfg));
        ASSERT(cfg != NULL);
        ASSERT_INT_EQ(config_load(CONF, cfg), extra ? -1 : 0);
        free(cfg);
    }
}

/* A line longer than the parser's buffer is an error, not two lines (the
 * tail would be read as a directive of its own). */
static void test_long_line_refused(void)
{
    static char buf[8192];
    int n = snprintf(buf, sizeof(buf),
                     "content /tmp/lr.content\ndata d0 /tmp/d0   # ");
    while (n < 6000)
        buf[n++] = 'x';
    snprintf(buf + n, sizeof(buf) - n, "\n");
    write_conf(buf);
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

/* '#' starts a comment only at the start of a line or after a blank. */
static void test_hash_inside_path_kept(void)
{
    write_conf("data d0 /tmp/disk#1   # comment\ncontent /tmp/lr.content\n");
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), 0);
    ASSERT_STR_EQ(cfg.drives[0].dir, "/tmp/disk#1");
}

static void test_file_not_found(void)
{
    unlink(CONF);
    lr_config cfg;
    ASSERT_INT_EQ(config_load(CONF, &cfg), -1);
}

int main(void)
{
    printf("test_config\n");
    test_path(CONF, sizeof(CONF), "config.conf");
    RUN(test_minimal_valid);
    RUN(test_defaults);
    RUN(test_placement_policies);
    RUN(test_parity_single_level);
    RUN(test_parity_two_levels);
    RUN(test_parity_gap_error);
    RUN(test_no_drives_error);
    RUN(test_no_content_error);
    RUN(test_no_mountpoint_ok);
    RUN(test_bad_blocksize_zero);
    RUN(test_bad_blocksize_too_large);
    RUN(test_blocksize_valid);
    RUN(test_bad_parity_threads_zero);
    RUN(test_bad_parity_threads_too_large);
    RUN(test_bitmap_interval_valid);
    RUN(test_bad_bitmap_interval_zero);
    RUN(test_bad_bitmap_interval_too_large);
    RUN(test_drive_timeout);
    RUN(test_unknown_directive_nonfatal);
    RUN(test_comments_and_blank_lines);
    RUN(test_multiple_drives);
    RUN(test_file_not_found);
    RUN(test_relative_paths_refused);
    RUN(test_drive_names_checked);
    RUN(test_repeats_and_collisions_refused);
    RUN(test_numbers_must_be_whole);
    RUN(test_hash_inside_path_kept);
    RUN(test_long_line_refused);
    RUN(test_bad_lines_and_limits);
    REPORT();
}
