// SPDX-License-Identifier: GPL-2.0+
/*
 * linux/fs/jrnl_comp_jbd2/commit.c
 *
 * Written by Stephen C. Tweedie <sct@redhat.com>, 1998
 *
 * Copyright 1998 Red Hat corp --- All Rights Reserved
 *
 * Journal commit routines for the generic filesystem journaling code;
 * part of the ext2fs journaling system.
 */

#include <linux/time.h>
#include <linux/fs.h>
#include <linux/jrnl_comp_jbd2.h>
#include "interval_diag.h"
#include "subblock.h"
#include "closure.h"
#include "flush_inline.h"
#include <trace/events/jrnl_comp_cjfs.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/jiffies.h>
#include <linux/crc32.h>
#include <linux/writeback.h>
#include <linux/backing-dev.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/bitops.h>
#include <linux/moduleparam.h>
#include <trace/events/jrnl_comp_jbd2.h>

/*
 * Pipelined commit (level 1). When set, the commit thread hands a transaction
 * to the flush thread as soon as its commit record is submitted, instead of
 * waiting for that write to complete, and starts the next commit. The record
 * is still submitted only after the transaction's ordered data and log
 * blocks have completed, so the on-disk format and recovery are unchanged:
 * replay stops at the first transaction without a valid commit block, which
 * discards any later transaction whose predecessor's record did not reach
 * the disk.
 *
 * Durability moves entirely to the flush thread, which already waits for
 * every log block and commit record in TID order before advancing
 * j_flush_sequence. fsync and other durability waiters, version release,
 * checkpoint insertion, freed-block release (j_commit_callback) and log-tail
 * updates already key on that point. j_commit_sequence may then run ahead of
 * j_flush_sequence by more than one transaction; it means "record
 * submitted", not "durable".
 *
 * Read once per commit, so it can be changed at runtime.
 */
static bool pipeline_commit;
module_param(pipeline_commit, bool, 0644);

/*
 * Run the flush stage on the commit thread instead of waking kjournald2flush.
 * 1: serial commits, when this transaction is the only one handed off and no
 * later commit has been requested; 2: the same, also for pipelined commits;
 * 3: always (one journal thread): every hand-off drains the flushing list
 * inline and nothing else wakes the flush thread, which then only exits at
 * unmount. The two threads are serialized per journal by a mutex kept in a
 * small global table, so the journal structure is unchanged. Read per commit;
 * change it only with no jrnl_comp filesystem mounted.
 */
int jrnl_comp_jbd2_flush_inline;
module_param_named(flush_inline, jrnl_comp_jbd2_flush_inline, int, 0644);
MODULE_PARM_DESC(flush_inline, "Flush stage on the commit thread: 0 off, 1 serial when alone, 2 also pipelined, 3 always (one thread)");

/* Closure fsync records are written only with serial commit (closure.c). */
bool jrnl_comp_jbd2_pipeline_commit_enabled(void)
{
	return READ_ONCE(pipeline_commit);
}

/* The flush stage is serialized per journal (commit thread inline vs kjournald2flush). */
static struct mutex *flush_lock_get(jrnl_comp_journal_t *journal)
{
	return &journal->j_flush_run_mutex;
}
MODULE_PARM_DESC(pipeline_commit,
		 "Start the next commit without waiting for the previous commit record");

/*
 * When a sub-block transaction fits in one container (every logged buffer has
 * a sub-block image, no revokes, no async_commit), write that container as the
 * transaction's only log block, with the commit record's PREFLUSH/FUA, instead
 * of a type-6 container followed by a commit block. Recovery accepts it as a
 * committed transaction (type 7). Read once per commit.
 */
static bool subblock_onecommit;
module_param(subblock_onecommit, bool, 0644);
MODULE_PARM_DESC(subblock_onecommit,
		 "Write a sub-block transaction that fits in one block as a self-committing container");
/* Self-committing containers submitted, all journals (diagnostic, approximate). */
/*
 * Write a self-committing container with FUA only, without a cache flush
 * before it, when nothing written outside the journal depends on that flush:
 * no ordered data in the transaction, no fsync relying on the commit for its
 * data (t_need_data_flush), no log-tail update in this commit, and the journal
 * on the filesystem device. The container is the transaction's only log block,
 * so no journal body has to be flushed ahead of it (FastCommit, ATC'24, 5.3).
 */
static bool selective_flush;
module_param(selective_flush, bool, 0644);
MODULE_PARM_DESC(selective_flush, "FUA-only single-block commit when no data or tail update depends on a flush");

static unsigned long subblock_onecommit_fua;
module_param(subblock_onecommit_fua, ulong, 0444);
MODULE_PARM_DESC(subblock_onecommit_fua, "Self-committing containers written without a preceding cache flush");

static unsigned long subblock_onecommits;
module_param(subblock_onecommits, ulong, 0444);
MODULE_PARM_DESC(subblock_onecommits, "Self-committing containers submitted since load");
/* Containers prepared as self-committing but written as type 6 (diagnostic). */
static unsigned long subblock_onecommit_demoted;
module_param(subblock_onecommit_demoted, ulong, 0444);
MODULE_PARM_DESC(subblock_onecommit_demoted,
		 "Self-committing containers demoted to ordinary containers since load");
/* Fit tests that found t_nr_buffers different from the list length (diagnostic). */
static unsigned long subblock_onecommit_miscount;
module_param(subblock_onecommit_miscount, ulong, 0444);
MODULE_PARM_DESC(subblock_onecommit_miscount,
		 "Committing transactions whose buffer count differed from their list");

/*
 * IO end handler for temporary buffer_heads handling writes to the journal.
 */
static void journal_end_buffer_io_sync(struct buffer_head *bh, int uptodate)
{
	struct jrnl_comp_io_context *io = bh->b_private;
	struct buffer_head *orig_bh = io ? io->source : NULL;

	BUFFER_TRACE(bh, "");
	if (uptodate)
		set_buffer_uptodate(bh);
	else
		clear_buffer_uptodate(bh);
	if (io && io->entry) {
		clear_bit_unlock(0, &io->entry->b_io_state);
		smp_mb__after_atomic();
		wake_up_bit(&io->entry->b_io_state, 0);
	}
	if (orig_bh) {
		clear_bit_unlock(BH_Shadow, &orig_bh->b_state);
		smp_mb__after_atomic();
		wake_up_bit(&orig_bh->b_state, BH_Shadow);
	}
	bh->b_private = NULL;
	kfree(io);
	unlock_buffer(bh);
}

/* One packed I/O retains the shadow pairing for every source it contains. */
struct subblock_io {
	unsigned int count;
	struct buffer_head *sources[64];
};

static void journal_end_subblock_io(struct buffer_head *bh, int uptodate)
{
	struct subblock_io *io = bh->b_private;
	unsigned int i;

	for (i = 0; i < io->count; i++)
		journal_end_buffer_io_sync(io->sources[i], uptodate);
	bh->b_private = NULL;
	kfree(io);
	journal_end_buffer_io_sync(bh, uptodate);
}

static void journal_submit_subblock(jrnl_comp_transaction_t *t, struct buffer_head *bh)
{
	jrnl_comp_journal_t *j = t->t_journal;

	jrnl_comp_jbd2_subblock_set_csum(j, bh);
	lock_buffer(bh);
	clear_buffer_dirty(bh);
	set_buffer_uptodate(bh);
	bh->b_end_io = journal_end_subblock_io;
	j->j_subblock_containers++;
	submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
}

/*
 * How one buffer of a sub-block transaction is logged. mask: expanded byte
 * ranges; bit_bytes: size of its bit record (derive mode), 0 if none. Both
 * zero: the buffer is derivable and logs nothing, but still travels with a
 * container so that its commit and checkpoint lifecycle are unchanged.
 */
struct subblock_plan {
	unsigned long long mask;
	unsigned int bit_bytes;
	/*
	 * Packing only: a block-sized copy of the touched bits, taken under
	 * b_state_lock with the plan. With version depth 1 a handle of the
	 * next transaction shares this entry and resets the touched bits when
	 * it first dirties the buffer; the plan then sees a full image, but a
	 * reset after planning must not reach the record.
	 */
	unsigned char *touched;
};

/*
 * Plan jh's entry in t; false if the buffer must be logged as a full image.
 * Also returns the next buffer on t's list. A committing version's masks no
 * longer change, and its bytes are those of b_frozen_data if a later handle
 * has copied it, else of the buffer (which a later handle copies under
 * b_state_lock before changing it): both are stable here.
 */
static bool journal_subblock_plan(jrnl_comp_transaction_t *t,
		struct jrnl_comp_journal_head *jh, struct b_jh_entry *entry,
		struct jrnl_comp_journal_head **next, struct subblock_plan *plan)
{
	unsigned int size = t->t_journal->j_blocksize, units = size / 64, derive = 0;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);
	unsigned long long mask;

	plan->mask = 0;
	plan->bit_bytes = 0;
	spin_lock(&jh->b_state_lock);
	*next = entry->b_tnext;
	mask = entry->b_subblock_tid == t->t_tid ?
		entry->b_subblock_dirty : ~0ULL;
	/* The packed image is taken after the trigger: add the bytes it writes. */
	jrnl_comp_jbd2_sb_mark_trigger(&mask, entry->b_triggers);
	jrnl_comp_jbd2_sb_mark_trigger(&mask, entry->b_frozen_triggers);
	mask = jrnl_comp_jbd2_sb_expand(mask, t->t_subblock_granularity);
	if (t->t_subblock_derive && entry->b_derive_tid == t->t_tid)
		derive = entry->b_derive_state;
	if (mask != ~0ULL && bh->b_size == size && (derive & JRNL_COMP_JBD2_DERIVE_BITS)) {
		const unsigned char *image = entry->b_frozen_data ?
			(unsigned char *)entry->b_frozen_data : (unsigned char *)bh->b_data;

		plan->bit_bytes = jrnl_comp_jbd2_sb_bits_required(entry->b_derive_bits,
								  image, size);
		if (plan->touched)
			memcpy(plan->touched, entry->b_derive_bits, size);
	}
	spin_unlock(&jh->b_state_lock);
	if (mask == ~0ULL || bh->b_size != size)
		return false;
	if (!mask && !derive)
		return false;
	/* Never turn an invalid out-of-block mark into a partial image. */
	if (units < 64 && (mask >> units))
		return false;
	plan->mask = mask;
	return true;
}

/* Container bytes (records and payload) needed for one source's mask. */
static unsigned int journal_subblock_required(unsigned long long mask, unsigned int units,
					      unsigned int *bytes)
{
	unsigned int i, runs = 0;

	*bytes = 0;
	for (i = 0; i < units; i++) {
		if (!(mask & (1ULL << i)))
			continue;
		*bytes += 64;
		if (!i || !(mask & (1ULL << (i - 1))))
			runs++;
	}
	return *bytes + runs * JRNL_COMP_JBD2_SB_RECORD_SIZE;
}

/*
 * Can t be written as one self-committing container? Every buffer must take a
 * sub-block image and all of them must fit in one block, which must hold at
 * least one record. A committing transaction's masks no longer change, so the
 * packer sees the same answer.
 */
static bool journal_subblock_onecommit_fits(jrnl_comp_transaction_t *t)
{
	jrnl_comp_journal_t *j = t->t_journal;
	struct jrnl_comp_journal_head *first = t->t_buffers, *jh = first, *next;
	unsigned int size = j->j_blocksize, units = size / 64;
	unsigned int used = JRNL_COMP_JBD2_SB_HEADER_SIZE, sources = 0, bytes;
	int slot = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(t);

	if (!t->t_subblock_granularity || !jh || !t->t_jrnl_comp_cjfs_eager ||
	    !jrnl_comp_jbd2_has_feature_subblock(j) || !jrnl_comp_jbd2_has_feature_csum3(j) ||
	    !jrnl_comp_jbd2_has_feature_subblock_commit(j) ||
	    (t->t_subblock_derive && !jrnl_comp_jbd2_has_feature_subblock_derive(j)) ||
	    jrnl_comp_jbd2_has_feature_async_commit(j) || !jrnl_comp_jbd2_sb_size_valid(size))
		return false;
	/* Walk the whole circular list: every buffer must go into the container. */
	do {
		struct subblock_plan plan = { .touched = NULL };

		if (!journal_subblock_plan(t, jh, jh->b_jh_entry[slot], &next, &plan))
			return false;
		if (plan.mask)
			used += journal_subblock_required(plan.mask, units, &bytes);
		used += plan.bit_bytes;
		if (used > size || ++sources > 64)
			return false;
		jh = next;
	} while (jh && jh != first);
	/* The packer visits t_nr_buffers entries; it must cover the list. */
	if (sources != t->t_nr_buffers) {
		WRITE_ONCE(subblock_onecommit_miscount, READ_ONCE(subblock_onecommit_miscount) + 1);
		return false;
	}
	return used > JRNL_COMP_JBD2_SB_HEADER_SIZE;
}

/*
 * Move one planned source into the open container: take its shadow (the
 * container's I/O completes it) and append its ranges and bit record.
 */
static int journal_pack_one(jrnl_comp_transaction_t *t, struct jrnl_comp_journal_head *jh,
			    struct b_jh_entry *entry, const struct subblock_plan *plan,
			    struct buffer_head *packed, struct subblock_io *io,
			    struct list_head *io_bufs)
{
	jrnl_comp_journal_t *j = t->t_journal;
	struct buffer_head *source = jrnl_comp_jh2bh(jh), *shadow;
	unsigned int size = j->j_blocksize, units = size / 64, i, bytes = 0;
	unsigned long long mask = plan->mask;
	const unsigned char *image;
	int escaped, err = 0;

	atomic_inc(&source->b_count);
	set_buffer_jwrite(source);
	/* This temporary bh is never submitted: the packed I/O completes it. */
	escaped = jrnl_comp_jbd2_journal_write_metadata_buffer(t, jh, &shadow, 0);
	J_ASSERT(escaped >= 0);
	spin_lock(&jh->b_state_lock);
	entry->b_subblock_packed = true;
	entry->b_subblock_packed_tid = t->t_tid;
	spin_unlock(&jh->b_state_lock);
	lock_buffer(shadow);
	clear_buffer_dirty(shadow);
	jrnl_comp_jbd2_file_log_bh(io_bufs, shadow);
	J_ASSERT(io->count < ARRAY_SIZE(io->sources));
	io->sources[io->count++] = shadow;
	t->t_subblock_packed++;
	image = kmap_local_folio(shadow->b_folio,
				offset_in_folio(shadow->b_folio, shadow->b_data));
	for (i = 0; i < units;) {
		unsigned int first, length, pos;

		if (!(mask & (1ULL << i))) {
			i++;
			continue;
		}
		first = i++;
		while (i < units && (mask & (1ULL << i)))
			i++;
		length = (i - first) * 64;
		bytes += length;
		pos = jrnl_comp_jbd2_sb_get16((unsigned char *)packed->b_data + 16);
		J_ASSERT(!jrnl_comp_jbd2_sb_append((unsigned char *)packed->b_data,
			packed->b_size, source->b_blocknr, first * 64, length, image));
		/* Inline payload is unescaped; its magic cannot be a log header. */
		if (escaped && !first)
			jrnl_comp_jbd2_sb_put32((unsigned char *)packed->b_data + pos +
				      JRNL_COMP_JBD2_SB_RECORD_SIZE, JRNL_COMP_JBD2_MAGIC_NUMBER);
	}
	if (plan->bit_bytes) {
		/*
		 * The shadow holds the bytes the plan was computed from, except
		 * that an escaped shadow has its first word zeroed: take the
		 * bits from a copy with the journal magic put back.
		 */
		const unsigned char *bits_image = image;
		unsigned char *copy = NULL;

		if (escaped) {
			copy = kmalloc(size, GFP_NOFS | __GFP_NOFAIL);
			memcpy(copy, image, size);
			jrnl_comp_jbd2_sb_put32(copy, JRNL_COMP_JBD2_MAGIC_NUMBER);
			bits_image = copy;
		}
		if (WARN_ON_ONCE(jrnl_comp_jbd2_sb_append_bits((unsigned char *)packed->b_data,
				packed->b_size, source->b_blocknr, plan->touched, bits_image)))
			err = -EFSCORRUPTED;
		kfree(copy);
		j->j_subblock_bit_records++;
	}
	kunmap_local(image);
	if (mask) {
		j->j_subblock_images++;
		j->j_subblock_payload_bytes += bytes;
	} else if (!plan->bit_bytes) {
		j->j_subblock_derived_unlogged++;
	}
	return err;
}

