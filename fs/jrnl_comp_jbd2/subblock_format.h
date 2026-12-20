/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Experimental sub-block container v1. Pure byte codec shared with userspace
 * tests. This does not enable a journal feature or authorize partial replay.
 * All integers are big endian; no C struct layout appears on disk.
 */
#ifndef _JRNL_COMP_JBD2_SUBBLOCK_FORMAT_H
#define _JRNL_COMP_JBD2_SUBBLOCK_FORMAT_H

#define JRNL_COMP_JBD2_SB_BLOCK_SIZE 4096U
#define JRNL_COMP_JBD2_SB_HEADER_SIZE 32U
#define JRNL_COMP_JBD2_SB_RECORD_SIZE 12U
#define JRNL_COMP_JBD2_SB_MAGIC 0xc03b3998U
#define JRNL_COMP_JBD2_SB_TYPE 6U
/*
 * Self-committing container: the same layout as type 6, and the only log block
 * of its transaction. A valid checksum and sequence make the transaction
 * committed; the word at JRNL_COMP_JBD2_SB_TIME_OFFSET holds the commit time
 * (seconds, low 32 bits) instead of a reserved zero.
 */
#define JRNL_COMP_JBD2_SB_COMMIT_TYPE 7U
/*
 * Fsync record (journal feature SUBBLOCK_FSYNC): the same layout as type 7,
 * written while its transaction is still running. Its sequence is that
 * transaction's; it holds the ranges and bits of the handles an fsync needed
 * (their closure) as they were when no handle was running. A valid checksum
 * makes it durable on its own: replay applies it in log order even if its
 * transaction never commits, and it does not end that transaction.
 */
#define JRNL_COMP_JBD2_SB_FSYNC_TYPE 8U
#define JRNL_COMP_JBD2_SB_VERSION 1U
#define JRNL_COMP_JBD2_SB_TIME_OFFSET 20U
#define JRNL_COMP_JBD2_SB_CSUM_OFFSET 24U

/*
 * Bit record (journal feature SUBBLOCK_DERIVE): the record's offset field holds
 * this flag instead of a byte offset, and its payload is a list of 4-byte
 * entries, each a run of bits of the target block set to one value:
 *   u16 first bit, u16 (value << 15) | (count - 1).
 * Replay sets or clears each run in the home block, in record order, so the
 * result does not depend on the home block's earlier value of those bits.
 */
#define JRNL_COMP_JBD2_SB_BITS_FLAG 0x8000U
#define JRNL_COMP_JBD2_SB_BITS_ENTRY 4U

/* Container size is the journal block size, not an on-disk fixed constant.
 * 4096 remains the maximum representable source for the 64-unit bitmap.
 */
static inline int jrnl_comp_jbd2_sb_size_valid(unsigned int size)
{
	return size == 1024 || size == 2048 || size == 4096;
}

static inline unsigned int jrnl_comp_jbd2_sb_get16(const unsigned char *p)
{
	return ((unsigned int)p[0] << 8) | p[1];
}

static inline unsigned int jrnl_comp_jbd2_sb_get32(const unsigned char *p)
{
	return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
	       ((unsigned int)p[2] << 8) | p[3];
}

static inline unsigned long long jrnl_comp_jbd2_sb_get64(const unsigned char *p)
{
	return ((unsigned long long)jrnl_comp_jbd2_sb_get32(p) << 32) |
	       jrnl_comp_jbd2_sb_get32(p + 4);
}

static inline void jrnl_comp_jbd2_sb_put16(unsigned char *p, unsigned int v)
{
	p[0] = v >> 8;
	p[1] = v;
}

