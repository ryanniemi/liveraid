#ifndef LR_PARITY_H
#define LR_PARITY_H

#include "state.h"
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
    unsigned nd;                 /* number of data drives at open time */
    uint32_t block_size;

    /* ISA-L: (nd+np)*nd Cauchy encoding matrix and precomputed tables */
    uint8_t *enc_matrix;         /* (nd+np) * nd bytes */
    uint8_t *gftbls;             /* 32 * nd * np bytes */
} lr_parity_handle;

/*
 * Fill m, an (nd+np) x nd matrix, with the encoding matrix: identity rows
 * for the data drives followed by one row of coefficients per parity level.
 * See parity.c for why the coefficients do not depend on nd or np.
 */
void parity_gen_matrix(uint8_t *m, unsigned nd, unsigned np);

/* Open/create parity files.  Returns 0 on success. */
int  parity_open(lr_parity_handle *ph, const lr_config *cfg);
void parity_close(lr_parity_handle *ph);

/* Read one block from parity level `lev` at position `pos`. */
int  parity_read_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                       void *buf);

/* Write one block to parity level `lev` at position `pos`. */
int  parity_write_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                        const void *buf);

/*
 * Recompute parity for position `pos` using current data blocks.
 * `scratch_v` must have room for (nd + np) blocks of block_size bytes;
 * use lr_alloc_vector() to obtain it.
 *
 * Returns 0 when the parity blocks were written.  Returns -1, leaving the
 * position's parity stale, when a parity write failed or when a data block
 * that should exist could not be read (in which case nothing is written).
 */
int  parity_update_position(lr_state *s, uint32_t pos, void **scratch_v);

/*
 * Reconstruct one data block for drive `drive_idx` at parity position `pos`.
 * Additional drives returning EIO are auto-detected (up to np total failures).
 *
 * Caller must hold state_lock for reading.
 * Returns 0 on success, -1 if too many failures or parity unavailable, and
 * LR_RECOVER_STALE if the position's parity is not current (it is waiting
 * in the journal, or could not be recomputed), so cannot be decoded with.
 */
#define LR_RECOVER_STALE (-2)
int  parity_recover_block(lr_state *s, unsigned drive_idx, uint32_t pos,
                          void *out_buf);

/* Suffix of the temporary file a rebuild writes before renaming it into
 * place on the data drive. */
#define LR_REBUILD_SUFFIX ".lr-rebuild"

/* ------------------------------------------------------------------ */
/* Scrub                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t positions_checked;
    uint32_t parity_mismatches;
    uint32_t parity_fixed;
    uint32_t read_errors;
} lr_scrub_result;

/*
 * Walk every parity position and verify stored parity matches recomputed.
 * If repair != 0, overwrite any mismatched parity blocks with the correct
 * values (use this after adding a new parity level or after a crash).
 */
int  parity_scrub(lr_state *s, lr_scrub_result *result, int repair);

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