/*
 * Harvest compact-eligible buffers before the conventional descriptor loop.
 * A source fits entirely in one packed block or stays on the full-image path.
 * Thus packed allocation uses at most one log block per removed source, within
 * the original full-image credit reservation. get_descriptor_buffer consumes
 * one credit per actual packed block; do not charge each packed source again.
 * A derivable source that logs nothing joins an open container, possibly in a
 * second pass; with none open it stays on the full-image path.
 */
/*
 * With commit != NULL the caller has checked journal_subblock_onecommit_fits():
 * everything goes into one type-7 container, which is neither filed on
 * log_bufs nor submitted here but returned to be written as the commit record.
 */
static int journal_pack_subblocks(jrnl_comp_transaction_t *t, struct list_head *io_bufs,
				 struct list_head *log_bufs, struct buffer_head **commit)
{
	jrnl_comp_journal_t *j = t->t_journal;
	struct jrnl_comp_journal_head *jh = t->t_buffers;
	struct buffer_head *packed = NULL;
	struct subblock_io *io = NULL;
	unsigned int gran = t->t_subblock_granularity;
	unsigned int size = j->j_blocksize, units = size / 64;
	int remaining = t->t_nr_buffers, slot = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(t), err = 0;
	bool deferred = false;
	unsigned char *touched = NULL;
	unsigned int type;

	if (!gran)
		return 0;
	if (!t->t_jrnl_comp_cjfs_eager || !jrnl_comp_jbd2_has_feature_subblock(j) ||
	    !jrnl_comp_jbd2_has_feature_csum3(j) || !jrnl_comp_jbd2_sb_size_valid(size) ||
	    (t->t_subblock_derive && !jrnl_comp_jbd2_has_feature_subblock_derive(j)))
		return -EFSCORRUPTED;
	if (t->t_subblock_derive)
		touched = kmalloc(size, GFP_NOFS | __GFP_NOFAIL);
	while (remaining-- && jh && !is_journal_aborted(j)) {
		struct jrnl_comp_journal_head *next;
		struct b_jh_entry *entry = jh->b_jh_entry[slot];
		struct subblock_plan plan = { .touched = touched };
		unsigned int bytes, required = 0, used;

		if (!journal_subblock_plan(t, jh, entry, &next, &plan))
			goto next;
		if (plan.mask)
			required = journal_subblock_required(plan.mask, units, &bytes);
		required += plan.bit_bytes;
		if (!required) {
			if (!packed || io->count == ARRAY_SIZE(io->sources)) {
				deferred = true;
				goto next;
			}
			goto pack;
		}
		if (required > size - JRNL_COMP_JBD2_SB_HEADER_SIZE)
			goto next;
		used = packed ? jrnl_comp_jbd2_sb_get16((unsigned char *)packed->b_data + 16) : 0;
		if (packed && (required > size - used || io->count == ARRAY_SIZE(io->sources))) {
			if (WARN_ON_ONCE(commit)) {
				err = -EFSCORRUPTED;
				break;
			}
			journal_submit_subblock(t, packed);
			packed = NULL;
		}
		if (!packed) {
			io = kzalloc(sizeof(*io), GFP_NOFS);
			if (!io) {
				err = -ENOMEM;
				break;
			}
			type = commit ? JRNL_COMP_JBD2_SB_COMMIT_TYPE : JRNL_COMP_JBD2_SB_TYPE;
			packed = jrnl_comp_jbd2_journal_get_descriptor_buffer(t, type);
			if (!packed) {
				kfree(io);
				err = -EIO;
				break;
			}
			jrnl_comp_jbd2_sb_init_type((unsigned char *)packed->b_data, packed->b_size,
				     t->t_tid, gran, type);
			packed->b_private = io;
			set_buffer_jwrite(packed);
			set_buffer_dirty(packed);
			if (!commit)
				jrnl_comp_jbd2_file_log_bh(log_bufs, packed);
		}
pack:
		err = journal_pack_one(t, jh, entry, &plan, packed, io, io_bufs);
		if (err)
			break;
next:
		jh = next;
	}
	/* Derivable sources met before any container was open. */
	if (deferred && packed && !err) {
		remaining = t->t_nr_buffers;
		jh = t->t_buffers;
		while (remaining-- && jh && !is_journal_aborted(j) &&
		       io->count < ARRAY_SIZE(io->sources)) {
			struct jrnl_comp_journal_head *next;
			struct b_jh_entry *entry = jh->b_jh_entry[slot];
			struct subblock_plan plan = { .touched = touched };

			if (journal_subblock_plan(t, jh, entry, &next, &plan) &&
			    !plan.mask && !plan.bit_bytes) {
				err = journal_pack_one(t, jh, entry, &plan, packed, io, io_bufs);
				if (err)
					break;
			}
			jh = next;
		}
	}
	if (packed && commit)
		*commit = packed;
	else if (packed)
		journal_submit_subblock(t, packed);
	kfree(touched);
	return err;
}

/*
 * Write a self-committing container as the commit record: after ordered data
 * and with the commit record's PREFLUSH/FUA. Its completion also completes the
 * packed sources' shadows. On an aborted journal nothing is written, but the
 * shadows are still released (as failed) so the flush side does not hang.
 */
static void journal_submit_subblock_commit(jrnl_comp_journal_t *journal,
					   jrnl_comp_transaction_t *t, struct buffer_head *bh)
{
	blk_opf_t write_flags = REQ_OP_WRITE | JRNL_COMP_JBD2_JOURNAL_REQ_FLAGS;
	struct timespec64 now;

	if (is_journal_aborted(journal)) {
		lock_buffer(bh);
		clear_buffer_dirty(bh);
		journal_end_subblock_io(bh, 0);
		return;
	}
	ktime_get_coarse_real_ts64(&now);
	jrnl_comp_jbd2_sb_put32((unsigned char *)bh->b_data + JRNL_COMP_JBD2_SB_TIME_OFFSET,
				(u32)now.tv_sec);
	jrnl_comp_jbd2_subblock_set_csum(journal, bh);
	lock_buffer(bh);
	clear_buffer_dirty(bh);
	set_buffer_uptodate(bh);
	bh->b_end_io = journal_end_subblock_io;
	journal->j_subblock_containers++;
	if ((journal->j_flags & JRNL_COMP_JBD2_BARRIER) && t->t_skip_preflush) {
		write_flags |= REQ_FUA;
		WRITE_ONCE(subblock_onecommit_fua, READ_ONCE(subblock_onecommit_fua) + 1);
	} else if (journal->j_flags & JRNL_COMP_JBD2_BARRIER) {
		write_flags |= REQ_PREFLUSH | REQ_FUA;
	}
	WRITE_ONCE(subblock_onecommits, READ_ONCE(subblock_onecommits) + 1);
	trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, t->t_tid,
		t->t_jrnl_comp_cjfs_generation, "subblock_onecommit", 1);
	submit_bh(write_flags, bh);
}

/*
 * When an jrnl_comp_ext4 file is truncated, it is possible that some pages are not
 * successfully freed, because they are attached to a committing transaction.
 * After the transaction commits, these pages are left on the LRU, with no
 * ->mapping, and with attached buffers.  These pages are trivially reclaimable
 * by the VM, but their apparent absence upsets the VM accounting, and it makes
 * the numbers in /proc/meminfo look odd.
 *
 * So here, we have a buffer which has just come off the forget list.  Look to
 * see if we can strip all buffers from the backing page.
 *
 * Called under j_list_lock. The caller provided us with a ref against the
 * buffer, and we drop that here.
 */
static void release_buffer_page(struct buffer_head *bh)
{
	struct folio *folio;

	if (buffer_dirty(bh))
		goto nope;
	if (atomic_read(&bh->b_count) != 1)
		goto nope;
	folio = bh->b_folio;
	if (folio->mapping)
		goto nope;

	/* OK, it's a truncated page */
	if (!folio_trylock(folio))
		goto nope;

	folio_get(folio);
	__brelse(bh);
	try_to_free_buffers(folio);
	folio_unlock(folio);
	folio_put(folio);
	return;

nope:
	__brelse(bh);
}

static void jrnl_comp_jbd2_commit_block_csum_set(jrnl_comp_journal_t *j, struct buffer_head *bh)
{
	struct commit_header *h;
	__u32 csum;

	if (!jrnl_comp_jbd2_journal_has_csum_v2or3(j))
		return;

	h = (struct commit_header *)(bh->b_data);
	h->h_chksum_type = 0;
	h->h_chksum_size = 0;
	h->h_chksum[0] = 0;
	csum = jrnl_comp_jbd2_chksum(j->j_csum_seed, bh->b_data, j->j_blocksize);
	h->h_chksum[0] = cpu_to_be32(csum);
}

/*
 * Done it all: now submit the commit record.  We should have
 * cleaned up our previous buffers by now, so if we are in abort
 * mode we can now just skip the rest of the journal write
 * entirely.
 *
 * Returns 1 if the journal needs to be aborted or 0 on success
 */
static int journal_submit_commit_record(jrnl_comp_journal_t *journal,
					jrnl_comp_transaction_t *commit_transaction,
					struct buffer_head **cbh,
					__u32 crc32_sum)
{
	struct commit_header *tmp;
	struct buffer_head *bh;
	struct timespec64 now;
	blk_opf_t write_flags = REQ_OP_WRITE | JRNL_COMP_JBD2_JOURNAL_REQ_FLAGS;

	*cbh = NULL;

	if (is_journal_aborted(journal))
		return 0;

	bh = jrnl_comp_jbd2_journal_get_descriptor_buffer(commit_transaction,
						JRNL_COMP_JBD2_COMMIT_BLOCK);
	if (!bh)
		return 1;

	tmp = (struct commit_header *)bh->b_data;
	ktime_get_coarse_real_ts64(&now);
	tmp->h_commit_sec = cpu_to_be64(now.tv_sec);
	tmp->h_commit_nsec = cpu_to_be32(now.tv_nsec);

	if (jrnl_comp_jbd2_has_feature_checksum(journal)) {
		tmp->h_chksum_type 	= JRNL_COMP_JBD2_CRC32_CHKSUM;
		tmp->h_chksum_size 	= JRNL_COMP_JBD2_CRC32_CHKSUM_SIZE;
		tmp->h_chksum[0] 	= cpu_to_be32(crc32_sum);
	}
	jrnl_comp_jbd2_commit_block_csum_set(journal, bh);

	BUFFER_TRACE(bh, "submit commit block");
	lock_buffer(bh);
	clear_buffer_dirty(bh);
	set_buffer_uptodate(bh);
	bh->b_end_io = journal_end_buffer_io_sync;

	if (journal->j_flags & JRNL_COMP_JBD2_BARRIER &&
	    !jrnl_comp_jbd2_has_feature_async_commit(journal))
		/* Custom dispatch ordering is not a persistence contract for
		 * ordinary block devices (or recorded crash replay). The commit
		 * must not become durable before its descriptor/data blocks, even
		 * if power fails before the flush thread's later device flush.
		 * Keep standard JRNL_COMP_JBD2 preflush/FUA protection on that boundary.
		 */
		write_flags |= REQ_PREFLUSH | REQ_FUA;

	submit_bh(write_flags, bh);
	*cbh = bh;
	return 0;
}

/*
 * This function along with journal_submit_commit_record
 * allows to write the commit record asynchronously.
 */
static int journal_wait_on_commit_record(jrnl_comp_journal_t *journal,
					 struct buffer_head *bh)
{
	int ret = 0;

	clear_buffer_dirty(bh);
	wait_on_buffer(bh);

	if (unlikely(!buffer_uptodate(bh)))
		ret = -EIO;
	put_bh(bh);            /* One for getblk() */

	return ret;
}

/* Complete the I/O here; the flush phase still owns and releases the bh. */
static int journal_wait_on_commit_record_retained(jrnl_comp_journal_t *journal,
					 struct buffer_head *bh)
{
	wait_on_buffer(bh);

	return buffer_uptodate(bh) ? 0 : -EIO;
}

/* Send all the data buffers related to an inode */
int jrnl_comp_jbd2_submit_inode_data(jrnl_comp_journal_t *journal, struct jrnl_comp_jbd2_inode *jinode)
{
	unsigned long flags;

	if (!jinode)
		return 0;

	flags = READ_ONCE(jinode->i_flags);
	if (!(flags & JI_WRITE_DATA))
		return 0;

	trace_jrnl_comp_jbd2_submit_inode_data(jinode->i_vfs_inode);
	return journal->j_submit_inode_data_buffers(jinode);

}
EXPORT_SYMBOL(jrnl_comp_jbd2_submit_inode_data);

int jrnl_comp_jbd2_wait_inode_data(jrnl_comp_journal_t *journal, struct jrnl_comp_jbd2_inode *jinode)
{
	struct address_space *mapping;
	struct inode *inode;
	unsigned long flags;
	loff_t start_byte, end_byte;

	if (!jinode)
		return 0;

	flags = READ_ONCE(jinode->i_flags);
	if (!(flags & JI_WAIT_DATA))
		return 0;

	inode = jinode->i_vfs_inode;
	if (!inode)
		return 0;

	mapping = inode->i_mapping;
	if (!mapping)
		return 0;

	if (!jrnl_comp_jbd2_jinode_get_dirty_range(jinode, &start_byte, &end_byte))
		return 0;
	return filemap_fdatawait_range_keep_errors(
		mapping, start_byte, end_byte);
}
EXPORT_SYMBOL(jrnl_comp_jbd2_wait_inode_data);

/*
 * Submit all the data buffers of inode associated with the transaction to
 * disk.
 *
 * We are in a committing transaction. Therefore no new inode can be added to
 * our inode list. We use JI_COMMIT_RUNNING flag to protect inode we currently
 * operate on from being released while we write out pages.
 */
static int journal_submit_data_buffers(jrnl_comp_journal_t *journal,
		jrnl_comp_transaction_t *commit_transaction)
{
	struct jrnl_comp_jbd2_inode *jinode;
	int err, ret = 0;

	spin_lock(&journal->j_list_lock);
	list_for_each_entry(jinode, &commit_transaction->t_inode_list, i_list) {
		if (!(jinode->i_flags & JI_WRITE_DATA))
			continue;
		WRITE_ONCE(jinode->i_flags,
			   jinode->i_flags | JI_COMMIT_RUNNING);
		spin_unlock(&journal->j_list_lock);
		/* submit the inode data buffers. */
		trace_jrnl_comp_jbd2_submit_inode_data(jinode->i_vfs_inode);
		if (journal->j_submit_inode_data_buffers) {
			err = journal->j_submit_inode_data_buffers(jinode);
			if (!ret)
				ret = err;
		}
		spin_lock(&journal->j_list_lock);
		J_ASSERT(jinode->i_transaction == commit_transaction);
		WRITE_ONCE(jinode->i_flags,
			   jinode->i_flags & ~JI_COMMIT_RUNNING);
		smp_mb();
		wake_up_bit(&jinode->i_flags, __JI_COMMIT_RUNNING);
	}
	spin_unlock(&journal->j_list_lock);
	return ret;
}

