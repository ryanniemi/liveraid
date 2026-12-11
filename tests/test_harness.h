#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

static int _pass = 0, _fail = 0;

/* A directory of this run's own (mkdtemp under /tmp), made on first use and
 * emptied and removed at exit, for the files a test names itself: two runs
 * at once, or a file left by a crashed run, cannot trample each other.
 * Holds files and empty directories only. */
static char _test_dir[32];

static inline void _test_dir_remove(void)
{
    DIR *d = opendir(_test_dir);
    if (d) {
        struct dirent *e;
        char p[512];
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            snprintf(p, sizeof(p), "%s/%s", _test_dir, e->d_name);
            if (unlink(p) != 0)
                rmdir(p);                   /* an (empty) directory */
        }
        closedir(d);
    }
    rmdir(_test_dir);
}

/* dst = <run directory>/name */
static inline void test_path(char *dst, size_t n, const char *name)
{
    if (!_test_dir[0]) {
        snprintf(_test_dir, sizeof(_test_dir), "/tmp/lr_test_XXXXXX");
        if (!mkdtemp(_test_dir)) {
            perror("mkdtemp");
            exit(1);
        }
        atexit(_test_dir_remove);
    }
    snprintf(dst, n, "%s/%s", _test_dir, name);
}

#define ASSERT(cond) do {                                               \
    if (!(cond)) {                                                      \
        fprintf(stderr, "    assert: %s  (%s:%d)\n",                   \
                #cond, __FILE__, __LINE__);                             \
        _fail++;                                                        \
        return;                                                         \
    }                                                                   \
} while (0)

#define ASSERT_INT_EQ(a, b) do {                                        \
    long long _a = (long long)(a), _b = (long long)(b);                \
    if (_a != _b) {                                                     \
        fprintf(stderr, "    assert: %s == %s  (%lld != %lld)  (%s:%d)\n", \
                #a, #b, _a, _b, __FILE__, __LINE__);                   \
        _fail++;                                                        \
        return;                                                         \
    }                                                                   \
} while (0)

#define ASSERT_STR_EQ(a, b) do {                                        \
    if (strcmp((a), (b)) != 0) {                                        \
        fprintf(stderr, "    assert: strcmp(%s, %s)  (\"%s\" != \"%s\")  (%s:%d)\n", \
                #a, #b, (a), (b), __FILE__, __LINE__);                 \
        _fail++;                                                        \
        return;                                                         \
    }                                                                   \
} while (0)

#define RUN(fn) do {                                                    \
    int _f0 = _fail;                                                    \
    (fn)();                                                             \
    if (_fail == _f0) { _pass++; printf("  pass  " #fn "\n"); }        \
    else              {          printf("  FAIL  " #fn "\n"); }         \
} while (0)

#define REPORT() do {                                                   \
    printf("\n%d passed, %d failed\n", _pass, _fail);                  \
    return _fail ? 1 : 0;                                               \
} while (0)
