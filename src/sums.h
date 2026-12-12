#ifndef LR_SUMS_H
#define LR_SUMS_H

/*
 * Block checksums: a CRC-64 of every data block parity covers, kept per
 * drive in <first_content_path>.sums.N (N the drive's place in the config,
 * from 1), so that a scrub can tell a block that has gone bad on its drive
 * from parity that is out of date, and restore the block from parity.
 *
 * The entry for drive d at position p is the checksum of the block_size
 * bytes (zero padded past the file's end) that parity at p was last
 * computed from; 0 means unknown (never computed, or the drive holds no
 * file there).  The drain writes the entries of the blocks it recomputes
 * parity from, from the same buffers, so an entry and the parity at its
 * position always describe the same bytes.
 *
 * Each file has a LR_SUMS_HDR-byte header (array ID, drive name, block
 * size); entry p is the 8 bytes at LR_SUMS_HDR + 8 * p, little-endian.  A
 * file that is missing, or whose header names another array, drive or
 * block size, starts empty: every entry unknown.
 *
 * A drive whose file cannot be opened, or a write to which fails, has its
 * checksums off: they read as unknown, and nothing is checked.
 */

#include <stdint.h>
#include <stddef.h>

struct lr_state;

#define LR_SUMS_HDR 4096

/* The checksum of a block: never 0, so 0 can mean unknown. */
uint64_t sums_of(const void *buf, size_t len);

/*
 * Open the checksum file of every drive.  LR_SUMS_KEEP creates any that is
 * missing; LR_SUMS_RESET also empties them (what parity describes is not
 * known, so neither is what the checksums describe); LR_SUMS_READ opens
 * only those there are, to read (an offline rebuild), and never writes.
 * Returns 0, or -1 if memory ran out.  A drive whose file cannot be opened
 * has its checksums off, with a warning (not for LR_SUMS_READ).
 */
#define LR_SUMS_KEEP  0
#define LR_SUMS_RESET 1
#define LR_SUMS_READ  2
int      sums_open(struct lr_state *s, int how);
void     sums_close(struct lr_state *s);

/* Whether drive d has checksums (its file is open: read-only after
 * LR_SUMS_READ). */
int      sums_on(struct lr_state *s, unsigned d);

/* The entry for drive d at pos: 0 if unknown, off, or unreadable. */
uint64_t sums_get(struct lr_state *s, unsigned d, uint32_t pos);

/* Set the entry for drive d at pos.  A write that fails empties the
 * drive's file and turns its checksums off, with a warning. */
void     sums_put(struct lr_state *s, unsigned d, uint32_t pos, uint64_t v);

/* Make the entries written so far durable.  A drive whose sync fails has
 * its checksums turned off as above. */
void     sums_sync(struct lr_state *s);

/* "on", "suspect", "partial" (some drives off) or "off", for status. */
const char *sums_state_word(struct lr_state *s);

#endif /* LR_SUMS_H */