int jrnl_comp_jbd2_journal_finish_inode_data_buffers(struct jrnl_comp_jbd2_inode *jinode)
{
	struct address_space *mapping = jinode->i_vfs_inode->i_mapping;
	loff_t start_byte, end_byte;

	if (!jrnl_comp_jbd2_jinode_get_dirty_range(jinode, &start_byte, &end_byte))
		return 0;

	return filemap_fdatawait_range_keep_errors(mapping,
						   start_byte, end_byte);
}

/*
 * Wait for data submitted for writeout, refile inodes to proper
 * transaction if needed.
 *
 */
static int journal_finish_inode_data_buffers(jrnl_comp_journal_t *journal,
		jrnl_comp_transaction_t *commit_transaction)
{
	struct jrnl_comp_jbd2_inode *jinode, *next_i;
	int err, ret = 0;

	/* For locking, see the comment in journal_submit_data_buffers() */
	spin_lock(&journal->j_list_lock);
	list_for_each_entry(jinode, &commit_transaction->t_inode_list, i_list) {
		if (!(jinode->i_flags & JI_WAIT_DATA))
			continue;
		WRITE_ONCE(jinode->i_flags, jinode->i_flags | JI_COMMIT_RUNNING);
		spin_unlock(&journal->j_list_lock);
		/* wait for the inode data buffers writeout. */
		if (journal->j_finish_inode_data_buffers) {
			err = journal->j_finish_inode_data_buffers(jinode);
			if (!ret)
				ret = err;
		}
		cond_resched();
		spin_lock(&journal->j_list_lock);
		WRITE_ONCE(jinode->i_flags, jinode->i_flags & ~JI_COMMIT_RUNNING);
		smp_mb();
		wake_up_bit(&jinode->i_flags, __JI_COMMIT_RUNNING);
	}

	/* Now refile inode to proper lists */
	list_for_each_entry_safe(jinode, next_i,
				 &commit_transaction->t_inode_list, i_list) {
		list_del(&jinode->i_list);
		if (jinode->i_next_transaction) {
			jinode->i_transaction = jinode->i_next_transaction;
			jinode->i_next_transaction = NULL;
			list_add(&jinode->i_list,
				&jinode->i_transaction->t_inode_list);
		} else {
			jinode->i_transaction = NULL;
			WRITE_ONCE(jinode->i_dirty_start_page, 0);
			WRITE_ONCE(jinode->i_dirty_end_page, 0);
		}
	}
	spin_unlock(&journal->j_list_lock);

	return ret;
}

static __u32 jrnl_comp_jbd2_checksum_data(__u32 crc32_sum, struct buffer_head *bh)
{
	char *addr;
	__u32 checksum;

	addr = kmap_local_folio(bh->b_folio, bh_offset(bh));
	checksum = crc32_be(crc32_sum, addr, bh->b_size);
	kunmap_local(addr);

	return checksum;
}

static void write_tag_block(jrnl_comp_journal_t *j, journal_block_tag_t *tag,
				   unsigned long long block)
{
	tag->t_blocknr = cpu_to_be32(block & (u32)~0);
	if (jrnl_comp_jbd2_has_feature_64bit(j))
		tag->t_blocknr_high = cpu_to_be32((block >> 31) >> 1);
}

static void jrnl_comp_jbd2_block_tag_csum_set(jrnl_comp_journal_t *j, journal_block_tag_t *tag,
				    struct buffer_head *bh, __u32 sequence)
{
	journal_block_tag3_t *tag3 = (journal_block_tag3_t *)tag;
	__u8 *addr;
	__u32 csum32;
	__be32 seq;

	if (!jrnl_comp_jbd2_journal_has_csum_v2or3(j))
		return;

	seq = cpu_to_be32(sequence);
	addr = kmap_local_folio(bh->b_folio, bh_offset(bh));
	csum32 = jrnl_comp_jbd2_chksum(j->j_csum_seed, (__u8 *)&seq, sizeof(seq));
	csum32 = jrnl_comp_jbd2_chksum(csum32, addr, bh->b_size);
	kunmap_local(addr);

	if (jrnl_comp_jbd2_has_feature_csum3(j))
		tag3->t_checksum = cpu_to_be32(csum32);
	else
		tag->t_checksum = cpu_to_be16(csum32);
}
/*
 * jrnl_comp_jbd2_journal_commit_transaction
 *
 * The primary function for committing a transaction to the log.  This
 * function is called by the journal thread to begin a complete commit.
 */
