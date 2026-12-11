#include "alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

void alloc_init(lr_pos_allocator *a)
{
    memset(a, 0, sizeof(*a));
}

void alloc_done(lr_pos_allocator *a)
{
    free(a->extents);
    memset(a, 0, sizeof(*a));
}

uint32_t alloc_positions(lr_pos_allocator *a, uint32_t count)
{
    uint32_t i;

    if (count == 0)
        return a->next_free;

    /* First-fit search through sorted free extents */
    for (i = 0; i < a->ext_count; i++) {
        if (a->extents[i].count >= count) {
            uint32_t start = a->extents[i].start;
            a->extents[i].start += count;
            a->extents[i].count -= count;
            if (a->extents[i].count == 0) {
                memmove(&a->extents[i], &a->extents[i + 1],
                        (a->ext_count - i - 1) * sizeof(lr_extent));
                a->ext_count--;
            }
            return start;
        }
    }

    /* No suitable extent found — bump allocate */
    if (count > UINT32_MAX - a->next_free) {
        fprintf(stderr, "liveraid: fatal: parity position namespace exhausted\n");
        return UINT32_MAX;
    }
    uint32_t start = a->next_free;
    a->next_free += count;
    return start;
}

void free_positions(lr_pos_allocator *a, uint32_t start, uint32_t count)
{
    uint32_t i;
    int merge_prev, merge_next;

    if (count == 0)
        return;

    /* Sorted insertion point: the first extent that starts after start
     * (binary search; the mount frees every gap in ascending order). */
    uint32_t lo = 0, hi = a->ext_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (a->extents[mid].start > start)
            hi = mid;
        else
            lo = mid + 1;
    }
    i = lo;

    merge_prev = (i > 0 &&
                  a->extents[i - 1].start + a->extents[i - 1].count == start);
    merge_next = (i < a->ext_count &&
                  start + count == a->extents[i].start);

    if (merge_prev && merge_next) {
        /* Bridge the gap: absorb right extent into left */
        a->extents[i - 1].count += count + a->extents[i].count;
        memmove(&a->extents[i], &a->extents[i + 1],
                (a->ext_count - i - 1) * sizeof(lr_extent));
        a->ext_count--;
    } else if (merge_prev) {
        a->extents[i - 1].count += count;
    } else if (merge_next) {
        a->extents[i].start  = start;
        a->extents[i].count += count;
    } else {
        /* Insert new extent at position i */
        if (a->ext_count >= a->ext_cap) {
            uint32_t new_cap = a->ext_cap ? a->ext_cap * 2 : 16;
            lr_extent *p = realloc(a->extents, new_cap * sizeof(lr_extent));
            if (!p)
                return; /* leak on OOM */
            a->extents  = p;
            a->ext_cap  = new_cap;
        }
        memmove(&a->extents[i + 1], &a->extents[i],
                (a->ext_count - i) * sizeof(lr_extent));
        a->extents[i].start = start;
        a->extents[i].count = count;
        a->ext_count++;
    }

    /* If the last extent now abuts the bump high-water mark, reclaim it */
    if (a->ext_count > 0) {
        uint32_t last = a->ext_count - 1;
        if (a->extents[last].start + a->extents[last].count == a->next_free) {
            a->next_free = a->extents[last].start;
            a->ext_count--;
        }
    }
}

int alloc_take(lr_pos_allocator *a, uint32_t start, uint32_t count)
{
    if (count == 0)
        return 0;
    if (count > UINT32_MAX - start)
        return -1;

    if (start == a->next_free) {
        if (count > UINT32_MAX - a->next_free)   /* as alloc_positions */
            return -1;
        a->next_free += count;
        return 0;
    }

    /* The extent holding start, if any: the last one starting at or
     * before it. */
    uint32_t lo = 0, hi = a->ext_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (a->extents[mid].start <= start)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return -1;
    lr_extent *e  = &a->extents[lo - 1];
    uint64_t  end = (uint64_t)e->start + e->count;
    if ((uint64_t)start + count > end)
        return -1;

    if (start == e->start) {                    /* from the front */
        e->start += count;
        e->count -= count;
        if (e->count == 0) {
            uint32_t i = lo - 1;
            memmove(&a->extents[i], &a->extents[i + 1],
                    (a->ext_count - i - 1) * sizeof(lr_extent));
            a->ext_count--;
        }
    } else if ((uint64_t)start + count == end) { /* from the back */
        e->count -= count;
    } else {                                    /* from the middle: split */
        if (a->ext_count >= a->ext_cap) {
            uint32_t new_cap = a->ext_cap ? a->ext_cap * 2 : 16;
            lr_extent *p = realloc(a->extents, new_cap * sizeof(lr_extent));
            if (!p)
                return -1;
            a->extents = p;
            a->ext_cap = new_cap;
            e = &a->extents[lo - 1];
        }
        memmove(&a->extents[lo + 1], &a->extents[lo],
                (a->ext_count - lo) * sizeof(lr_extent));
        a->ext_count++;
        a->extents[lo].start = start + count;
        a->extents[lo].count = (uint32_t)(end - (start + count));
        e->count = start - e->start;
    }
    return 0;
}
