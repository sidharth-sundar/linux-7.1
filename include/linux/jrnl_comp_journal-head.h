/* SPDX-License-Identifier: GPL-2.0 */
/*
 * include/linux/jrnl_comp_journal-head.h
 *
 * buffer_head fields for JBD
 *
 * 27 May 2001 Andrew Morton
 *	Created - pulled out of fs.h
 */

#ifndef JRNL_COMP_JOURNAL_HEAD_H_INCLUDED
#define JRNL_COMP_JOURNAL_HEAD_H_INCLUDED

/* JRNL_COMP_CJFS */
#define JRNL_COMP_CJFS_MAX_VERSIONS 5
// #define DEBUG_PROC_OP
// #define DEBUG_FSYNC_LATENCY

#include <linux/spinlock.h>

typedef unsigned int		jrnl_comp_tid_t;		/* Unique transaction ID */
typedef struct jrnl_comp_transaction_s	jrnl_comp_transaction_t;	/* Compound transaction type */


struct buffer_head;

/* Temporary journal I/O only; never attached to stock filesystem buffers.
 * Allocated before submission, released by journal completion before unlock.
 * The transaction shadow list retains the source and version until completion.
 */
struct jrnl_comp_io_context {
	struct buffer_head *source;
	struct b_jh_entry *entry;
};

struct jrnl_comp_journal_head {
	/*
	 * Points back to our buffer_head. [jrnl_comp_jbd_lock_bh_journal_head()]
	 */
	struct buffer_head *b_bh;

	/*
	 * Protect the buffer head state
	 */
	spinlock_t b_state_lock;

	/*
	 * Reference count - see description in journal.c
	 * [jrnl_comp_jbd_lock_bh_journal_head()]
	 */
	int b_jcount;

	/*
	 * Journalling list for this buffer [b_state_lock]
	 * NOTE: We *cannot* combine this with b_modified into a bitfield
	 * as gcc would then (which the C standard allows but which is
	 * very unuseful) make 64-bit accesses to the bitfield and clobber
	 * b_jcount if its update races with bitfield modification.
	 */
	unsigned b_jlist;

	/*
	 * This flag signals the buffer has been modified by
	 * the currently running transaction
	 * [b_state_lock]
	 */
	unsigned b_modified;

	/*
	 * Copy of the buffer data frozen for writing to the log.
	 * [b_state_lock]
	 */
	char *b_frozen_data;

	/*
	 * Pointer to a saved copy of the buffer containing no uncommitted
	 * deallocation references, so that allocations can avoid overwriting
	 * uncommitted deletes. [b_state_lock]
	 */
	char *b_committed_data;

	/*
	 * Pointer to the compound transaction which owns this buffer's
	 * metadata: either the running transaction or the committing
	 * transaction (if there is one).  Only applies to buffers on a
	 * transaction's data or metadata journaling list.
	 * [j_list_lock] [b_state_lock]
	 * Either of these locks is enough for reading, both are needed for
	 * changes.
	 */
	jrnl_comp_transaction_t *b_transaction;

	/*
	 * Pointer to the running compound transaction which is currently
	 * modifying the buffer's metadata, if there was already a transaction
	 * committing it when the new transaction touched it.
	 * [t_list_lock] [b_state_lock]
	 */
	jrnl_comp_transaction_t *b_next_transaction;

	/*
	 * Doubly-linked list of buffers on a transaction's data, metadata or
	 * forget queue. [t_list_lock] [b_state_lock]
	 */
	struct jrnl_comp_journal_head *b_tnext, *b_tprev;

	/*
	 * Pointer to the compound transaction against which this buffer
	 * is checkpointed.  Only dirty buffers can be checkpointed.
	 * [j_list_lock]
	 */
	jrnl_comp_transaction_t *b_cp_transaction;

	/*
	 * Doubly-linked list of buffers still remaining to be flushed
	 * before an old transaction can be checkpointed.
	 * [j_list_lock]
	 */
	struct jrnl_comp_journal_head *b_cpnext, *b_cpprev;

	/* Trigger type */
	struct jrnl_comp_jbd2_buffer_trigger_type *b_triggers;

	/* Trigger type for the committing transaction's frozen data */
	struct jrnl_comp_jbd2_buffer_trigger_type *b_frozen_triggers;

	/* JRNL_COMP_CJFS-MVSP */
	struct b_jh_entry *b_jh_entry[JRNL_COMP_CJFS_MAX_VERSIONS];
	int b_ver_count;

	/*
	 * Shadow per-directory shard accounting (jrnl_comp_jbd2 parameter
	 * shard_shadow): the shard of the last handle that dirtied this buffer,
	 * that handle's transaction, and the 64-byte units dirtied by that shard
	 * in that transaction. Diagnostic only. [b_state_lock]
	 */
	u32 b_shard;
	jrnl_comp_tid_t b_shard_tid;
	unsigned long long b_shard_mask;
};

/*
 * Closure tracking: the group (of the running transaction b_owner_tid) that
 * owns each 64-byte unit and each run of changed bitmap bits. Owners merge
 * when another group touches the same unit or bit. [b_state_lock]
 */
struct jrnl_comp_jbd2_owner {
	u32 unit[64];
	u32 bits_any;		/* runs overflowed: all touched bits belong here */
	bool untracked;		/* touched by a handle without a group */
	u16 nr;
	struct {
		u16 first, count;
		u32 grp;
	} run[32];
};

/* JRNL_COMP_CJFS-MVSP */
struct b_jh_entry {
	/* Dirty 64-byte units for this version, protected by b_state_lock. */
	unsigned long long b_subblock_dirty;
	jrnl_comp_tid_t b_subblock_tid;
	/*
	 * Set to the committing tid when this version was logged as a sub-block
	 * delta rather than a full image; consumed (cleared) when that
	 * transaction finishes. A delta does not supersede older checkpoint
	 * state for the block. [b_state_lock]
	 */
	jrnl_comp_tid_t b_subblock_packed_tid;
	bool b_subblock_packed;
	/*
	 * Derive mode, valid while b_derive_tid is this version's tid: bits of
	 * the block changed by jrnl_comp_jbd2_journal_dirty_bits (one bit per
	 * block bit, ext4 order; allocated on first use, block-sized), and
	 * whether the block was dirtied as derivable (not logged unless other
	 * bytes are). [b_state_lock]
	 */
	unsigned char *b_derive_bits;
	jrnl_comp_tid_t b_derive_tid;
	unsigned int b_derive_state;
	/* Closure tracking, valid while b_owner_tid is the version's tid. */
	struct jrnl_comp_jbd2_owner *b_owner;
	jrnl_comp_tid_t b_owner_tid;
	/* Set until this version's journal I/O has completed. */
	unsigned long b_io_state;
	unsigned 				b_jlist;
	unsigned 				b_modified;
	char 					*b_frozen_data;
	char 					*b_committed_data;
	struct jrnl_comp_journal_head 			*b_tnext, *b_tprev;
	struct jrnl_comp_jbd2_buffer_trigger_type 	*b_triggers, *b_frozen_triggers;
	jrnl_comp_transaction_t 				*b_transaction;
	jrnl_comp_transaction_t 				*b_next_transaction;
};
#endif		/* JRNL_COMP_JOURNAL_HEAD_H_INCLUDED */