void jrnl_comp_jbd2_journal_commit_transaction(jrnl_comp_journal_t *journal)
{
	struct transaction_stats_s stats;
	jrnl_comp_transaction_t *commit_transaction;
	struct jrnl_comp_journal_head *jh;
	struct buffer_head *descriptor;
	struct buffer_head **wbuf = journal->j_wbuf;
	int bufs;
	int escape;
	int err;
	unsigned long long blocknr;
	ktime_t start_time;
	u64 commit_time;
	char *tagp = NULL;
	journal_block_tag_t *tag = NULL;
	int space_left = 0;
	int first_tag = 0;
	int tag_flag;
	int i;
	int tag_bytes = journal_tag_bytes(journal);
	struct buffer_head *cbh = NULL; /* For transactional checksums */
	__u32 crc32_sum = ~0;
	struct blk_plug plug;
	/* Tail of the journal */
	unsigned long first_block;
	jrnl_comp_tid_t first_tid;
	int csum_size = 0;
	LIST_HEAD(io_bufs);
	LIST_HEAD(log_bufs);
	int update_tail;

	if (jrnl_comp_jbd2_journal_has_csum_v2or3(journal))
		csum_size = sizeof(struct jrnl_comp_jbd2_journal_block_tail);

	/*
	 * First job: lock down the current transaction and wait for
	 * all outstanding updates to complete.
	 */

	/* Do we need to erase the effects of a prior jrnl_comp_jbd2_journal_flush? */
	if (journal->j_flags & JRNL_COMP_JBD2_FLUSHED) {
		jrnl_comp_jbd2_debug(3, "super block updated\n");
		mutex_lock_io(&journal->j_checkpoint_mutex);
		/*
		 * We hold j_checkpoint_mutex so tail cannot change under us.
		 * We don't need any special data guarantees for writing sb
		 * since journal is empty and it is ok for write to be
		 * flushed only with transaction commit.
		 */
		jrnl_comp_jbd2_journal_update_sb_log_tail(journal,
						journal->j_tail_sequence,
						journal->j_tail, 0);
		mutex_unlock(&journal->j_checkpoint_mutex);
	} else {
		jrnl_comp_jbd2_debug(3, "superblock not updated\n");
	}

	J_ASSERT(journal->j_running_transaction != NULL);
	J_ASSERT(journal->j_committing_transaction == NULL);

	write_lock(&journal->j_state_lock);
	journal->j_flags |= JRNL_COMP_JBD2_FULL_COMMIT_ONGOING;
	while (journal->j_flags & JRNL_COMP_JBD2_FAST_COMMIT_ONGOING) {
		DEFINE_WAIT(wait);

		prepare_to_wait(&journal->j_fc_wait, &wait,
				TASK_UNINTERRUPTIBLE);
		write_unlock(&journal->j_state_lock);
		schedule();
		write_lock(&journal->j_state_lock);
		finish_wait(&journal->j_fc_wait, &wait);
		/*
		 * TODO: by blocking fast commits here, we are increasing
		 * fsync() latency slightly. Strictly speaking, we don't need
		 * to block fast commits until the transaction enters T_FLUSH
		 * state. So an optimization is possible where we block new fast
		 * commits here and wait for existing ones to complete
		 * just before we enter T_FLUSH. That way, the existing fast
		 * commits and this full commit can proceed parallely.
		 */
	}
	write_unlock(&journal->j_state_lock);

	commit_transaction = journal->j_running_transaction;

	trace_jrnl_comp_jbd2_start_commit(journal, commit_transaction);
	jrnl_comp_jbd2_debug(1, "JRNL_COMP_JBD2: starting commit of transaction %d\n",
			commit_transaction->t_tid);

	write_lock(&journal->j_state_lock);
	journal->j_fc_off = 0;
	J_ASSERT(commit_transaction->t_state == T_RUNNING);
	commit_transaction->t_state = T_LOCKED;

	trace_jrnl_comp_jbd2_commit_locking(journal, commit_transaction);
	stats.run.rs_wait = commit_transaction->t_max_wait;
	stats.run.rs_request_delay = 0;
	stats.run.rs_locked = jiffies;
	if (commit_transaction->t_requested)
		stats.run.rs_request_delay =
			jrnl_comp_jbd2_time_diff(commit_transaction->t_requested,
				       stats.run.rs_locked);
	stats.run.rs_running = jrnl_comp_jbd2_time_diff(commit_transaction->t_start,
					      stats.run.rs_locked);

	// waits for any t_updates to finish
	jrnl_comp_jbd2_journal_wait_updates(journal);

	commit_transaction->t_state = T_SWITCH;

	J_ASSERT (atomic_read(&commit_transaction->t_outstanding_credits) <=
			journal->j_max_transaction_buffers);

	/*
	 * First thing we are allowed to do is to discard any remaining
	 * BJ_Reserved buffers.  Note, it is _not_ permissible to assume
	 * that there are no such buffers: if a large filesystem
	 * operation like a truncate needs to split itself over multiple
	 * transactions, then it may try to do a jrnl_comp_jbd2_journal_restart() while
	 * there are still BJ_Reserved buffers outstanding.  These must
	 * be released cleanly from the current transaction.
	 *
	 * In this case, the filesystem must still reserve write access
	 * again before modifying the buffer in the new transaction, but
	 * we do not require it to remember exactly which old buffers it
	 * has reserved.  This is consistent with the existing behaviour
	 * that multiple jrnl_comp_jbd2_journal_get_write_access() calls to the same
	 * buffer are perfectly permissible.
	 * We use journal->j_state_lock here to serialize processing of
	 * t_reserved_list with eviction of buffers from journal_unmap_buffer().
	 */
	while (commit_transaction->t_reserved_list) {
		jh = commit_transaction->t_reserved_list;
		JBUFFER_TRACE(jh, "reserved, unused: refile");
		/*
		 * A jrnl_comp_jbd2_journal_get_undo_access()+jrnl_comp_jbd2_journal_release_buffer() may
		 * leave undo-committed data.
		 */
		if (jh->b_committed_data) {
			struct buffer_head *bh = jrnl_comp_jh2bh(jh);

			spin_lock(&jh->b_state_lock);
			jrnl_comp_jbd2_free(jh->b_committed_data, bh->b_size);
			jh->b_committed_data = NULL;
			spin_unlock(&jh->b_state_lock);
		}
		jrnl_comp_jbd2_journal_refile_buffer(journal, jh);
	}

	write_unlock(&journal->j_state_lock);
	/*
	 * Now try to drop any written-back buffers from the journal's
	 * checkpoint lists.  We do this *before* commit because it potentially
	 * frees some memory
	 */
	spin_lock(&journal->j_list_lock);
	__jrnl_comp_jbd2_journal_clean_checkpoint_list(journal, JRNL_COMP_JBD2_SHRINK_BUSY_STOP);
	spin_unlock(&journal->j_list_lock);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 1\n");

	/*
	 * Clear revoked flag to reflect there is no revoked buffers
	 * in the next transaction which is going to be started.
	 */
	jrnl_comp_jbd2_clear_buffer_revoked_flags(journal);

	/*
	 * Switch to a new revoke table.
	 */
	jrnl_comp_jbd2_journal_switch_revoke_table(journal);

	write_lock(&journal->j_state_lock);
	/*
	 * Reserved credits cannot be claimed anymore, free them
	 */
	atomic_sub(atomic_read(&journal->j_reserved_credits),
		   &commit_transaction->t_outstanding_credits);

	trace_jrnl_comp_jbd2_commit_flushing(journal, commit_transaction);
	stats.run.rs_flushing = jiffies;
	stats.run.rs_locked = jrnl_comp_jbd2_time_diff(stats.run.rs_locked,
					     stats.run.rs_flushing);

	jrnl_comp_closure_commit_stats(commit_transaction);
	commit_transaction->t_state = T_FLUSH;
	journal->j_committing_transaction = commit_transaction;
	journal->j_running_transaction = NULL;
	start_time = ktime_get();
	/* Fsync records written while it ran are the start of its log. */
	commit_transaction->t_log_start = commit_transaction->t_closure_logged ?
		commit_transaction->t_closure_log_start : journal->j_head;
	wake_up_all(&journal->j_wait_transaction_locked);
	write_unlock(&journal->j_state_lock);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 2a\n");

	/*
	 * Now start flushing things to disk, in the order they appear
	 * on the transaction lists.  Data blocks go first.
	 */
	err = journal_submit_data_buffers(journal, commit_transaction);
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	blk_start_plug(&plug);
	jrnl_comp_jbd2_journal_write_revoke_records(commit_transaction, &log_bufs);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 2b\n");

	/*
	 * Way to go: we have now written out all of the data for a
	 * transaction!  Now comes the tricky part: we need to write out
	 * metadata.  Loop over the transaction's entire buffer list:
	 */
	write_lock(&journal->j_state_lock);
	commit_transaction->t_state = T_COMMIT;
	write_unlock(&journal->j_state_lock);

	trace_jrnl_comp_jbd2_commit_logging(journal, commit_transaction);
	stats.run.rs_logging = jiffies;
	stats.run.rs_flushing = jrnl_comp_jbd2_time_diff(stats.run.rs_flushing,
					       stats.run.rs_logging);
	stats.run.rs_blocks = commit_transaction->t_nr_buffers;
	stats.run.rs_blocks_logged = 0;

	J_ASSERT(commit_transaction->t_nr_buffers <=
		 atomic_read(&commit_transaction->t_outstanding_credits));

	bufs = 0;
	descriptor = NULL;
	while (commit_transaction->t_buffers) {

		/* Find the next buffer to be journaled... */

		jh = commit_transaction->t_buffers;

		/* If we're in abort mode, we just un-journal the buffer and
		   release it. */

		if (is_journal_aborted(journal)) {
			clear_buffer_jbddirty(jrnl_comp_jh2bh(jh));
			JBUFFER_TRACE(jh, "journal is aborting: refile");
			jrnl_comp_jbd2_buffer_abort_trigger(jh,
						  jh->b_frozen_data ?
						  jh->b_frozen_triggers :
						  jh->b_triggers);
			jrnl_comp_jbd2_journal_refile_buffer(journal, jh);
			/* If that was the last one, we need to clean up
			 * any descriptor buffers which may have been
			 * already allocated, even if we are now
			 * aborting. */
			if (!commit_transaction->t_buffers)
				goto start_journal_io;
			continue;
		}

		/* Make sure we have a descriptor block in which to
		   record the metadata buffer. */

		if (!descriptor) {
			J_ASSERT (bufs == 0);

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: get descriptor\n");

			descriptor = jrnl_comp_jbd2_journal_get_descriptor_buffer(
							commit_transaction,
							JRNL_COMP_JBD2_DESCRIPTOR_BLOCK);
			if (!descriptor) {
				jrnl_comp_jbd2_journal_abort(journal, -EIO);
				continue;
			}

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: got buffer %llu (%p)\n",
				(unsigned long long)descriptor->b_blocknr,
				descriptor->b_data);
			tagp = &descriptor->b_data[sizeof(journal_header_t)];
			space_left = descriptor->b_size -
						sizeof(journal_header_t);
			first_tag = 1;
			set_buffer_jwrite(descriptor);
			set_buffer_dirty(descriptor);
			wbuf[bufs++] = descriptor;

			/* Record it so that we can wait for IO
                           completion later */
			BUFFER_TRACE(descriptor, "ph3: file as descriptor");
			jrnl_comp_jbd2_file_log_bh(&log_bufs, descriptor);
		}

		/* Where is the buffer to be written? */

		err = jrnl_comp_jbd2_journal_next_log_block(journal, &blocknr);
		/* If the block mapping failed, just abandon the buffer
		   and repeat this loop: we'll fall into the
		   refile-on-abort condition above. */
		if (err) {
			jrnl_comp_jbd2_journal_abort(journal, err);
			continue;
		}

		/*
		 * start_this_handle() uses t_outstanding_credits to determine
		 * the free space in the log.
		 */
		atomic_dec(&commit_transaction->t_outstanding_credits);

		/* Bump b_count to prevent truncate from stumbling over
                   the shadowed buffer!  @@@ This can go if we ever get
                   rid of the shadow pairing of buffers. */
		atomic_inc(&jrnl_comp_jh2bh(jh)->b_count);

		/*
		 * Make a temporary IO buffer with which to write it out
		 * (this will requeue the metadata buffer to BJ_Shadow).
		 */
		set_bit(BH_JWrite, &jrnl_comp_jh2bh(jh)->b_state);
		JBUFFER_TRACE(jh, "ph3: write metadata");
		escape = jrnl_comp_jbd2_journal_write_metadata_buffer(commit_transaction,
						jh, &wbuf[bufs], blocknr);
		jrnl_comp_jbd2_file_log_bh(&io_bufs, wbuf[bufs]);

		/* Record the new block's tag in the current descriptor
                   buffer */

		tag_flag = 0;
		if (escape)
			tag_flag |= JRNL_COMP_JBD2_FLAG_ESCAPE;
		if (!first_tag)
			tag_flag |= JRNL_COMP_JBD2_FLAG_SAME_UUID;

		tag = (journal_block_tag_t *) tagp;
		write_tag_block(journal, tag, jrnl_comp_jh2bh(jh)->b_blocknr);
		tag->t_flags = cpu_to_be16(tag_flag);
		jrnl_comp_jbd2_block_tag_csum_set(journal, tag, wbuf[bufs],
					commit_transaction->t_tid);
		tagp += tag_bytes;
		space_left -= tag_bytes;
		bufs++;

		if (first_tag) {
			memcpy (tagp, journal->j_uuid, 16);
			tagp += 16;
			space_left -= 16;
			first_tag = 0;
		}

		/* If there's no more to do, or if the descriptor is full,
		   let the IO rip! */

		if (bufs == journal->j_wbufsize ||
		    commit_transaction->t_buffers == NULL ||
		    space_left < tag_bytes + 16 + csum_size) {

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: Submit %d IOs\n", bufs);

			/* Write an end-of-descriptor marker before
                           submitting the IOs.  "tag" still points to
                           the last tag we set up. */

			tag->t_flags |= cpu_to_be16(JRNL_COMP_JBD2_FLAG_LAST_TAG);
start_journal_io:
			if (descriptor)
				jrnl_comp_jbd2_descriptor_block_csum_set(journal,
							descriptor);

			for (i = 0; i < bufs; i++) {
				struct buffer_head *bh = wbuf[i];

				/*
				 * Compute checksum.
				 */
				if (jrnl_comp_jbd2_has_feature_checksum(journal)) {
					crc32_sum =
					    jrnl_comp_jbd2_checksum_data(crc32_sum, bh);
				}

				lock_buffer(bh);
				clear_buffer_dirty(bh);
				set_buffer_uptodate(bh);
				bh->b_end_io = journal_end_buffer_io_sync;
				/* UFS */
				if (commit_transaction->t_buffers != NULL) {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				} else if (i == bufs - 1 && commit_transaction->t_buffers == NULL) {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				} else {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				}
				// submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
			}
			cond_resched();

			/* Force a new descriptor to be generated next
                           time round the loop. */
			descriptor = NULL;
			bufs = 0;
		}
	}

	err = journal_finish_inode_data_buffers(journal, commit_transaction);
	if (err) {
		printk(KERN_WARNING
			"JRNL_COMP_JBD2: Detected IO errors %d while flushing file data on %s\n",
			err, journal->j_devname);
		err = 0;
	}

	/*
	 * Get current oldest transaction in the log before we issue flush
	 * to the filesystem device. After the flush we can be sure that
	 * blocks of all older transactions are checkpointed to persistent
	 * storage and we will be safe to update journal start in the
	 * superblock with the numbers we get here.
	 */
	update_tail =
		jrnl_comp_jbd2_journal_get_log_tail(journal, &first_tid, &first_block);

	write_lock(&journal->j_state_lock);
	if (update_tail) {
		long freed = first_block - journal->j_tail;

		if (first_block < journal->j_tail)
			freed += journal->j_last - journal->j_first;
		/* Update tail only if we free significant amount of space */
		if (freed < journal->j_max_transaction_buffers)
			update_tail = 0;
	}
	J_ASSERT(commit_transaction->t_state == T_COMMIT);
	commit_transaction->t_state = T_COMMIT_DFLUSH;
	write_unlock(&journal->j_state_lock);

	/*
	 * If the journal is not located on the file system device,
	 * then we must flush the file system device before we issue
	 * the commit record and update the journal tail sequence.
	 */
	if ((commit_transaction->t_need_data_flush || update_tail) &&
	    (journal->j_fs_dev != journal->j_dev) &&
	    (journal->j_flags & JRNL_COMP_JBD2_BARRIER))
		blkdev_issue_flush(journal->j_fs_dev);

	/* Done it all: now write the commit record asynchronously. */
	if (jrnl_comp_jbd2_has_feature_async_commit(journal)) {
		err = journal_submit_commit_record(journal, commit_transaction,
						 &cbh, crc32_sum);
		if (err)
			jrnl_comp_jbd2_journal_abort(journal, err);
	}

	blk_finish_plug(&plug);

	/* Lo and behold: we have just managed to send a transaction to
           the log.  Before we can commit it, wait for the IO so far to
           complete.  Control buffers being written are on the
           transaction's t_log_list queue, and metadata buffers are on
           the io_bufs list.

	   Wait for the buffers in reverse order.  That way we are
	   less likely to be woken up until all IOs have completed, and
	   so we incur less scheduling load.
	*/

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 3\n");

	while (!list_empty(&io_bufs)) {
		struct buffer_head *bh = list_entry(io_bufs.prev,
						    struct buffer_head,
						    b_assoc_buffers);

		wait_on_buffer(bh);
		cond_resched();

		if (unlikely(!buffer_uptodate(bh)))
			err = -EIO;
		jrnl_comp_jbd2_unfile_log_bh(bh);
		stats.run.rs_blocks_logged++;

		/*
		 * The list contains temporary buffer heads created by
		 * jrnl_comp_jbd2_journal_write_metadata_buffer().
		 */
		BUFFER_TRACE(bh, "dumping temporary bh");
		__brelse(bh);
		J_ASSERT_BH(bh, atomic_read(&bh->b_count) == 0);
		J_ASSERT_BH(bh, !bh->b_private);
		free_buffer_head(bh);

		/* We also have to refile the corresponding shadowed buffer */
		jh = commit_transaction->t_shadow_list->b_tprev;
		bh = jrnl_comp_jh2bh(jh);
		clear_buffer_jwrite(bh);
		J_ASSERT_BH(bh, buffer_jbddirty(bh));
		J_ASSERT_BH(bh, !buffer_shadow(bh));

		/* The metadata is now released for reuse, but we need
                   to remember it against this transaction so that when
                   we finally commit, we can do any checkpointing
                   required. */
		JBUFFER_TRACE(jh, "file as BJ_Forget");
		jrnl_comp_jbd2_journal_file_buffer(jh, commit_transaction, BJ_Forget);
		JBUFFER_TRACE(jh, "brelse shadowed buffer");
		__brelse(bh);
	}

	J_ASSERT (commit_transaction->t_shadow_list == NULL);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 4\n");

	/* Here we wait for the revoke record and descriptor record buffers */
	while (!list_empty(&log_bufs)) {
		struct buffer_head *bh;

		bh = list_entry(log_bufs.prev, struct buffer_head, b_assoc_buffers);
		wait_on_buffer(bh);
		cond_resched();

		if (unlikely(!buffer_uptodate(bh)))
			err = -EIO;

		BUFFER_TRACE(bh, "ph5: control buffer writeout done: unfile");
		clear_buffer_jwrite(bh);
		jrnl_comp_jbd2_unfile_log_bh(bh);
		stats.run.rs_blocks_logged++;
		__brelse(bh);		/* One for getblk */
		/* AKPM: bforget here */
	}

	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 5\n");
	write_lock(&journal->j_state_lock);
	J_ASSERT(commit_transaction->t_state == T_COMMIT_DFLUSH);
	commit_transaction->t_state = T_COMMIT_JFLUSH;
	write_unlock(&journal->j_state_lock);

	if (!jrnl_comp_jbd2_has_feature_async_commit(journal)) {
		err = journal_submit_commit_record(journal, commit_transaction,
						&cbh, crc32_sum);
		if (err)
			jrnl_comp_jbd2_journal_abort(journal, err);
	}
	if (cbh)
		err = journal_wait_on_commit_record(journal, cbh);
	stats.run.rs_blocks_logged++;

	/* UFS */
	if (journal->j_flags & JRNL_COMP_JBD2_BARRIER)
		blkdev_issue_flush(journal->j_dev);

	if (jrnl_comp_jbd2_has_feature_async_commit(journal) &&
	    journal->j_flags & JRNL_COMP_JBD2_BARRIER) {
		blkdev_issue_flush(journal->j_dev);
	}

	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	WARN_ON_ONCE(
		atomic_read(&commit_transaction->t_outstanding_credits) < 0);

	/*
	 * Now disk caches for filesystem device are flushed so we are safe to
	 * erase checkpointed transactions from the log by updating journal
	 * superblock.
	 */
	if (update_tail)
		jrnl_comp_jbd2_update_log_tail(journal, first_tid, first_block);

	/* End of a transaction!  Finally, we can do checkpoint
           processing: any buffers committed as a result of this
           transaction can be removed from any checkpoint list it was on
           before. */

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 6\n");

	J_ASSERT(list_empty(&commit_transaction->t_inode_list));
	J_ASSERT(commit_transaction->t_buffers == NULL);
	J_ASSERT(commit_transaction->t_checkpoint_list == NULL);
	J_ASSERT(commit_transaction->t_shadow_list == NULL);

