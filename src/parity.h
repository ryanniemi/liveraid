#ifndef LR_PARITY_H
#define LR_PARITY_H

#include "state.h"
#include <errno.h>
#include <stdint.h>
#include <isa-l/erasure_code.h>

/*
 * Parity file handles and I/O (ISA-L backend).
 *
 * The Cauchy encoding matrix and precomputed GF tables are built once
 * at parity_open() time from the drive/parity counts in the config.
 */
typedef struct lr_parity_handle {
    int      fds[LR_LEV_MAX];   /* open file descriptors, -1 if unused */
    unsigned levels;             /* number of parity levels (np) */
    uint32_t block_size;

    /* ISA-L: (nd+np)*nd Cauchy encoding matrix and precomputed tables */
    uint8_t *enc_matrix;         /* (nd+np) * nd bytes */
    uint8_t *gftbls;             /* 32 * nd * np bytes */

    /* errno of the first failed write to each level since it was last
     * reported (0 = none); for the message only.  Set with
     * parity_note_errno (parallel drain threads write at once), read
     * atomically. */
    int      write_errno[LR_LEV_MAX];

    /* A parity write failed for want of space (ENOSPC, EDQUOT).  While it
     * is set no file is given more positions (see file_grow_positions);
     * the journal worker clears it once every parity volume has room
     * again.  Accessed atomically. */
    int      nospace;
} lr_parity_handle;

/* level's write_errno (0 = none). */
static inline int parity_errno(lr_parity_handle *ph, unsigned level)
{
    return __atomic_load_n(&ph->write_errno[level], __ATOMIC_RELAXED);
}

/* Record err as level's write_errno unless one is recorded already. */
static inline void parity_note_errno(lr_parity_handle *ph, unsigned level, int err)
{
    int none = 0;
    __atomic_compare_exchange_n(&ph->write_errno[level], &none, err ? err : EIO,
                                0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/*
 * Fill m, an (nd+np) x nd matrix, with the encoding matrix: identity rows
 * for the data drives followed by one row of coefficients per parity level.
 * See parity.c for why the coefficients do not depend on nd or np.
 */
void parity_gen_matrix(uint8_t *m, unsigned nd, unsigned np);

/*
 * Every parity file starts with a header of LR_PARITY_HDR bytes naming the
 * array, the level and the block size; block `pos` is at
 * LR_PARITY_HDR + pos * block_size.  The header is plain text:
 *
 *   liveraid parity\n
 *   version: 1\n
 *   array: <array id>\n
 *   level: <1-6>\n
 *   blocksize: <bytes>\n
 *
 * padded with zero bytes.
 */
#define LR_PARITY_HDR 4096

/*
 * Open the parity files of the array `array_id`.  The lowest `must_exist`
 * levels are opened without O_CREAT (pass the number of levels the array
 * already has; 0 for a new array); the rest are created if missing.  Each
 * file is locked (flock) for the life of the handle.
 *
 * An empty file gets a header.  A file whose header names another array,
 * level or block size, one that is not a liveraid parity file, and one that
 * another process has open, make it return LR_PARITY_REFUSE with the reason
 * on stderr: using it could only produce wrong data, and rewriting it would
 * destroy whatever it belongs to.
 *
 * A level that cannot be opened is reported on stderr and left closed
 * (fds[level] == -1): the array runs without it and parity_check_levels
 * takes it out of use.  Returns 0, LR_PARITY_REFUSE, or -1 when memory ran
 * out.  On failure nothing is left open.
 */
#define LR_PARITY_REFUSE (-2)
int  parity_open(lr_parity_handle *ph, const lr_config *cfg,
                 const char *array_id, unsigned must_exist);
void parity_close(lr_parity_handle *ph);

/*
 * Make every parity write so far durable: fdatasync of each open level.
 * Returns the levels whose sync failed (their write_errno is set): writes
 * to them since the last sync may not have reached the disk.
 */
uint32_t parity_sync(lr_parity_handle *ph);

/* Has every open level's volume room for more parity again?  1 if so. */
int parity_has_space(const lr_parity_handle *ph);

/* Bit p set: level p+1 is open. */
uint32_t parity_open_mask(const lr_parity_handle *ph);

/* Bytes of block data in a level's file (its size less the header), or -1
 * if it is not open. */
int64_t parity_level_size(const lr_parity_handle *ph, unsigned lev);

/*
 * Decide, after the content file is loaded and the parity files are open,
 * which levels may be used for recovery: s->parity_valid less every level
 * that is not open, whose file is empty although the array holds data, or
 * all of them if the drive order changed.  A new array's open levels are all
 * valid.  Returns the mask; the caller stores (and saves) it.  Prints what it
 * found unless quiet.
 */
uint32_t parity_check_levels(lr_state *s, int quiet);

/*
 * Read one block from parity level `lev` at position `pos`.
 * Returns 0 for a whole block, -1 on a read error or a closed level, and 1
 * if the block lies (partly) past the end of the file, i.e. was never
 * written; the missing part of buf is then zero.
 */
int  parity_read_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                       void *buf);

/* Write one block to parity level `lev` at position `pos`.  Returns 0, or
 * -1 with errno set. */
int  parity_write_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                        const void *buf);