static inline void jrnl_comp_jbd2_sb_put32(unsigned char *p, unsigned int v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

static inline void jrnl_comp_jbd2_sb_put64(unsigned char *p, unsigned long long v)
{
	jrnl_comp_jbd2_sb_put32(p, v >> 32);
	jrnl_comp_jbd2_sb_put32(p + 4, v);
}

static inline int jrnl_comp_jbd2_sb_granularity_valid(unsigned int granularity)
{
	return granularity == 64 || granularity == 128 || granularity == 256;
}

static inline int jrnl_comp_jbd2_sb_type_valid(unsigned int type)
{
	return type == JRNL_COMP_JBD2_SB_TYPE || type == JRNL_COMP_JBD2_SB_COMMIT_TYPE ||
	       type == JRNL_COMP_JBD2_SB_FSYNC_TYPE;
}

/* Caller provides exactly one writable filesystem block. */
static inline int jrnl_comp_jbd2_sb_init_type(unsigned char *data, unsigned int size,
			      unsigned int sequence, unsigned int granularity,
			      unsigned int type)
{
	unsigned int i;

	if (!jrnl_comp_jbd2_sb_size_valid(size) ||
	    !jrnl_comp_jbd2_sb_granularity_valid(granularity) ||
	    !jrnl_comp_jbd2_sb_type_valid(type))
		return -1;
	for (i = 0; i < size; i++)
		data[i] = 0;
	jrnl_comp_jbd2_sb_put32(data, JRNL_COMP_JBD2_SB_MAGIC);
	jrnl_comp_jbd2_sb_put32(data + 4, type);
	jrnl_comp_jbd2_sb_put32(data + 8, sequence);
	jrnl_comp_jbd2_sb_put16(data + 12, JRNL_COMP_JBD2_SB_VERSION);
	jrnl_comp_jbd2_sb_put16(data + 14, granularity);
	jrnl_comp_jbd2_sb_put16(data + 16, JRNL_COMP_JBD2_SB_HEADER_SIZE);
	return 0;
}

static inline int jrnl_comp_jbd2_sb_init(unsigned char *data, unsigned int size,
			      unsigned int sequence, unsigned int granularity)
{
	return jrnl_comp_jbd2_sb_init_type(data, size, sequence, granularity,
					   JRNL_COMP_JBD2_SB_TYPE);
}

/*
 * Append from a stable, normalized full image. -1: invalid input, -2: no room.
 * No mutation on error. Source bytes are copied, never retained by reference.
 * This builder consumes its own previously initialized/validated container.
 */
static inline int jrnl_comp_jbd2_sb_append(unsigned char *data, unsigned int size,
		unsigned long long block, unsigned int offset, unsigned int length,
		const unsigned char *image)
{
	unsigned int granularity, used, records, i;

	if (!jrnl_comp_jbd2_sb_size_valid(size))
		return -1;
	granularity = jrnl_comp_jbd2_sb_get16(data + 14);
	used = jrnl_comp_jbd2_sb_get16(data + 16);
	records = jrnl_comp_jbd2_sb_get16(data + 18);
	if (!jrnl_comp_jbd2_sb_granularity_valid(granularity) ||
	    used < JRNL_COMP_JBD2_SB_HEADER_SIZE || used > size ||
	    offset >= size || !length || length > size - offset ||
	    offset % granularity || length % granularity)
		return -1;
	if (size - used < JRNL_COMP_JBD2_SB_RECORD_SIZE ||
	    length > size - used - JRNL_COMP_JBD2_SB_RECORD_SIZE)
		return -2;
	jrnl_comp_jbd2_sb_put64(data + used, block);
	jrnl_comp_jbd2_sb_put16(data + used + 8, offset);
	jrnl_comp_jbd2_sb_put16(data + used + 10, length);
	for (i = 0; i < length; i++)
		data[used + JRNL_COMP_JBD2_SB_RECORD_SIZE + i] = image[offset + i];
	jrnl_comp_jbd2_sb_put16(data + 16, used + JRNL_COMP_JBD2_SB_RECORD_SIZE + length);
	jrnl_comp_jbd2_sb_put16(data + 18, records + 1);
	/* Appending invalidates the previous container checksum. */
	jrnl_comp_jbd2_sb_put32(data + JRNL_COMP_JBD2_SB_CSUM_OFFSET, 0);
	return 0;
}

static inline int jrnl_comp_jbd2_sb_test_bit(const unsigned char *image, unsigned int bit)
{
	return (image[bit / 8] >> (bit % 8)) & 1;	/* little-endian bit order, as ext4 */
}

/*
 * True if the 8 touched-mask bytes at p are all zero: one unaligned 8-byte
 * load (only compared with zero, so byte order does not matter).
 */
static inline int jrnl_comp_jbd2_sb_zero8(const unsigned char *p)
{
	unsigned long long w;

	__builtin_memcpy(&w, p, 8);
	return !w;
}

/*
 * Bytes a bit record for touched (one bit per image bit, same order) needs,
 * header included, or 0 if no bit is touched. Runs split where the image
 * value changes.
 */
static inline unsigned int jrnl_comp_jbd2_sb_bits_required(const unsigned char *touched,
		const unsigned char *image, unsigned int size)
{
	unsigned int bit, entries = 0, count = 0, value = 0, run = 0;

	for (bit = 0; bit < size * 8; bit++) {
		/* A zero word is eight zero bytes: the same as eight byte skips. */
		if (!(bit % 64)) {
			while (bit + 64 <= size * 8 && jrnl_comp_jbd2_sb_zero8(touched + bit / 8)) {
				bit += 64;
				run = 0;
			}
			if (bit >= size * 8)
				break;
		}
		if (!(bit % 8) && !touched[bit / 8]) {
			bit += 7;
			run = 0;
			continue;
		}
		if (!jrnl_comp_jbd2_sb_test_bit(touched, bit)) {
			run = 0;
			continue;
		}
		if (run && count < 0x8000 &&
		    jrnl_comp_jbd2_sb_test_bit(image, bit) == value) {
			count++;
		} else {
			entries++;
			count = 1;
			value = jrnl_comp_jbd2_sb_test_bit(image, bit);
		}
		run = 1;
	}
	return entries ? JRNL_COMP_JBD2_SB_RECORD_SIZE + entries * JRNL_COMP_JBD2_SB_BITS_ENTRY : 0;
}

/*
 * Append a bit record giving image's value of every touched bit.
 * -1: invalid input or nothing touched, -2: no room. No mutation on error.
 */
static inline int jrnl_comp_jbd2_sb_append_bits(unsigned char *data, unsigned int size,
		unsigned long long block, const unsigned char *touched,
		const unsigned char *image)
{
	unsigned int used, records, need, pos, bit, count = 0, value = 0, run = 0;

	if (!jrnl_comp_jbd2_sb_size_valid(size))
		return -1;
	used = jrnl_comp_jbd2_sb_get16(data + 16);
	records = jrnl_comp_jbd2_sb_get16(data + 18);
	if (used < JRNL_COMP_JBD2_SB_HEADER_SIZE || used > size)
		return -1;
	need = jrnl_comp_jbd2_sb_bits_required(touched, image, size);
	if (!need)
		return -1;
	if (need > size - used)
		return -2;
	jrnl_comp_jbd2_sb_put64(data + used, block);
	jrnl_comp_jbd2_sb_put16(data + used + 8, JRNL_COMP_JBD2_SB_BITS_FLAG);
	jrnl_comp_jbd2_sb_put16(data + used + 10, need - JRNL_COMP_JBD2_SB_RECORD_SIZE);
	pos = used + JRNL_COMP_JBD2_SB_RECORD_SIZE - JRNL_COMP_JBD2_SB_BITS_ENTRY;
	for (bit = 0; bit < size * 8; bit++) {
		/* A zero word is eight zero bytes: the same as eight byte skips. */
		if (!(bit % 64)) {
			while (bit + 64 <= size * 8 && jrnl_comp_jbd2_sb_zero8(touched + bit / 8)) {
				bit += 64;
				run = 0;
			}
			if (bit >= size * 8)
				break;
		}
		if (!(bit % 8) && !touched[bit / 8]) {
			bit += 7;
			run = 0;
			continue;
		}
		if (!jrnl_comp_jbd2_sb_test_bit(touched, bit)) {
			run = 0;
			continue;
		}
		if (run && count < 0x8000 &&
		    jrnl_comp_jbd2_sb_test_bit(image, bit) == value) {
			count++;
		} else {
			pos += JRNL_COMP_JBD2_SB_BITS_ENTRY;
			count = 1;
			value = jrnl_comp_jbd2_sb_test_bit(image, bit);
			jrnl_comp_jbd2_sb_put16(data + pos, bit);
		}
		jrnl_comp_jbd2_sb_put16(data + pos + 2, (value << 15) | (count - 1));
		run = 1;
	}
	jrnl_comp_jbd2_sb_put16(data + 16, used + need);
	jrnl_comp_jbd2_sb_put16(data + 18, records + 1);
	jrnl_comp_jbd2_sb_put32(data + JRNL_COMP_JBD2_SB_CSUM_OFFSET, 0);
	return 0;
}

/* Mark count bits from first in a byte-order touched mask (ext4 bit order). */
static inline void jrnl_comp_jbd2_sb_touch_bits(unsigned char *touched, unsigned int first,
						unsigned int count)
{
	while (count && first % 8) {
		touched[first / 8] |= 1U << (first % 8);
		first++;
		count--;
	}
	while (count >= 8) {
		touched[first / 8] = 0xff;
		first += 8;
		count -= 8;
	}
	while (count--) {
		touched[first / 8] |= 1U << (first % 8);
		first++;
	}
}

/* Apply a validated bit record's payload to a home block image. */
static inline void jrnl_comp_jbd2_sb_apply_bits(unsigned char *home, const unsigned char *p,
						unsigned int length)
{
	unsigned int i;

	for (i = 0; i < length; i += JRNL_COMP_JBD2_SB_BITS_ENTRY) {
		unsigned int bit = jrnl_comp_jbd2_sb_get16(p + i);
		unsigned int word = jrnl_comp_jbd2_sb_get16(p + i + 2);
		unsigned int count = (word & 0x7fff) + 1, value = word >> 15;

		for (; count; count--, bit++) {
			if (value)
				home[bit / 8] |= 1U << (bit % 8);
			else
				home[bit / 8] &= ~(1U << (bit % 8));
		}
	}
}

/* A bit record's payload: whole entries, each run inside a block of size bytes. */
static inline int jrnl_comp_jbd2_sb_bits_valid(const unsigned char *p, unsigned int length,
					       unsigned int avail, unsigned int size)
{
	unsigned int i;

	if (!length || length % JRNL_COMP_JBD2_SB_BITS_ENTRY || length > avail)
		return -1;
	for (i = 0; i < length; i += JRNL_COMP_JBD2_SB_BITS_ENTRY) {
		unsigned int first = jrnl_comp_jbd2_sb_get16(p + i);
		unsigned int count = (jrnl_comp_jbd2_sb_get16(p + i + 2) & 0x7fff) + 1;

		if (first >= size * 8 || count > size * 8 - first)
			return -1;
	}
	return 0;
}

/*
 * Full structural validation before any record is replayed. Checksum validation
 * is deliberately separate and mandatory at the kernel boundary. Target-device
 * bounds, reserved blocks, transaction order, revokes and feature negotiation
 * are also caller responsibilities. Empty containers are not valid log records.
 */
static inline int jrnl_comp_jbd2_sb_validate_type(const unsigned char *data, unsigned int size,
				 unsigned int sequence, unsigned int type)
{
	unsigned int granularity, used, records, pos, i;

	if (!jrnl_comp_jbd2_sb_size_valid(size) || !jrnl_comp_jbd2_sb_type_valid(type))
		return -1;
	if (jrnl_comp_jbd2_sb_get32(data) != JRNL_COMP_JBD2_SB_MAGIC ||
	    jrnl_comp_jbd2_sb_get32(data + 4) != type ||
	    jrnl_comp_jbd2_sb_get32(data + 8) != sequence ||
	    jrnl_comp_jbd2_sb_get16(data + 12) != JRNL_COMP_JBD2_SB_VERSION ||
	    (type == JRNL_COMP_JBD2_SB_TYPE &&
	     jrnl_comp_jbd2_sb_get32(data + JRNL_COMP_JBD2_SB_TIME_OFFSET)) ||
	    jrnl_comp_jbd2_sb_get32(data + 28))
		return -1;
	granularity = jrnl_comp_jbd2_sb_get16(data + 14);
	used = jrnl_comp_jbd2_sb_get16(data + 16);
	records = jrnl_comp_jbd2_sb_get16(data + 18);
	if (!jrnl_comp_jbd2_sb_granularity_valid(granularity) ||
	    used < JRNL_COMP_JBD2_SB_HEADER_SIZE || used > size || !records ||
	    records > (used - JRNL_COMP_JBD2_SB_HEADER_SIZE) / JRNL_COMP_JBD2_SB_RECORD_SIZE)
		return -1;
	pos = JRNL_COMP_JBD2_SB_HEADER_SIZE;
	for (i = 0; i < records; i++) {
		unsigned int offset, length;

		if (used - pos < JRNL_COMP_JBD2_SB_RECORD_SIZE)
			return -1;
		offset = jrnl_comp_jbd2_sb_get16(data + pos + 8);
		length = jrnl_comp_jbd2_sb_get16(data + pos + 10);
		pos += JRNL_COMP_JBD2_SB_RECORD_SIZE;
		if (offset == JRNL_COMP_JBD2_SB_BITS_FLAG) {
			if (used - pos < length ||
			    jrnl_comp_jbd2_sb_bits_valid(data + pos, length, used - pos, size))
				return -1;
			pos += length;
			continue;
		}
		if (offset >= size || !length || length > size - offset ||
		    offset % granularity || length % granularity ||
		    length > used - pos)
			return -1;
		pos += length;
	}
	if (pos != used)
		return -1;
	/* No unaccounted records or stale memory may follow the record stream. */
	for (i = used; i < size; i++)
		if (data[i])
			return -1;
	return 0;
}

static inline int jrnl_comp_jbd2_sb_validate(const unsigned char *data, unsigned int size,
				 unsigned int sequence)
{
	return jrnl_comp_jbd2_sb_validate_type(data, size, sequence, JRNL_COMP_JBD2_SB_TYPE);
}

/* Convert byte extents into a 64-byte-unit bitmap, checking overflow first. */
static inline int jrnl_comp_jbd2_sb_mark(unsigned long long *mask, unsigned int offset,
			       unsigned int length)
{
	unsigned int first, last, i;

	if (offset >= JRNL_COMP_JBD2_SB_BLOCK_SIZE || !length ||
	    length > JRNL_COMP_JBD2_SB_BLOCK_SIZE - offset)
		return -1;
	first = offset / 64;
	last = (offset + length - 1) / 64;
	for (i = first; i <= last; i++)
		*mask |= 1ULL << i;
	return 0;
}

/* Expand fine dirty units outward to a configured granularity. */
static inline unsigned long long jrnl_comp_jbd2_sb_expand(unsigned long long mask,
					       unsigned int granularity)
{
	unsigned long long expanded = 0, bits;
	unsigned int i, units;

	if (!jrnl_comp_jbd2_sb_granularity_valid(granularity))
		return 0;
	units = granularity / 64;
	for (i = 0; i < 64; i += units) {
		bits = ((1ULL << units) - 1) << i;
		if (mask & bits)
			expanded |= bits;
	}
	return expanded;
}
#endif