restart_loop:
	/*
	 * As there are other places (journal_unmap_buffer()) adding buffers
	 * to this list we have to be careful and hold the j_list_lock.
	 */
	spin_lock(&journal->j_list_lock);
	while (commit_transaction->t_forget) {
		jrnl_comp_transaction_t *cp_transaction;
		struct buffer_head *bh;
		int try_to_free = 0;
		bool drop_ref;

		jh = commit_transaction->t_forget;
		spin_unlock(&journal->j_list_lock);
		bh = jrnl_comp_jh2bh(jh);
		/*
		 * Get a reference so that bh cannot be freed before we are
		 * done with it.
		 */
		get_bh(bh);
		spin_lock(&jh->b_state_lock);
		J_ASSERT_JH(jh,	jh->b_transaction == commit_transaction);

		/*
		 * If there is undo-protected committed data against
		 * this buffer, then we can remove it now.  If it is a
		 * buffer needing such protection, the old frozen_data
		 * field now points to a committed version of the
		 * buffer, so rotate that field to the new committed
		 * data.
		 *
		 * Otherwise, we can just throw away the frozen data now.
		 *
		 * We also know that the frozen data has already fired
		 * its triggers if they exist, so we can clear that too.
		 */
		if (jh->b_committed_data) {
			jrnl_comp_jbd2_free(jh->b_committed_data, bh->b_size);
			jh->b_committed_data = NULL;
			if (jh->b_frozen_data) {
				jh->b_committed_data = jh->b_frozen_data;
				jh->b_frozen_data = NULL;
				jh->b_frozen_triggers = NULL;
			}
		} else if (jh->b_frozen_data) {
			jrnl_comp_jbd2_free(jh->b_frozen_data, bh->b_size);
			jh->b_frozen_data = NULL;
			jh->b_frozen_triggers = NULL;
		}

		spin_lock(&journal->j_list_lock);
		cp_transaction = jh->b_cp_transaction;
		if (cp_transaction) {
			JBUFFER_TRACE(jh, "remove from old cp transaction");
			cp_transaction->t_chp_stats.cs_dropped++;
			__jrnl_comp_jbd2_journal_remove_checkpoint(jh);
		}

		/* Only re-checkpoint the buffer_head if it is marked
		 * dirty.  If the buffer was added to the BJ_Forget list
		 * by jrnl_comp_jbd2_journal_forget, it may no longer be dirty and
		 * there's no point in keeping a checkpoint record for
		 * it. */

		/*
		 * A buffer which has been freed while still being journaled
		 * by a previous transaction, refile the buffer to BJ_Forget of
		 * the running transaction. If the just committed transaction
		 * contains "add to orphan" operation, we can completely
		 * invalidate the buffer now. We are rather through in that
		 * since the buffer may be still accessible when blocksize <
		 * pagesize and it is attached to the last partial page.
		 */
		if (buffer_freed(bh) && !jh->b_next_transaction) {
			struct address_space *mapping;

			clear_buffer_freed(bh);
			clear_buffer_jbddirty(bh);

			/*
			 * Block device buffers need to stay mapped all the
			 * time, so it is enough to clear buffer_jbddirty and
			 * buffer_freed bits. For the file mapping buffers (i.e.
			 * journalled data) we need to unmap buffer and clear
			 * more bits. We also need to be careful about the check
			 * because the data page mapping can get cleared under
			 * our hands. Note that if mapping == NULL, we don't
			 * need to make buffer unmapped because the page is
			 * already detached from the mapping and buffers cannot
			 * get reused.
			 */
			mapping = READ_ONCE(bh->b_folio->mapping);
			if (mapping && !sb_is_blkdev_sb(mapping->host->i_sb)) {
				clear_buffer_mapped(bh);
				clear_buffer_new(bh);
				clear_buffer_req(bh);
				bh->b_bdev = NULL;
			}
		}

		if (buffer_jbddirty(bh)) {
			JBUFFER_TRACE(jh, "add to new checkpointing trans");
			__jrnl_comp_jbd2_journal_insert_checkpoint(jh, commit_transaction);
			if (is_journal_aborted(journal))
				clear_buffer_jbddirty(bh);
		} else {
			J_ASSERT_BH(bh, !buffer_dirty(bh));
			/*
			 * The buffer on BJ_Forget list and not jbddirty means
			 * it has been freed by this transaction and hence it
			 * could not have been reallocated until this
			 * transaction has committed. *BUT* it could be
			 * reallocated once we have written all the data to
			 * disk and before we process the buffer on BJ_Forget
			 * list.
			 */
			if (!jh->b_next_transaction)
				try_to_free = 1;
		}
		JBUFFER_TRACE(jh, "refile or unfile buffer");
		drop_ref = __jrnl_comp_jbd2_journal_refile_buffer(jh);
		spin_unlock(&jh->b_state_lock);
		if (drop_ref)
			jrnl_comp_jbd2_journal_put_journal_head(jh);
		if (try_to_free)
			release_buffer_page(bh);	/* Drops bh reference */
		else
			__brelse(bh);
		cond_resched_lock(&journal->j_list_lock);
	}
	spin_unlock(&journal->j_list_lock);
	/*
	 * This is a bit sleazy.  We use j_list_lock to protect transition
	 * of a transaction into T_FINISHED state and calling
	 * __jrnl_comp_jbd2_journal_drop_transaction(). Otherwise we could race with
	 * other checkpointing code processing the transaction...
	 */
	write_lock(&journal->j_state_lock);
	spin_lock(&journal->j_list_lock);
	/*
	 * Now recheck if some buffers did not get attached to the transaction
	 * while the lock was dropped...
	 */
	if (commit_transaction->t_forget) {
		spin_unlock(&journal->j_list_lock);
		write_unlock(&journal->j_state_lock);
		goto restart_loop;
	}

	/* Add the transaction to the checkpoint list
	 * __journal_remove_checkpoint() can not destroy transaction
	 * under us because it is not marked as T_FINISHED yet */
	if (journal->j_checkpoint_transactions == NULL) {
		journal->j_checkpoint_transactions = commit_transaction;
		commit_transaction->t_cpnext = commit_transaction;
		commit_transaction->t_cpprev = commit_transaction;
	} else {
		commit_transaction->t_cpnext =
			journal->j_checkpoint_transactions;
		commit_transaction->t_cpprev =
			commit_transaction->t_cpnext->t_cpprev;
		commit_transaction->t_cpnext->t_cpprev =
			commit_transaction;
		commit_transaction->t_cpprev->t_cpnext =
				commit_transaction;
	}
	spin_unlock(&journal->j_list_lock);

	/* Done with this transaction! */

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 7\n");

	J_ASSERT(commit_transaction->t_state == T_COMMIT_JFLUSH);

	commit_transaction->t_start = jiffies;
	stats.run.rs_logging = jrnl_comp_jbd2_time_diff(stats.run.rs_logging,
					      commit_transaction->t_start);

	/*
	 * File the transaction statistics
	 */
	stats.ts_tid = commit_transaction->t_tid;
	stats.run.rs_handle_count =
		atomic_read(&commit_transaction->t_handle_count);
	trace_jrnl_comp_jbd2_run_stats(journal->j_fs_dev->bd_dev,
			     commit_transaction->t_tid, &stats.run);
	stats.ts_requested = (commit_transaction->t_requested) ? 1 : 0;

	commit_transaction->t_state = T_COMMIT_CALLBACK;
	J_ASSERT(commit_transaction == journal->j_committing_transaction);
	WRITE_ONCE(journal->j_commit_sequence, commit_transaction->t_tid);
	journal->j_committing_transaction = NULL;
	commit_time = ktime_to_ns(ktime_sub(ktime_get(), start_time));

	/*
	 * weight the commit time higher than the average time so we don't
	 * react too strongly to vast changes in the commit time
	 */
	if (likely(journal->j_average_commit_time))
		journal->j_average_commit_time = (commit_time +
				journal->j_average_commit_time*3) / 4;
	else
		journal->j_average_commit_time = commit_time;

	write_unlock(&journal->j_state_lock);

	if (journal->j_commit_callback)
		journal->j_commit_callback(journal, commit_transaction);
	if (journal->j_fc_cleanup_callback)
		journal->j_fc_cleanup_callback(journal, 1, commit_transaction->t_tid);

	trace_jrnl_comp_jbd2_end_commit(journal, commit_transaction);
	jrnl_comp_jbd2_debug(1, "JRNL_COMP_JBD2: commit %d complete, head %d\n",
		  journal->j_commit_sequence, journal->j_tail_sequence);

	write_lock(&journal->j_state_lock);
	journal->j_flags &= ~JRNL_COMP_JBD2_FULL_COMMIT_ONGOING;
	journal->j_flags &= ~JRNL_COMP_JBD2_FAST_COMMIT_ONGOING;
	spin_lock(&journal->j_list_lock);
	commit_transaction->t_state = T_FINISHED;
	/* Check if the transaction can be dropped now that we are finished */
	if (commit_transaction->t_checkpoint_list == NULL) {
		__jrnl_comp_jbd2_journal_drop_transaction(journal, commit_transaction);
		jrnl_comp_jbd2_journal_free_transaction(commit_transaction);
	}
	spin_unlock(&journal->j_list_lock);
	write_unlock(&journal->j_state_lock);
	wake_up(&journal->j_wait_done_commit);
	wake_up(&journal->j_fc_wait);

	/*
	 * Calculate overall stats
	 */
	spin_lock(&journal->j_history_lock);
	journal->j_stats.ts_tid++;
	journal->j_stats.ts_requested += stats.ts_requested;
	journal->j_stats.run.rs_wait += stats.run.rs_wait;
	journal->j_stats.run.rs_request_delay += stats.run.rs_request_delay;
	journal->j_stats.run.rs_running += stats.run.rs_running;
	journal->j_stats.run.rs_locked += stats.run.rs_locked;
	journal->j_stats.run.rs_flushing += stats.run.rs_flushing;
	journal->j_stats.run.rs_logging += stats.run.rs_logging;
	journal->j_stats.run.rs_handle_count += stats.run.rs_handle_count;
	journal->j_stats.run.rs_blocks += stats.run.rs_blocks;
	journal->j_stats.run.rs_blocks_logged += stats.run.rs_blocks_logged;
	spin_unlock(&journal->j_history_lock);
}

#ifdef DEBUG_PROC_OP
typedef struct {
	s64 op_intv[5];
} op_data;
extern op_data op_array[4000000];
extern atomic_t op_index;

typedef struct {
	s64 cc_intv[1];
} cc_data;

extern atomic_t cc_index;
extern cc_data cc_array[4000000];
#endif


/*
 * jrnl_comp_jbd2_journal_barrier_commit_transaction
 *
 * This function is a variant of jrnl_comp_jbd2_journal_commit_transaction.
 * It just dispatches a journal desciprtor block, log blocks, and
 * a journal commit block without waiting any interrupt completions
 * and calling a storage flush. It does not reserve a checkpoint.
 * All things that excluded from here are processed by
 * jrnl_comp_jbd2_journal_barrier_flush_transaction.
 *
 * TODO:
 * - Fix code associated with a stats
 *
 *
 * - 2022. 8. 23. Joontaek Oh.
 */
/* No optional delay when draining; a deadline is never renewed on retry. */
static bool jrnl_comp_cjfs_coalesce(jrnl_comp_journal_t *j, jrnl_comp_transaction_t *t, u64 *deadline)
{
	u64 now = ktime_get_ns();

	if (!t->t_jrnl_comp_cjfs_window_us || READ_ONCE(j->j_jrnl_comp_cjfs_reconfiguring) ||
	    is_journal_aborted(j))
		return false;
	if (!*deadline)
		*deadline = now + (u64)t->t_jrnl_comp_cjfs_window_us * NSEC_PER_USEC;
	if (now >= *deadline) {
		trace_jrnl_comp_cjfs_event(j->j_fs_dev->bd_dev, t->t_tid,
			t->t_jrnl_comp_cjfs_generation, "coalesce_cap", 1);
		return false;
	}
	return true;
}

/*
 * With pipeline_commit the previous transaction may still be in flight when
 * the next commit starts, and a conflict with it clears only when it becomes
 * durable. Wait for that while the transaction is still running, as the
 * serial path effectively does, so that new handles keep joining instead of
 * blocking on a locked transaction. Termination: only transactions older than
 * @t can be in flight while @t runs, and each becomes durable in bounded time.
 */
static bool jrnl_comp_pipeline_may_wait(jrnl_comp_journal_t *j, bool pipelined)
{
	return pipelined && !READ_ONCE(j->j_jrnl_comp_cjfs_reconfiguring) &&
	       !is_journal_aborted(j);
}

static void jrnl_comp_pipeline_conflict_wait(jrnl_comp_journal_t *j, jrnl_comp_transaction_t *t)
{
	u64 begin = ktime_get_ns();

	wait_event(j->j_wait_done_flush,
		!atomic_read(&t->t_conflict_count) ||
		READ_ONCE(j->j_jrnl_comp_cjfs_reconfiguring) || is_journal_aborted(j));
	trace_jrnl_comp_cjfs_event(j->j_fs_dev->bd_dev, t->t_tid,
		t->t_jrnl_comp_cjfs_generation, "pipeline_conflict_wait_ns",
		ktime_get_ns() - begin);
}

static void jrnl_comp_cjfs_coalesce_wait(jrnl_comp_journal_t *j, jrnl_comp_transaction_t *t, u64 deadline)
{
	s64 left = deadline - ktime_get_ns();

	trace_jrnl_comp_cjfs_event(j->j_fs_dev->bd_dev, t->t_tid,
		t->t_jrnl_comp_cjfs_generation, "coalesce_open", 1);
	if (left > 0)
		wait_event_hrtimeout(j->j_wait_done_flush,
			!atomic_read(&t->t_conflict_count) ||
			READ_ONCE(j->j_jrnl_comp_cjfs_reconfiguring) || is_journal_aborted(j),
			ns_to_ktime(left));
}

void jrnl_comp_jbd2_journal_barrier_commit_transaction(jrnl_comp_journal_t *journal)
{
	jrnl_comp_transaction_t *commit_transaction;
	struct jrnl_comp_journal_head *jh;
	struct buffer_head *descriptor;
	struct buffer_head **wbuf = journal->j_wbuf;
	int bufs;
	int flags;
	int err;
	unsigned long long blocknr;
	char *tagp = NULL;
	journal_block_tag_t *tag = NULL;
	int space_left = 0;
	int first_tag = 0;
	int tag_flag;
	int i;
	int tag_bytes = journal_tag_bytes(journal);
	struct blk_plug plug;
	/* Tail of the journal */
	int csum_size = 0;
	/* UFS */
	LIST_HEAD(t_io_bufs);
	LIST_HEAD(t_log_bufs);
	/* JRNL_COMP_CJFS */
	int ver_tid;
	u64 coalesce_deadline = 0;
	bool pipelined = READ_ONCE(pipeline_commit);
	bool reopen;
	unsigned int inflight = 0;
	struct buffer_head *onecommit = NULL;
	bool had_ordered, reopened = false;
	jrnl_comp_tid_t handed_tid;
	u64 handed_gen;
	int inline_mode = READ_ONCE(jrnl_comp_jbd2_flush_inline);
	bool lone;
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	struct jrnl_comp_jbd2_interval_ctx diag_ctx;
	bool diag_enabled = trace_jrnl_comp_jbd2_interval_enabled();
#endif
	ktime_t start, dispatch_start;
#ifdef DEBUG_PROC_OP
	ktime_t c_wait_start;
	int seq;
#endif

	if (jrnl_comp_jbd2_journal_has_csum_v2or3(journal))
		csum_size = sizeof(struct jrnl_comp_jbd2_journal_block_tail);

	// commit_transaction->t_commit_start_time = ktime_get();

	/*
	 * First job: lock down the current transaction and wait for
	 * all outstanding updates to complete.
	 */

	/* Do we need to erase the effects of a prior jrnl_comp_jbd2_journal_flush? */
	if (journal->j_flags & JRNL_COMP_JBD2_FLUSHED) {
		/* This superblock write relies on the commit's preflush. */
		reopened = true;
		jrnl_comp_jbd2_debug(3, "super block updated\n");
		mutex_lock_io(&journal->j_checkpoint_mutex);
		/*
		 * We hold j_checkpoint_mutex so tail cannot change under us.
		 * We don't need any special data guarantees for writing sb
		 * since journal is empty and it is ok for write to be
		 * flushed only with transaction commit.
		 */
		jrnl_comp_jbd2_journal_update_sb_log_tail(journal,
						journal->j_tail_sequence,
						journal->j_tail,
						REQ_SYNC);
		mutex_unlock(&journal->j_checkpoint_mutex);
	} else {
		jrnl_comp_jbd2_debug(3, "superblock not updated\n");
	}

	J_ASSERT(journal->j_running_transaction != NULL);
	J_ASSERT(journal->j_committing_transaction == NULL);

	write_lock(&journal->j_state_lock);
	journal->j_flags |= JRNL_COMP_JBD2_FULL_COMMIT_ONGOING;
	while (journal->j_flags & JRNL_COMP_JBD2_FAST_COMMIT_ONGOING) {
		DEFINE_WAIT(wait);

		prepare_to_wait(&journal->j_fc_wait, &wait,
				TASK_UNINTERRUPTIBLE);
		write_unlock(&journal->j_state_lock);
		schedule();
		write_lock(&journal->j_state_lock);
		finish_wait(&journal->j_fc_wait, &wait);
		/*
		 * TODO: by blocking fast commits here, we are increasing
		 * fsync() latency slightly. Strictly speaking, we don't need
		 * to block fast commits until the transaction enters T_FLUSH
		 * state. So an optimization is possible where we block new fast
		 * commits here and wait for existing ones to complete
		 * just before we enter T_FLUSH. That way, the existing fast
		 * commits and this full commit can proceed parallely.
		 */
	}
	write_unlock(&journal->j_state_lock);

	commit_transaction = journal->j_running_transaction;
	ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(commit_transaction);
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	if (diag_enabled) {
		diag_ctx = ji_journal(journal, commit_transaction->t_tid, 0);
		ji_emit(diag_ctx, JI_COMMIT, true, 0);
	}
#endif

	// commit_transaction->t_commit_start_time = ktime_get();
#ifdef DEBUG_PROC_OP
	c_wait_start = ktime_get();
#endif

op_coalescing:
	if (atomic_read(&commit_transaction->t_conflict_count) &&
	    jrnl_comp_cjfs_coalesce(journal, commit_transaction, &coalesce_deadline)) {
		ji_wait(journal, commit_transaction->t_tid, JI_COALESCE, 0,
			jrnl_comp_cjfs_coalesce_wait(journal, commit_transaction, coalesce_deadline));
		goto op_coalescing;
	}
	if (atomic_read(&commit_transaction->t_conflict_count) &&
	    jrnl_comp_pipeline_may_wait(journal, pipelined))
		ji_wait(journal, commit_transaction->t_tid, JI_COALESCE, 0,
			jrnl_comp_pipeline_conflict_wait(journal, commit_transaction));

	start = ktime_get();

	trace_jrnl_comp_jbd2_start_commit(journal, commit_transaction);
	jrnl_comp_jbd2_debug(1, "JRNL_COMP_JBD2: starting commit of transaction %d\n",
			commit_transaction->t_tid);

	write_lock(&journal->j_state_lock);
	journal->j_fc_off = 0;
	J_ASSERT(commit_transaction->t_state == T_RUNNING);
	commit_transaction->t_state = T_LOCKED;

	trace_jrnl_comp_jbd2_commit_locking(journal, commit_transaction);
	commit_transaction->stats.run.rs_wait = commit_transaction->t_max_wait;
	commit_transaction->stats.run.rs_request_delay = 0;
	commit_transaction->stats.run.rs_locked = jiffies;
	if (commit_transaction->t_requested)
		commit_transaction->stats.run.rs_request_delay =
			jrnl_comp_jbd2_time_diff(commit_transaction->t_requested,
				       commit_transaction->stats.run.rs_locked);
	commit_transaction->stats.run.rs_running = jrnl_comp_jbd2_time_diff(commit_transaction->t_start,
					      commit_transaction->stats.run.rs_locked);

	// waits for any t_updates to finish
	jrnl_comp_jbd2_journal_wait_updates(journal);

	commit_transaction->t_state = T_SWITCH;

	J_ASSERT (atomic_read(&commit_transaction->t_outstanding_credits) <=
			journal->j_max_transaction_buffers);

	/*
	 * If there are pages which are conflicted with previous
	 * committing transactions, it waits for that the committing
	 * transactions are flushed.
	 * - 2022. 8. 27. Joontaek Oh.
	 */
	if (atomic_read(&commit_transaction->t_conflict_count)) {
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, commit_transaction->t_tid,
			commit_transaction->t_jrnl_comp_cjfs_generation, "conflict", 1);
		reopen = jrnl_comp_cjfs_coalesce(journal, commit_transaction,
						 &coalesce_deadline);

		/* A handle that joined after the running-state wait conflicted. */
		if (reopen || jrnl_comp_pipeline_may_wait(journal, pipelined)) {
			commit_transaction->t_state = T_RUNNING;
			write_unlock(&journal->j_state_lock);
			wake_up_all(&journal->j_wait_transaction_locked);
			if (reopen)
				ji_wait(journal, commit_transaction->t_tid, JI_COALESCE, 0,
				jrnl_comp_cjfs_coalesce_wait(journal, commit_transaction, coalesce_deadline));
			goto op_coalescing;
		}
		write_unlock(&journal->j_state_lock);
		/* Conflicts must resolve even when optional coalescing is off. */
		{
			u64 begin = ktime_get_ns();
			wait_event(journal->j_wait_done_flush,
				!atomic_read(&commit_transaction->t_conflict_count));
			trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, commit_transaction->t_tid,
				commit_transaction->t_jrnl_comp_cjfs_generation,
				"conflict_wait_ns", ktime_get_ns() - begin);
		}
		write_lock(&journal->j_state_lock);
	}