/*
 * Recompute parity for position `pos` using current data blocks.
 * `scratch_v` must have room for (nd + np) blocks of block_size bytes;
 * use lr_alloc_vector() to obtain it.
 *
 * Caller holds parity_lock shared, so a scrub cannot interleave with it,
 * and not state_lock: the function takes it to find the blocks and lets go
 * of it to read them, so that a drive that hangs does not hold the lock.
 *
 * Returns -1, having written nothing and leaving the position's parity
 * stale, when a data block that should exist could not be read.  Returns
 * LR_UPDATE_SUSPECT, having written nothing either, when a block that has
 * not changed since its checksum was computed no longer matches it (sums.h):
 * the caller has parity_fix_position look at the position.  Returns 0
 * once parity has been computed and written to every open level, with the
 * checksums of the blocks that changed; *failed_levels (if not NULL) then
 * has bit p set for each level whose write failed.  A level that is not
 * open is skipped and not reported.
 */
#define LR_UPDATE_SUSPECT 1
int  parity_update_position(lr_state *s, uint32_t pos, void **scratch_v,
                            uint32_t *failed_levels);

/*
 * Look again at a position parity_update_position left alone, with writes
 * held off: takes parity_lock and write_lock for writing (the caller holds
 * none of the locks).  A block that still does not match its checksum is
 * restored from parity if parity, with the blocks that changed decoded too,
 * gives one that does, and put back in its file (LR_FIX_RESTORED).  If it
 * cannot be, it is kept as it is, with an error naming the file, and its
 * drive counts as changed there so the drain computes parity from it
 * (LR_FIX_ACCEPTED); so is any while the checksums are suspect.
 * LR_FIX_NONE: nothing is wrong now.  LR_FIX_RETRY: the position could not
 * be looked at (a read failed, or memory ran out).
 */
#define LR_FIX_NONE      0
#define LR_FIX_RESTORED  1
#define LR_FIX_ACCEPTED  2
#define LR_FIX_RETRY     3
int  parity_fix_position(lr_state *s, uint32_t pos);

/*
 * Reconstruct one data block for drive `drive_idx` at parity position `pos`.
 * Additional drives returning EIO are auto-detected (up to np total failures).
 * Uses whichever valid parity levels can be read at the position.
 *
 * Caller must hold state_lock for reading, and write_lock exclusively so
 * that no write to another drive's file lands between the staleness check
 * and the reads.
 * Returns 0 on success, -1 if too many failures or parity unavailable, and
 * LR_RECOVER_STALE if the position's parity is not current (it is waiting
 * in the journal, or could not be recomputed), so cannot be decoded with.
 * LR_RECOVER_BAD if the block decoded does not match its checksum: another
 * block it was decoded from has gone bad, and out_buf is not the data.
 */
#define LR_RECOVER_STALE (-2)
#define LR_RECOVER_BAD   (-3)
int  parity_recover_block(lr_state *s, unsigned drive_idx, uint32_t pos,
                          void *out_buf);

/* Suffix of the temporary file a rebuild writes before renaming it into
 * place on the data drive. */

/* ------------------------------------------------------------------ */
/* Scrub                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t positions_checked;
    uint32_t parity_mismatches;  /* positions where parity or a checksum differs */
    uint32_t parity_fixed;
    uint32_t read_errors;
    uint32_t positions_pending;  /* differed, but waiting in the journal: not counted */
    uint32_t blocks_damaged;     /* blocks that do not match their checksums */
    uint32_t blocks_restored;    /* of those, put back from parity */
} lr_scrub_result;

/*
 * Walk every parity position and verify that stored parity matches
 * recomputed parity on every level in use, and that every data block
 * matches its checksum.  If repair != 0, overwrite mismatched parity blocks
 * with the correct values (use this after a crash), and put back from
 * parity a block that does not match its checksum where parity restores
 * one that does.  Blocks without a checksum get one where parity agrees
 * with the data.  Positions waiting in the journal are not counted as
 * mismatches.
 *
 * `stop`, if not NULL, is polled before each position; when it becomes
 * non-zero the scrub ends early.  Returns 0 when the walk completed, 1 when
 * it was stopped (result then covers the part done), -1 if out of memory.
 */
int  parity_scrub(lr_state *s, lr_scrub_result *result, int repair,
                  const volatile int *stop);

/* ------------------------------------------------------------------ */
/* Vector allocator                                                     */
/* ------------------------------------------------------------------ */

/*
 * Allocate n blocks of block_size bytes each, 64-byte aligned (safe for
 * ISA-L AVX2 paths).  Returns a void*[n] pointer array; free *freeptr
 * (not the returned pointer) to release everything.
 *
 * Returns NULL on allocation failure.
 */
void **lr_alloc_vector(int n, uint32_t block_size, void **freeptr);

#endif /* LR_PARITY_H */