#ifdef DEBUG_PROC_OP
	seq = atomic_add_return(1, &op_index);
	commit_transaction->seq = seq;
	op_array[seq - 1].op_intv[0] =
		commit_transaction->t_tid;
	op_array[seq - 1].op_intv[1] =
		atomic_read(&commit_transaction->t_pconflict_count);
	op_array[seq - 1].op_intv[2] =
		ktime_to_ns(ktime_sub(ktime_get(), c_wait_start));
	// seq = atomic_add_return(1, &cc_index);
	// cc_array[seq - 1].cc_intv[0] = atomic_read(&commit_transaction->t_pconflict_count);
#endif

	/*
	 * First thing we are allowed to do is to discard any remaining
	 * BJ_Reserved buffers.  Note, it is _not_ permissible to assume
	 * that there are no such buffers: if a large filesystem
	 * operation like a truncate needs to split itself over multiple
	 * transactions, then it may try to do a jrnl_comp_jbd2_journal_restart() while
	 * there are still BJ_Reserved buffers outstanding.  These must
	 * be released cleanly from the current transaction.
	 *
	 * In this case, the filesystem must still reserve write access
	 * again before modifying the buffer in the new transaction, but
	 * we do not require it to remember exactly which old buffers it
	 * has reserved.  This is consistent with the existing behaviour
	 * that multiple jrnl_comp_jbd2_journal_get_write_access() calls to the same
	 * buffer are perfectly permissible.
	 * We use journal->j_state_lock here to serialize processing of
	 * t_reserved_list with eviction of buffers from journal_unmap_buffer().
	 */
	while (commit_transaction->t_reserved_list) {
		jh = commit_transaction->t_reserved_list;
		JBUFFER_TRACE(jh, "reserved, unused: refile");
		/*
		 * A jrnl_comp_jbd2_journal_get_undo_access()+jrnl_comp_jbd2_journal_release_buffer() may
		 * leave undo-committed data.
		 */
		if (jh->b_jh_entry[ver_tid]->b_committed_data) {
			struct buffer_head *bh = jrnl_comp_jh2bh(jh);

			spin_lock(&jh->b_state_lock);
			jrnl_comp_jbd2_free(jh->b_jh_entry[ver_tid]->b_committed_data, bh->b_size);
			jh->b_jh_entry[ver_tid]->b_committed_data = NULL;
			spin_unlock(&jh->b_state_lock);
		}
		jrnl_comp_jbd2_journal_refile_buffer_entry(journal, jh, commit_transaction);
	}

	write_unlock(&journal->j_state_lock);
	/*
	 * Now try to drop any written-back buffers from the journal's
	 * checkpoint lists.  We do this *before* commit because it potentially
	 * frees some memory
	 */
	spin_lock(&journal->j_list_lock);
	__jrnl_comp_jbd2_journal_clean_checkpoint_list(journal, JRNL_COMP_JBD2_SHRINK_BUSY_STOP);
	spin_unlock(&journal->j_list_lock);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 1\n");

	/*
	 * Clear revoked flag to reflect there is no revoked buffers
	 * in the next transaction which is going to be started.
	 */
	jrnl_comp_jbd2_clear_buffer_revoked_flags(journal);

	/*
	 * Switch to a new revoke table.
	 */
	jrnl_comp_jbd2_journal_switch_revoke_table(journal);

	write_lock(&journal->j_state_lock);
	/*
	 * Reserved credits cannot be claimed anymore, free them
	 */
	atomic_sub(atomic_read(&journal->j_reserved_credits),
		   &commit_transaction->t_outstanding_credits);

	trace_jrnl_comp_jbd2_commit_flushing(journal, commit_transaction);
	commit_transaction->stats.run.rs_flushing = jiffies;
	commit_transaction->stats.run.rs_locked = jrnl_comp_jbd2_time_diff(commit_transaction->stats.
						run.rs_locked,
					     commit_transaction->stats.run.rs_flushing);

	jrnl_comp_closure_commit_stats(commit_transaction);
	commit_transaction->t_state = T_FLUSH;
	journal->j_committing_transaction = commit_transaction;
	journal->j_running_transaction = NULL;
	commit_transaction->t_commit_start_time = ktime_get();
	/* Fsync records written while it ran are the start of its log. */
	commit_transaction->t_log_start = commit_transaction->t_closure_logged ?
		commit_transaction->t_closure_log_start : journal->j_head;
	/*
	 * Admission waiters are exclusive. Wake all of them when the running
	 * transaction becomes available again: ordered-data submission below
	 * can wait for writeback whose reserved/new handle is sleeping here.
	 * Waking only one waiter can strand that writeback and deadlock commit.
	 */
	wake_up_all(&journal->j_wait_transaction_locked);
	write_unlock(&journal->j_state_lock);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 2a\n");

	/*
	 * Now start flushing things to disk, in the order they appear
	 * on the transaction lists.  Data blocks go first.
	 */
	had_ordered = !list_empty(&commit_transaction->t_inode_list);
	err = journal_submit_data_buffers(journal, commit_transaction);
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	blk_start_plug(&plug);
	jrnl_comp_jbd2_journal_write_revoke_records(commit_transaction, &t_log_bufs);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 2b\n");

	/*
	 * Way to go: we have now written out all of the data for a
	 * transaction!  Now comes the tricky part: we need to write out
	 * metadata.  Loop over the transaction's entire buffer list:
	 */
	write_lock(&journal->j_state_lock);
	commit_transaction->t_state = T_COMMIT;
	write_unlock(&journal->j_state_lock);

	trace_jrnl_comp_jbd2_commit_logging(journal, commit_transaction);
	commit_transaction->stats.run.rs_logging = jiffies;
	commit_transaction->stats.run.rs_flushing = jrnl_comp_jbd2_time_diff(commit_transaction->stats.
						run.rs_flushing,
					       commit_transaction->stats.run.rs_logging);
	commit_transaction->stats.run.rs_blocks = commit_transaction->t_nr_buffers;
	commit_transaction->stats.run.rs_blocks_logged = 0;

	J_ASSERT(commit_transaction->t_nr_buffers <=
		 atomic_read(&commit_transaction->t_outstanding_credits));

	err = 0;
	bufs = 0;
	descriptor = NULL;
	dispatch_start = ktime_get();
	/* Revoke blocks, if any, are already on t_log_bufs. */
	err = journal_pack_subblocks(commit_transaction, &t_io_bufs, &t_log_bufs,
			READ_ONCE(subblock_onecommit) && list_empty(&t_log_bufs) &&
			journal_subblock_onecommit_fits(commit_transaction) ? &onecommit : NULL);
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);
	while (commit_transaction->t_buffers) {

		/* Find the next buffer to be journaled... */

		jh = commit_transaction->t_buffers;

		/* If we're in abort mode, we just un-journal the buffer and
		   release it. */

		if (is_journal_aborted(journal)) {
			clear_buffer_jbddirty(jrnl_comp_jh2bh(jh));
			JBUFFER_TRACE(jh, "journal is aborting: refile");
			jrnl_comp_jbd2_buffer_abort_trigger(jh,
						  jh->b_jh_entry[ver_tid]->b_frozen_data ?
						  jh->b_jh_entry[ver_tid]->b_frozen_triggers :
						  jh->b_jh_entry[ver_tid]->b_triggers);
			jrnl_comp_jbd2_journal_unfile_buffer_entry(journal, jh, ver_tid);
			/* If that was the last one, we need to clean up
			 * any descriptor buffers which may have been
			 * already allocated, even if we are now
			 * aborting. */
			if (!commit_transaction->t_buffers)
				goto start_journal_io;
			continue;
		}

		/* Make sure we have a descriptor block in which to
		   record the metadata buffer. */

		if (!descriptor) {
			J_ASSERT (bufs == 0);

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: get descriptor\n");

			descriptor = jrnl_comp_jbd2_journal_get_descriptor_buffer(
							commit_transaction,
							JRNL_COMP_JBD2_DESCRIPTOR_BLOCK);
			if (!descriptor) {
				jrnl_comp_jbd2_journal_abort(journal, -EIO);
				continue;
			}

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: got buffer %llu (%p)\n",
				(unsigned long long)descriptor->b_blocknr,
				descriptor->b_data);
			tagp = &descriptor->b_data[sizeof(journal_header_t)];
			space_left = descriptor->b_size -
						sizeof(journal_header_t);
			first_tag = 1;
			set_buffer_jwrite(descriptor);
			set_buffer_dirty(descriptor);
			wbuf[bufs++] = descriptor;

			/* Record it so that we can wait for IO
			   completion later */
			BUFFER_TRACE(descriptor, "ph3: file as descriptor");
			jrnl_comp_jbd2_file_log_bh(&t_log_bufs, descriptor);
		}

		/* Where is the buffer to be written? */

		err = jrnl_comp_jbd2_journal_next_log_block(journal, &blocknr);
		/* If the block mapping failed, just abandon the buffer
		   and repeat this loop: we'll fall into the
		   refile-on-abort condition above. */
		if (err) {
			jrnl_comp_jbd2_journal_abort(journal, err);
			continue;
		}

		/*
		 * start_this_handle() uses t_outstanding_credits to determine
		 * the free space in the log.
		 */
		atomic_dec(&commit_transaction->t_outstanding_credits);

		/* Bump b_count to prevent truncate from stumbling over
		   the shadowed buffer!  @@@ This can go if we ever get
		   rid of the shadow pairing of buffers. */
		atomic_inc(&jrnl_comp_jh2bh(jh)->b_count);

		/*
		 * Make a temporary IO buffer with which to write it out
		 * (this will requeue the metadata buffer to BJ_Shadow).
		 */
		set_bit(BH_JWrite, &jrnl_comp_jh2bh(jh)->b_state);
		JBUFFER_TRACE(jh, "ph3: write metadata");
		// seq = atomic_add_return(1, &op_index);
		start = ktime_get();
		flags = jrnl_comp_jbd2_journal_write_metadata_buffer(commit_transaction,
						jh, &wbuf[bufs], blocknr);
		// op_array[seq - 1].op_intv[0] = ktime_to_ns(ktime_sub(ktime_get(),start));
		if (flags < 0) {
			jrnl_comp_jbd2_journal_abort(journal, flags);
			continue;
		}
		jrnl_comp_jbd2_file_log_bh(&t_io_bufs, wbuf[bufs]);

		/* Record the new block's tag in the current descriptor
		   buffer */

		tag_flag = 0;
		if (flags & 1)
			tag_flag |= JRNL_COMP_JBD2_FLAG_ESCAPE;
		if (!first_tag)
			tag_flag |= JRNL_COMP_JBD2_FLAG_SAME_UUID;

		tag = (journal_block_tag_t *) tagp;
		write_tag_block(journal, tag, jrnl_comp_jh2bh(jh)->b_blocknr);
		tag->t_flags = cpu_to_be16(tag_flag);
		jrnl_comp_jbd2_block_tag_csum_set(journal, tag, wbuf[bufs],
					commit_transaction->t_tid);
		tagp += tag_bytes;
		space_left -= tag_bytes;
		bufs++;

		if (first_tag) {
			memcpy (tagp, journal->j_uuid, 16);
			tagp += 16;
			space_left -= 16;
			first_tag = 0;
		}

		/* If there's no more to do, or if the descriptor is full,
		   let the IO rip! */

		if (bufs == journal->j_wbufsize ||
		    commit_transaction->t_buffers == NULL ||
		    space_left < tag_bytes + 16 + csum_size) {

			jrnl_comp_jbd2_debug(4, "JRNL_COMP_JBD2: Submit %d IOs\n", bufs);

			/* Write an end-of-descriptor marker before
			   submitting the IOs.  "tag" still points to
			   the last tag we set up. */

			tag->t_flags |= cpu_to_be16(JRNL_COMP_JBD2_FLAG_LAST_TAG);
start_journal_io:
			if (descriptor)
				jrnl_comp_jbd2_descriptor_block_csum_set(journal,
							descriptor);

			for (i = 0; i < bufs; i++) {
				struct buffer_head *bh = wbuf[i];
				/*
				 * Compute checksum.
				 */
				if (jrnl_comp_jbd2_has_feature_checksum(journal)) {
					commit_transaction->t_crc32_sum =
					  jrnl_comp_jbd2_checksum_data(
					  commit_transaction->t_crc32_sum, bh);
				}

				lock_buffer(bh);
				clear_buffer_dirty(bh);
				set_buffer_uptodate(bh);
				bh->b_end_io = journal_end_buffer_io_sync;
				// submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				/* UFS */
				if (commit_transaction->t_buffers != NULL) {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				} else if (i == bufs - 1
						&& commit_transaction->t_buffers == NULL) {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				} else {
					submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
				}
			}
			cond_resched();

			/* Force a new descriptor to be generated next
			   time round the loop. */
			descriptor = NULL;
			bufs = 0;
		}
	}

#ifdef DEBUG_PROC_OP
	// op_array[seq - 1].op_intv[1] = ktime_to_ns(ktime_sub(ktime_get(), dispatch_start));
#endif

	err = journal_finish_inode_data_buffers(journal, commit_transaction);
	if (err) {
		printk(KERN_WARNING
			"JRNL_COMP_JBD2: Detected IO errors while flushing file data "
		       "on %s\n", journal->j_devname);
		jrnl_comp_jbd2_journal_abort(journal, err);
		err = 0;
	}

	/*
	 * Get current oldest transaction in the log before we issue flush
	 * to the filesystem device. After the flush we can be sure that
	 * blocks of all older transactions are checkpointed to persistent
	 * storage and we will be safe to update journal start in the
	 * superblock with the numbers we get here.
	 */
	commit_transaction->t_update_tail =
		jrnl_comp_jbd2_journal_get_log_tail(journal,
					  &commit_transaction->t_first_tid,
					  &commit_transaction->t_first_block);

	write_lock(&journal->j_state_lock);
	if (commit_transaction->t_update_tail) {
		long freed = commit_transaction->t_first_block - journal->j_tail;

		if (commit_transaction->t_first_block < journal->j_tail)
			freed += journal->j_last - journal->j_first;
		/* Update tail only if we free significant amount of space */
		if (freed < journal->j_max_transaction_buffers)
			commit_transaction->t_update_tail = 0;
	}
	J_ASSERT(commit_transaction->t_state == T_COMMIT);
	commit_transaction->t_state = T_COMMIT_DFLUSH;
	/*
	 * Decide here, under the write lock, so that a data-barrier query
	 * (will_send_data_barrier) either already set t_need_data_flush or will
	 * see t_skip_preflush and flush for itself.
	 */
	commit_transaction->t_skip_preflush = onecommit && READ_ONCE(selective_flush) &&
		!commit_transaction->t_need_data_flush && !had_ordered && !reopened &&
		!commit_transaction->t_update_tail && journal->j_fs_dev == journal->j_dev;
	write_unlock(&journal->j_state_lock);

	/*
	 * If the journal is not located on the file system device,
	 * then we must flush the file system device before we issue
	 * the commit record
	 */
	if (commit_transaction->t_need_data_flush &&
	    (journal->j_fs_dev != journal->j_dev) &&
	    (journal->j_flags & JRNL_COMP_JBD2_BARRIER))
		blkdev_issue_flush(journal->j_fs_dev);

	/* Done it all: now write the commit record asynchronously. */
	if (jrnl_comp_jbd2_has_feature_async_commit(journal)) {
		err = journal_submit_commit_record(journal, commit_transaction,
					     &commit_transaction->t_cbh,
					     commit_transaction->t_crc32_sum);
		if (err)
			jrnl_comp_jbd2_journal_abort(journal, err);
	}

	blk_finish_plug(&plug);

	/*
	 * A self-committing container is the transaction's only log block and
	 * its commit record. Ordered data has completed above. Its packed
	 * shadows complete with it; hand them to the flush side unwaited, so a
	 * pipelined commit thread does not wait for the record here.
	 */
	if (onecommit && (commit_transaction->t_buffers || !list_empty(&t_log_bufs))) {
		/*
		 * Something else of this transaction reached the log, so the
		 * container cannot be its commit record: write it as an
		 * ordinary type-6 container and commit with a commit block.
		 */
		jrnl_comp_jbd2_sb_put32((unsigned char *)onecommit->b_data + 4, JRNL_COMP_JBD2_SB_TYPE);
		jrnl_comp_jbd2_file_log_bh(&t_log_bufs, onecommit);
		journal_submit_subblock(commit_transaction, onecommit);
		WRITE_ONCE(subblock_onecommit_demoted, READ_ONCE(subblock_onecommit_demoted) + 1);
		onecommit = NULL;
	}
	if (onecommit) {
		journal_submit_subblock_commit(journal, commit_transaction, onecommit);
		commit_transaction->t_cbh = onecommit;
		while (!list_empty(&t_io_bufs)) {
			struct buffer_head *bh = list_entry(t_io_bufs.prev,
							    struct buffer_head,
							    b_assoc_buffers);

			jrnl_comp_jbd2_unfile_log_bh(bh);
			jrnl_comp_jbd2_file_log_bh(&commit_transaction->t_io_bufs, bh);
		}
	}

	/*
	 * Here, we wait for the completion of dispatch. Because we don't have
	 * an order-preserving block layer yet, I commented this code out now.
	 * If the order-preserving block layer is implemented, We can
	 * uncomment this code.
	 * - 2022. 8. 26. Joontaek Oh.
	 */

	while (!list_empty(&t_io_bufs)) {
		struct buffer_head *bh = list_entry(t_io_bufs.prev,
						    struct buffer_head,
						    b_assoc_buffers);
		ji_wait(journal, commit_transaction->t_tid, JI_DISPATCH, bh,
			wait_on_buffer(bh));
		if (unlikely(!buffer_uptodate(bh)))
			jrnl_comp_jbd2_journal_abort(journal, -EIO);

		jrnl_comp_jbd2_unfile_log_bh(bh);
		jrnl_comp_jbd2_file_log_bh(&commit_transaction->t_io_bufs, bh);
	}

	while (!list_empty(&t_log_bufs)) {
		struct buffer_head *bh = list_entry(t_log_bufs.prev,
						    struct buffer_head,
						    b_assoc_buffers);
		ji_wait(journal, commit_transaction->t_tid, JI_DISPATCH, bh,
			wait_on_buffer(bh));
		if (unlikely(!buffer_uptodate(bh)))
			jrnl_comp_jbd2_journal_abort(journal, -EIO);
		jrnl_comp_jbd2_unfile_log_bh(bh);
		jrnl_comp_jbd2_file_log_bh(&commit_transaction->t_log_bufs, bh);
	}

	if (!onecommit && !jrnl_comp_jbd2_has_feature_async_commit(journal)) {
		err = journal_submit_commit_record(journal, commit_transaction,
					      &commit_transaction->t_cbh,
					      commit_transaction->t_crc32_sum);
		if (err)
			jrnl_comp_jbd2_journal_abort(journal, err);
	}

	/*
	 * With pipeline_commit the flush thread waits for the record instead,
	 * in TID order, before anything treats this transaction as durable.
	 */
	if (commit_transaction->t_cbh && !pipelined)
		err = journal_wait_on_commit_record_retained(journal,
				commit_transaction->t_cbh);
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);



	/* Done with this transaction! */
	write_lock(&journal->j_state_lock);
	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 7\n");

	commit_transaction->t_start = jiffies;
	commit_transaction->stats.run.rs_logging = jrnl_comp_jbd2_time_diff(commit_transaction->stats.
						run.rs_logging,
					      commit_transaction->t_start);

	/*
	 * File the transaction statistics
	 */
	commit_transaction->stats.ts_tid = commit_transaction->t_tid;
	commit_transaction->stats.run.rs_handle_count =
		atomic_read(&commit_transaction->t_handle_count);
	trace_jrnl_comp_jbd2_run_stats(journal->j_fs_dev->bd_dev,
			     commit_transaction->t_tid, &commit_transaction->stats.run);
	commit_transaction->stats.ts_requested = (commit_transaction->t_requested) ? 1 : 0;

	J_ASSERT(commit_transaction == journal->j_committing_transaction);
	// commit_time = ktime_to_ns(ktime_sub(ktime_get(), commit_transaction->start_time));

	/*
	 * weight the commit time higher than the average time so we don't
	 * react too strongly to vast changes in the commit time
	 */
	/* JRNL_COMP_CJFS
	if (likely(journal->j_average_commit_time))
		journal->j_average_commit_time = (commit_time +
				journal->j_average_commit_time*3) / 4;
	else
		journal->j_average_commit_time = commit_time;
	*/

	write_unlock(&journal->j_state_lock);


	trace_jrnl_comp_jbd2_end_commit(journal, commit_transaction);
	jrnl_comp_jbd2_debug(1, "JRNL_COMP_JBD2: commit %d complete, head %d\n",
		  journal->j_commit_sequence, journal->j_tail_sequence);
	write_lock(&journal->j_state_lock);
	/*
	 * Insert the committing transaction into the flush transaction list.
	 * The flush thead will get the committing transaction and flush it.
	 * - 2022. 8. 27. Joontaek Oh.
	 */
	spin_lock(&journal->j_list_lock);
	if (journal->j_flushing_transactions == NULL) {
		journal->j_flushing_transactions = commit_transaction;
		commit_transaction->t_flushnext = commit_transaction;
		commit_transaction->t_flushprev = commit_transaction;
	} else {
		commit_transaction->t_flushnext =
			journal->j_flushing_transactions;
		commit_transaction->t_flushprev =
			commit_transaction->t_flushnext->t_flushprev;
		commit_transaction->t_flushnext->t_flushprev =
			commit_transaction;
		commit_transaction->t_flushprev->t_flushnext =
				commit_transaction;
	}
	{
		jrnl_comp_transaction_t *t = journal->j_flushing_transactions;

		do {
			inflight++;
			t = t->t_flushnext;
		} while (t != journal->j_flushing_transactions);
	}
	spin_unlock(&journal->j_list_lock);

	/* Transactions handed off but not yet durable, including this one. */
	trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, commit_transaction->t_tid,
		commit_transaction->t_jrnl_comp_cjfs_generation,
		pipelined ? "handoff_pipelined" : "handoff_serial", inflight);
	trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, commit_transaction->t_tid,
		commit_transaction->t_jrnl_comp_cjfs_generation, "submitted_handles",
		atomic_read(&commit_transaction->t_handle_count));
	journal->j_commit_sequence = commit_transaction->t_tid;
	journal->j_committing_transaction = NULL;
	lone = inflight == 1 && !tid_gt(journal->j_commit_request, commit_transaction->t_tid);
	/* After the unlock the flush side may retire and free the transaction. */
	handed_tid = commit_transaction->t_tid;
	handed_gen = commit_transaction->t_jrnl_comp_cjfs_generation;
	write_unlock(&journal->j_state_lock);
	if (inline_mode >= 3 || (lone && inline_mode >= (pipelined ? 2 : 1))) {
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, handed_tid, handed_gen,
			"flush_inline", inflight);
		do
			jrnl_comp_jbd2_journal_barrier_flush_transaction(journal);
		while (inline_mode >= 3 && READ_ONCE(journal->j_flushing_transactions));
	} else {
		wake_up(&journal->j_wait_flush);
	}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	if (diag_enabled)
		ji_emit(diag_ctx, JI_COMMIT, false, 0);
#endif
}

/*
 * jrnl_comp_jbd2_journal_barrier_flush_transaction
 *
 * This function is another variant of
 * jrnl_comp_jbd2_journal_commit_transaction. It waits for completion
 * of transfer for the journal descriptor block, log blocks
 * and the journal commit block which are dispatched by
 * jrnl_comp_jbd2_journal_barrier_commit_transaction.
 * Finally, it calls a storage flush and reserves
 * a checkpoint.
 *
 * - 2022. 8. 23. Joontaek Oh.
 */
static void jrnl_comp_jbd2_finish_flushed_transaction(jrnl_comp_journal_t *journal)
{
	jrnl_comp_transaction_t *commit_transaction;
	struct jrnl_comp_journal_head *jh;
	int err = 0;
	bool free_transaction = false;
	int ver_tid;

	/*
	 * Bring the committing transaction which has been processed
	 * by a jrnl_comp_jbd2_journal_barrier_commit_transaction.
	 */
	spin_lock(&journal->j_list_lock);

	if (journal->j_flushing_transactions == NULL) {
		spin_unlock(&journal->j_list_lock);
		return;
	}

	commit_transaction = journal->j_flushing_transactions;
	ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(commit_transaction);

	// printk(KERN_INFO "[SWDBG] (%s) tid : %d flush_tid : %d, commit_emtpy : %d\n"
	//		,__func__, commit_transaction->t_tid, flush_tid, commit_empty);
	spin_unlock(&journal->j_list_lock);

	/* Lo and behold: we have just managed to send a transaction to
	   the log.  Before we can commit it, wait for the IO so far to
	   complete.  Control buffers being written are on the
	   transaction's t_log_list queue, and metadata buffers are on
	   the io_bufs list.

	   Wait for the buffers in reverse order.  That way we are
	   less likely to be woken up until all IOs have completed, and
	   so we incur less scheduling load.
	*/

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 3\n");

	while (!list_empty(&commit_transaction->t_io_bufs)) {
		struct buffer_head *bh =
				 list_entry(commit_transaction->t_io_bufs.prev,
					    struct buffer_head,
					    b_assoc_buffers);

		wait_on_buffer(bh);
		cond_resched();

		if (unlikely(!buffer_uptodate(bh)))
			err = -EIO;
		jrnl_comp_jbd2_unfile_log_bh(bh);
		commit_transaction->stats.run.rs_blocks_logged++;

		/*
		 * The list contains temporary buffer heads created by
		 * jrnl_comp_jbd2_journal_write_metadata_buffer().
		 */
		BUFFER_TRACE(bh, "dumping temporary bh");
		__brelse(bh);
		J_ASSERT_BH(bh, atomic_read(&bh->b_count) == 0);
		J_ASSERT_BH(bh, !bh->b_private);
		free_buffer_head(bh);

		/* We also have to refile the corresponding shadowed buffer */
		jh = commit_transaction->t_shadow_list->b_jh_entry[ver_tid]->b_tprev;
		bh = jrnl_comp_jh2bh(jh);
		clear_buffer_jwrite(bh);
		// J_ASSERT_BH(bh, buffer_jbddirty(bh));
		// J_ASSERT_BH(bh, !buffer_shadow(bh));

		/* The metadata is now released for reuse, but we need
		   to remember it against this transaction so that when
		   we finally commit, we can do any checkpointing
		   required. */
		JBUFFER_TRACE(jh, "file as BJ_Forget");
		jrnl_comp_jbd2_journal_file_buffer(jh, commit_transaction, BJ_Forget);
		JBUFFER_TRACE(jh, "brelse shadowed buffer");
		__brelse(bh);
	}

	J_ASSERT (commit_transaction->t_shadow_list == NULL);
	/* Packed sources were counted above but only their containers were logged. */
	commit_transaction->stats.run.rs_blocks_logged -= commit_transaction->t_subblock_packed;

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 4\n");

	/* Here we wait for the revoke record and descriptor record buffers */
	while (!list_empty(&commit_transaction->t_log_bufs)) {
		struct buffer_head *bh;

		bh = list_entry(commit_transaction->t_log_bufs.prev,
				struct buffer_head, b_assoc_buffers);
		wait_on_buffer(bh);
		cond_resched();

		if (unlikely(!buffer_uptodate(bh)))
			err = -EIO;

		BUFFER_TRACE(bh, "ph5: control buffer writeout done: unfile");
		clear_buffer_jwrite(bh);
		jrnl_comp_jbd2_unfile_log_bh(bh);
		commit_transaction->stats.run.rs_blocks_logged++;
		__brelse(bh);		/* One for getblk */
		/* AKPM: bforget here */
	}

	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 5\n");
	write_lock(&journal->j_state_lock);
	J_ASSERT(commit_transaction->t_state == T_COMMIT_DFLUSH);
	commit_transaction->t_state = T_COMMIT_JFLUSH;
	write_unlock(&journal->j_state_lock);

	if (commit_transaction->t_cbh)
		err = journal_wait_on_commit_record(journal, commit_transaction->t_cbh);
	commit_transaction->stats.run.rs_blocks_logged++;

	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);

	WARN_ON_ONCE(
		atomic_read(&commit_transaction->t_outstanding_credits) < 0);

	/*
	 * Now disk caches for filesystem device are flushed so we are safe to
	 * erase checkpointed transactions from the log by updating journal
	 * superblock.
	 */
	if (commit_transaction->t_update_tail)
		jrnl_comp_jbd2_update_log_tail(journal,
				     commit_transaction->t_first_tid,
				     commit_transaction->t_first_block);

	/* End of a transaction!  Finally, we can do checkpoint
	   processing: any buffers committed as a result of this
	   transaction can be removed from any checkpoint list it was on
	   before. */

	jrnl_comp_jbd2_debug(3, "JRNL_COMP_JBD2: commit phase 6\n");

	J_ASSERT(list_empty(&commit_transaction->t_inode_list));
	J_ASSERT(commit_transaction->t_buffers == NULL);
	J_ASSERT(commit_transaction->t_checkpoint_list == NULL);
	J_ASSERT(commit_transaction->t_shadow_list == NULL);

restart_loop:
	/*
	 * As there are other places (journal_unmap_buffer()) adding buffers
	 * to this list we have to be careful and hold the j_list_lock.
	 */
	spin_lock(&journal->j_list_lock);
	while (commit_transaction->t_forget) {
		jrnl_comp_transaction_t *cp_transaction;
		struct buffer_head *bh;
		int try_to_free = 0;
		bool drop_ref;
		bool delta, pinned;

		jh = commit_transaction->t_forget;
		spin_unlock(&journal->j_list_lock);
		bh = jrnl_comp_jh2bh(jh);
		/*
		 * Get a reference so that bh cannot be freed before we are
		 * done with it.
		 */
		get_bh(bh);
		spin_lock(&jh->b_state_lock);
		J_ASSERT_JH(jh,	jh->b_jh_entry[ver_tid]->b_transaction == commit_transaction);

		/*
		 * If there is undo-protected committed data against
		 * this buffer, then we can remove it now.  If it is a
		 * buffer needing such protection, the old frozen_data
		 * field now points to a committed version of the
		 * buffer, so rotate that field to the new committed
		 * data.
		 *
		 * Otherwise, we can just throw away the frozen data now.
		 *
		 * We also know that the frozen data has already fired
		 * its triggers if they exist, so we can clear that too.
		 */
		if (jh->b_jh_entry[ver_tid]->b_committed_data) {
			jrnl_comp_jbd2_free(jh->b_jh_entry[ver_tid]->b_committed_data, bh->b_size);
			jh->b_jh_entry[ver_tid]->b_committed_data = NULL;
			if (jh->b_jh_entry[ver_tid]->b_frozen_data) {
				jh->b_jh_entry[ver_tid]->b_committed_data = jh->b_jh_entry[ver_tid]->b_frozen_data;
				jh->b_jh_entry[ver_tid]->b_frozen_data = NULL;
				jh->b_jh_entry[ver_tid]->b_frozen_triggers = NULL;
			}
		} else if (jh->b_jh_entry[ver_tid]->b_frozen_data) {
			jrnl_comp_jbd2_free(jh->b_jh_entry[ver_tid]->b_frozen_data, bh->b_size);
			jh->b_jh_entry[ver_tid]->b_frozen_data = NULL;
			jh->b_jh_entry[ver_tid]->b_frozen_triggers = NULL;
		}

		/*
		 * Retire-by-relog is valid only for a full image, which contains
		 * every older change to the block. A sub-block delta holds only
		 * this transaction's segments: if the block is still on an older
		 * transaction's checkpoint list, its home copy lacks those older
		 * segments, so leave it there. The older transaction then keeps
		 * the log tail until a home write, whose live-buffer contents
		 * include every committed delta, cleans the block. A block that
		 * is on no checkpoint list has a current home copy, and the delta
		 * is filed below as usual.
		 */
		delta = jh->b_jh_entry[ver_tid]->b_subblock_packed &&
			jh->b_jh_entry[ver_tid]->b_subblock_packed_tid ==
				commit_transaction->t_tid;
		jh->b_jh_entry[ver_tid]->b_subblock_packed = false;
		spin_lock(&journal->j_list_lock);
		cp_transaction = jh->b_cp_transaction;
		pinned = cp_transaction && delta && !buffer_freed(bh) &&
			 buffer_jbddirty(bh);
		if (pinned) {
			trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev,
				commit_transaction->t_tid,
				commit_transaction->t_jrnl_comp_cjfs_generation,
				"subblock_pin", cp_transaction->t_tid);
		} else if (cp_transaction) {
			JBUFFER_TRACE(jh, "remove from old cp transaction");
			cp_transaction->t_chp_stats.cs_dropped++;
			__jrnl_comp_jbd2_journal_remove_checkpoint(jh);
		}

		/* Only re-checkpoint the buffer_head if it is marked
		 * dirty.  If the buffer was added to the BJ_Forget list
		 * by jrnl_comp_jbd2_journal_forget, it may no longer be dirty and
		 * there's no point in keeping a checkpoint record for
		 * it. */

		/*
		 * A buffer which has been freed while still being journaled
		 * by a previous transaction, refile the buffer to BJ_Forget of
		 * the running transaction. If the just committed transaction
		 * contains "add to orphan" operation, we can completely
		 * invalidate the buffer now. We are rather through in that
		 * since the buffer may be still accessible when blocksize <
		 * pagesize and it is attached to the last partial page.
		 */
		/* JRNL_COMP_CJFS */
		if (buffer_freed(bh) && jh->b_ver_count == 1) {
			struct address_space *mapping;

			clear_buffer_freed(bh);
			clear_buffer_jbddirty(bh);

			/*
			 * Block device buffers need to stay mapped all the
			 * time, so it is enough to clear buffer_jbddirty and
			 * buffer_freed bits. For the file mapping buffers (i.e.
			 * journalled data) we need to unmap buffer and clear
			 * more bits. We also need to be careful about the check
			 * because the data page mapping can get cleared under
			 * our hands. Note that if mapping == NULL, we don't
			 * need to make buffer unmapped because the page is
			 * already detached from the mapping and buffers cannot
			 * get reused.
			 */
			mapping = READ_ONCE(bh->b_page->mapping);
			if (mapping && !sb_is_blkdev_sb(mapping->host->i_sb)) {
				clear_buffer_mapped(bh);
				clear_buffer_new(bh);
				clear_buffer_req(bh);
				bh->b_bdev = NULL;
			}
		}

		if (pinned) {
			/* Stays on the older transaction's checkpoint list. */
		} else if (buffer_jbddirty(bh)) {
			JBUFFER_TRACE(jh, "add to new checkpointing trans");
			__jrnl_comp_jbd2_journal_insert_checkpoint(jh, commit_transaction);
			if (is_journal_aborted(journal))
				clear_buffer_jbddirty(bh);
		} else {
			// J_ASSERT_BH(bh, !buffer_dirty(bh));
			/*
			 * The buffer on BJ_Forget list and not jbddirty means
			 * it has been freed by this transaction and hence it
			 * could not have been reallocated until this
			 * transaction has committed. *BUT* it could be
			 * reallocated once we have written all the data to
			 * disk and before we process the buffer on BJ_Forget
			 * list.
			 */
			if (jh->b_ver_count == 1)
				try_to_free = 1;
		}
		JBUFFER_TRACE(jh, "refile or unfile buffer");
		drop_ref = __jrnl_comp_jbd2_journal_refile_buffer_entry(jh, commit_transaction);
		spin_unlock(&jh->b_state_lock);
		if (drop_ref)
			jrnl_comp_jbd2_journal_put_journal_head(jh);
		if (try_to_free)
			release_buffer_page(bh);	/* Drops bh reference */
		else
			__brelse(bh);
		cond_resched_lock(&journal->j_list_lock);
	}
	spin_unlock(&journal->j_list_lock);
	/*
	 * This is a bit sleazy.  We use j_list_lock to protect transition
	 * of a transaction into T_FINISHED state and calling
	 * __jrnl_comp_jbd2_journal_drop_transaction(). Otherwise we could race with
	 * other checkpointing code processing the transaction...
	 */
	write_lock(&journal->j_state_lock);
	spin_lock(&journal->j_list_lock);
	/*
	 * Now recheck if some buffers did not get attached to the transaction
	 * while the lock was dropped...
	 */
	if (commit_transaction->t_forget) {
		spin_unlock(&journal->j_list_lock);
		write_unlock(&journal->j_state_lock);
		goto restart_loop;
	}

	/* Add the transaction to the checkpoint list
	 * __journal_remove_checkpoint() can not destroy transaction
	 * under us because it is not marked as T_FINISHED yet */
	if (journal->j_checkpoint_transactions == NULL) {
		journal->j_checkpoint_transactions = commit_transaction;
		commit_transaction->t_cpnext = commit_transaction;
		commit_transaction->t_cpprev = commit_transaction;
	} else {
		commit_transaction->t_cpnext =
			journal->j_checkpoint_transactions;
		commit_transaction->t_cpprev =
			commit_transaction->t_cpnext->t_cpprev;
		commit_transaction->t_cpnext->t_cpprev =
			commit_transaction;
		commit_transaction->t_cpprev->t_cpnext =
				commit_transaction;
	}
	spin_unlock(&journal->j_list_lock);
	write_unlock(&journal->j_state_lock);

	if (journal->j_commit_callback)
		journal->j_commit_callback(journal, commit_transaction);
	if (journal->j_fc_cleanup_callback)
		journal->j_fc_cleanup_callback(journal, 1, commit_transaction->t_tid);

	write_lock(&journal->j_state_lock);
	journal->j_flags &= ~JRNL_COMP_JBD2_FULL_COMMIT_ONGOING;
	journal->j_flags &= ~JRNL_COMP_JBD2_FAST_COMMIT_ONGOING;

	commit_transaction->commit_time = ktime_to_ns(ktime_sub(ktime_get(),
				commit_transaction->t_commit_start_time));

	if (likely(journal->j_average_commit_time))
		journal->j_average_commit_time = (commit_transaction->commit_time +
				journal->j_average_commit_time*3) / 4;
	else
		journal->j_average_commit_time = commit_transaction->commit_time;

	write_unlock(&journal->j_state_lock);
	wake_up(&journal->j_wait_done_commit);
	wake_up(&journal->j_fc_wait);
	/*
	 * Calculate overall stats
	 */
	spin_lock(&journal->j_history_lock);
	journal->j_stats.ts_tid++;
	journal->j_stats.ts_requested += commit_transaction->stats.ts_requested;
	journal->j_stats.run.rs_wait += commit_transaction->stats.run.rs_wait;
	journal->j_stats.run.rs_request_delay += commit_transaction->stats.run.rs_request_delay;
	journal->j_stats.run.rs_running += commit_transaction->stats.run.rs_running;
	journal->j_stats.run.rs_locked += commit_transaction->stats.run.rs_locked;
	journal->j_stats.run.rs_flushing += commit_transaction->stats.run.rs_flushing;
	journal->j_stats.run.rs_logging += commit_transaction->stats.run.rs_logging;
	journal->j_stats.run.rs_handle_count += commit_transaction->stats.run.rs_handle_count;
	journal->j_stats.run.rs_blocks += commit_transaction->stats.run.rs_blocks;
	journal->j_stats.run.rs_blocks_logged += commit_transaction->stats.run.rs_blocks_logged;
	spin_unlock(&journal->j_history_lock);

	/*
	 * Remove commit_transaction from j_flushing_transactions.
	 * 2022. 8. 27. Joontaek Oh.
	 */
	spin_lock(&journal->j_list_lock);
	commit_transaction->t_flushnext->t_flushprev = commit_transaction->t_flushprev;
	commit_transaction->t_flushprev->t_flushnext = commit_transaction->t_flushnext;

	if (journal->j_flushing_transactions == commit_transaction)
		journal->j_flushing_transactions = commit_transaction->t_flushnext;
	if (journal->j_flushing_transactions == commit_transaction)
		journal->j_flushing_transactions = NULL;
	commit_transaction->t_state = T_FINISHED;
	if (!commit_transaction->t_checkpoint_list) {
		__jrnl_comp_jbd2_journal_drop_transaction(journal, commit_transaction);
		free_transaction = true;
	}
	spin_unlock(&journal->j_list_lock);

	if (free_transaction)
		jrnl_comp_jbd2_journal_free_transaction(commit_transaction);
}

/*
 * Retire no version and expose no home buffer to checkpoint/writeback until
 * the transaction is durable. This also pins the log tail through the
 * flushing list while transfer completion and the flush are pending.
 */
static void __jrnl_comp_jbd2_barrier_flush_transaction(jrnl_comp_journal_t *journal)
{
	jrnl_comp_transaction_t *batch[1], *t;
	unsigned int n = 0, i;
	jrnl_comp_tid_t durable_tid;
	int err = 0;
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	struct jrnl_comp_jbd2_interval_ctx diag_ctx;
	bool diag_enabled = trace_jrnl_comp_jbd2_interval_enabled();
#endif

	spin_lock(&journal->j_list_lock);
	t = journal->j_flushing_transactions;
	if (!t) {
		spin_unlock(&journal->j_list_lock);
		return;
	}
	batch[n++] = t;
	durable_tid = batch[n - 1]->t_tid;
	spin_unlock(&journal->j_list_lock);
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	if (diag_enabled) {
		diag_ctx = ji_journal(journal, durable_tid, 0);
		ji_emit(diag_ctx, JI_FLUSH, true, 0);
	}
#endif

	for (i = 0; i < n; i++) {
		struct buffer_head *bh;

		t = batch[i];
		list_for_each_entry(bh, &t->t_io_bufs, b_assoc_buffers) {
			ji_wait(journal, durable_tid, JI_FLUSH_IO, bh,
				wait_on_buffer(bh));
			if (!buffer_uptodate(bh))
				err = -EIO;
		}
		list_for_each_entry(bh, &t->t_log_bufs, b_assoc_buffers) {
			ji_wait(journal, durable_tid, JI_FLUSH_IO, bh,
				wait_on_buffer(bh));
			if (!buffer_uptodate(bh))
				err = -EIO;
		}
		if (t->t_cbh) {
			ji_wait(journal, durable_tid, JI_FLUSH_IO, t->t_cbh,
				wait_on_buffer(t->t_cbh));
			if (!buffer_uptodate(t->t_cbh))
				err = -EIO;
		}
	}
	/*
	 * Without async_commit the commit record carried REQ_PREFLUSH | REQ_FUA
	 * and was submitted only after every log and ordered-data write
	 * completed. Once the wait above (or, without pipeline_commit, the
	 * commit thread) has seen it complete, the transaction is durable. As
	 * in stock JBD2, only async_commit needs a flush here.
	 */
	if (!err && (journal->j_flags & JRNL_COMP_JBD2_BARRIER) &&
	    jrnl_comp_jbd2_has_feature_async_commit(journal)) {
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, durable_tid,
			batch[0]->t_jrnl_comp_cjfs_generation, "flush_call", 1);
		ji_wait(journal, durable_tid, JI_DEVICE_FLUSH, 0,
			err = blkdev_issue_flush(journal->j_dev));
	}
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);
	for (i = 0; i < n; i++)
		jrnl_comp_jbd2_finish_flushed_transaction(journal);

	write_lock(&journal->j_state_lock);
	journal->j_transfer_sequence = durable_tid;
	journal->j_flush_sequence = durable_tid;
	trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, durable_tid,
		journal->j_jrnl_comp_cjfs_generation, err ? "retired_error" : "durable", 1);
	write_unlock(&journal->j_state_lock);
	wake_up_all(&journal->j_wait_done_flush);
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	if (diag_enabled)
		ji_emit(diag_ctx, JI_FLUSH, false, err);
#endif
}

void jrnl_comp_jbd2_journal_barrier_flush_transaction(jrnl_comp_journal_t *journal)
{
	struct mutex *m = flush_lock_get(journal);

	mutex_lock(m);
	__jrnl_comp_jbd2_barrier_flush_transaction(journal);
	mutex_unlock(m);
}
