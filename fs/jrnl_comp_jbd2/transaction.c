// SPDX-License-Identifier: GPL-2.0+
/*
 * linux/fs/jrnl_comp_jbd2/transaction.c
 *
 * Written by Stephen C. Tweedie <sct@redhat.com>, 1998
 *
 * Copyright 1998 Red Hat corp --- All Rights Reserved
 *
 * Generic filesystem transaction handling code; part of the ext2fs
 * journaling system.
 *
 * This file manages transactions (compound commits managed by the
 * journaling code) and handles (individual atomic operations by the
 * filesystem).
 */

#include <linux/jrnl_comp_jbd2_workvolume.h>
#include <linux/time.h>
#include <linux/fs.h>
#include <linux/jrnl_comp_jbd2.h>
#include "flush_inline.h"
#include "interval_diag.h"
#include "subblock.h"
#include "closure.h"
#include <trace/events/jrnl_comp_cjfs.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/hrtimer.h>
#include <linux/backing-dev.h>
#include <linux/bug.h>
#include <linux/module.h>
#include <linux/sched/mm.h>

#include <trace/events/jrnl_comp_jbd2.h>

static void __jrnl_comp_jbd2_journal_temp_unlink_buffer(struct jrnl_comp_journal_head *jh);
static void __jrnl_comp_jbd2_journal_unfile_buffer(struct jrnl_comp_journal_head *jh);
/* JRNL_COMP_CJFS */
static void __jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(struct jrnl_comp_journal_head *jh, int tid);
static void __jrnl_comp_jbd2_journal_unfile_buffer_entry(struct jrnl_comp_journal_head *jh, int tid);

static struct kmem_cache *transaction_cache;
int __init jrnl_comp_jbd2_journal_init_transaction_cache(void)
{
	J_ASSERT(!transaction_cache);
	transaction_cache = kmem_cache_create("jrnl_comp_jbd2_transaction_s",
					sizeof(jrnl_comp_transaction_t),
					0,
					SLAB_HWCACHE_ALIGN|SLAB_TEMPORARY|SLAB_NO_MERGE,
					NULL);
	if (!transaction_cache) {
		pr_emerg("JRNL_COMP_JBD2: failed to create transaction cache\n");
		return -ENOMEM;
	}
	return 0;
}

void jrnl_comp_jbd2_journal_destroy_transaction_cache(void)
{
	kmem_cache_destroy(transaction_cache);
	transaction_cache = NULL;
}

void jrnl_comp_jbd2_journal_free_transaction(jrnl_comp_transaction_t *transaction)
{
	if (unlikely(ZERO_OR_NULL_PTR(transaction)))
		return;
	jrnl_comp_closure_free(transaction);
	kmem_cache_free(transaction_cache, transaction);
}

/*
 * jrnl_comp_jbd2_get_transaction: obtain a new jrnl_comp_transaction_t object.
 *
 * Simply initialise a new transaction. Initialize it in
 * RUNNING state and add it to the current journal (which should not
 * have an existing running transaction: we only make a new transaction
 * once we have started to commit the old one).
 *
 * Preconditions:
 *	The journal MUST be locked.  We don't perform atomic mallocs on the
 *	new transaction	and we can't block without protecting against other
 *	processes trying to touch the journal while it is in transition.
 *
 */

static void jrnl_comp_jbd2_get_transaction(jrnl_comp_journal_t *journal,
				jrnl_comp_transaction_t *transaction)
{
	transaction->t_journal = journal;
	transaction->t_state = T_RUNNING;
	transaction->t_start_time = ktime_get();
	transaction->t_tid = journal->j_transaction_sequence++;
	transaction->t_jrnl_comp_cjfs_depth = journal->j_jrnl_comp_cjfs_depth;
	transaction->t_jrnl_comp_cjfs_eager = journal->j_jrnl_comp_cjfs_eager;
	transaction->t_subblock_granularity = journal->j_subblock_granularity;
	transaction->t_subblock_derive = journal->j_subblock_granularity &&
		journal->j_subblock_derive;
	transaction->t_jrnl_comp_cjfs_window_us = journal->j_jrnl_comp_cjfs_window_us;
	transaction->t_jrnl_comp_cjfs_generation = journal->j_jrnl_comp_cjfs_generation;
	transaction->t_expires = jiffies + journal->j_commit_interval;
	transaction->t_crc32_sum = ~0;
	atomic_set(&transaction->t_updates, 0);
	atomic_set(&transaction->t_outstanding_credits,
		   journal->j_transaction_overhead_buffers +
		   atomic_read(&journal->j_reserved_credits));
	atomic_set(&transaction->t_outstanding_revokes, 0);
	atomic_set(&transaction->t_handle_count, 0);
	atomic_set(&transaction->t_conflict_count, 0);
	atomic_set(&transaction->t_pconflict_count, 0);
	INIT_LIST_HEAD(&transaction->t_inode_list);
	INIT_LIST_HEAD(&transaction->t_private_list);
	INIT_LIST_HEAD(&transaction->t_io_bufs);
	INIT_LIST_HEAD(&transaction->t_log_bufs);


	/* Set up the commit timer for the new transaction. */
	journal->j_commit_timer.expires = round_jiffies_up(transaction->t_expires);
	add_timer(&journal->j_commit_timer);

	J_ASSERT(journal->j_running_transaction == NULL);
	journal->j_running_transaction = transaction;
	transaction->t_max_wait = 0;
	transaction->t_start = jiffies;
	transaction->t_requested = 0;
}

/*
 * Handle management.
 *
 * A jrnl_comp_handle_t is an object which represents a single atomic update to a
 * filesystem, and which tracks all of the modifications which form part
 * of that one update.
 */

/*
 * t_max_wait is carefully updated here with use of atomic compare exchange.
 * Note that there could be multiplre threads trying to do this simultaneously
 * hence using cmpxchg to avoid any use of locks in this case.
 */
static inline void update_t_max_wait(jrnl_comp_transaction_t *transaction,
				     unsigned long ts)
{
	unsigned long oldts, newts;

	if (time_after(transaction->t_start, ts)) {
		newts = jrnl_comp_jbd2_time_diff(ts, transaction->t_start);
		oldts = READ_ONCE(transaction->t_max_wait);
		while (oldts < newts)
			oldts = cmpxchg(&transaction->t_max_wait, oldts, newts);
	}
}

/*
 * Wait until running transaction passes to T_FLUSH state and new transaction
 * can thus be started. Also starts the commit if needed. The function expects
 * running transaction to exist and releases j_state_lock.
 */
static void wait_transaction_locked(jrnl_comp_journal_t *journal)
	__releases(journal->j_state_lock)
{
	DEFINE_WAIT(wait);
	int need_to_start;
	jrnl_comp_tid_t tid = journal->j_running_transaction->t_tid;

	prepare_to_wait_exclusive(&journal->j_wait_transaction_locked, &wait,
			TASK_UNINTERRUPTIBLE);
	need_to_start = !tid_geq(journal->j_commit_request, tid);
	read_unlock(&journal->j_state_lock);
	if (need_to_start)
		jrnl_comp_jbd2_log_start_commit(journal, tid);
	jrnl_comp_jbd2_might_wait_for_commit(journal);
	ji_wait(journal, 0, JI_ADMISSION, 0, schedule());
	finish_wait(&journal->j_wait_transaction_locked, &wait);
}

/*
 * Wait until running transaction transitions from T_SWITCH to T_FLUSH
 * state and new transaction can thus be started. The function releases
 * j_state_lock.
 */
static void wait_transaction_switching(jrnl_comp_journal_t *journal)
	__releases(journal->j_state_lock)
{
	DEFINE_WAIT(wait);

	if (WARN_ON(!journal->j_running_transaction ||
		    journal->j_running_transaction->t_state != T_SWITCH)) {
		read_unlock(&journal->j_state_lock);
		return;
	}
	prepare_to_wait_exclusive(&journal->j_wait_transaction_locked, &wait,
			TASK_UNINTERRUPTIBLE);
	read_unlock(&journal->j_state_lock);
	/*
	 * We don't call jrnl_comp_jbd2_might_wait_for_commit() here as there's no
	 * waiting for outstanding handles happening anymore in T_SWITCH state
	 * and handling of reserved handles actually relies on that for
	 * correctness.
	 */
	ji_wait(journal, 0, JI_SWITCH, 0, schedule());
	finish_wait(&journal->j_wait_transaction_locked, &wait);
}

static void sub_reserved_credits(jrnl_comp_journal_t *journal, int blocks)
{
	atomic_sub(blocks, &journal->j_reserved_credits);
	wake_up(&journal->j_wait_reserved);
}

/* Maximum number of blocks for user transaction payload */
static int jrnl_comp_jbd2_max_user_trans_buffers(jrnl_comp_journal_t *journal)
{
	return journal->j_max_transaction_buffers -
				journal->j_transaction_overhead_buffers;
}

/*
 * Wait until we can add credits for handle to the running transaction.  Called
 * with j_state_lock held for reading. Returns 0 if handle joined the running
 * transaction. Returns 1 if we had to wait, j_state_lock is dropped, and
 * caller must retry.
 *
 * Note: because j_state_lock may be dropped depending on the return
 * value, we need to fake out sparse so ti doesn't complain about a
 * locking imbalance.  Callers of add_transaction_credits will need to
 * make a similar accomodation.
 */
static int add_transaction_credits(jrnl_comp_journal_t *journal, int blocks,
				   int rsv_blocks)
__must_hold(&journal->j_state_lock)
{
	jrnl_comp_transaction_t *t = journal->j_running_transaction;
	int needed;
	int total = blocks + rsv_blocks;

	/*
	 * If the current transaction is locked down for commit, wait
	 * for the lock to be released.
	 */
	if (t->t_state != T_RUNNING) {
		WARN_ON_ONCE(t->t_state >= T_FLUSH);
		wait_transaction_locked(journal);
		__acquire(&journal->j_state_lock); /* fake out sparse */
		return 1;
	}

	/*
	 * If there is not enough space left in the log to write all
	 * potential buffers requested by this operation, we need to
	 * stall pending a log checkpoint to free some more log space.
	 */
	needed = atomic_add_return(total, &t->t_outstanding_credits);
	if (needed > journal->j_max_transaction_buffers) {
		/*
		 * If the current transaction is already too large,
		 * then start to commit it: we can then go back and
		 * attach this handle to a new transaction.
		 */
		atomic_sub(total, &t->t_outstanding_credits);

		/*
		 * Is the number of reserved credits in the current transaction too
		 * big to fit this handle? Wait until reserved credits are freed.
		 */
		if (atomic_read(&journal->j_reserved_credits) + total >
		    jrnl_comp_jbd2_max_user_trans_buffers(journal)) {
			read_unlock(&journal->j_state_lock);
			jrnl_comp_jbd2_might_wait_for_commit(journal);
			ji_wait(journal, 0, JI_RESERVED_WAIT, 0,
			wait_event(journal->j_wait_reserved,
				   atomic_read(&journal->j_reserved_credits) + total <=
				   jrnl_comp_jbd2_max_user_trans_buffers(journal)));
			__acquire(&journal->j_state_lock); /* fake out sparse */
			return 1;
		}

		wait_transaction_locked(journal);
		__acquire(&journal->j_state_lock); /* fake out sparse */
		return 1;
	}

	/*
	 * The commit code assumes that it can get enough log space
	 * without forcing a checkpoint.  This is *critical* for
	 * correctness: a checkpoint of a buffer which is also
	 * associated with a committing transaction creates a deadlock,
	 * so commit simply cannot force through checkpoints.
	 *
	 * We must therefore ensure the necessary space in the journal
	 * *before* starting to dirty potentially checkpointed buffers
	 * in the new transaction.
	 */
	if (jrnl_comp_jbd2_log_space_left(journal) < journal->j_max_transaction_buffers) {
		atomic_sub(total, &t->t_outstanding_credits);
		read_unlock(&journal->j_state_lock);
		jrnl_comp_jbd2_might_wait_for_commit(journal);
		write_lock(&journal->j_state_lock);
		if (jrnl_comp_jbd2_log_space_left(journal) <
					journal->j_max_transaction_buffers)
			ji_wait(journal, 0, JI_LOG_SPACE, 0,
				__jrnl_comp_jbd2_log_wait_for_space(journal));
		write_unlock(&journal->j_state_lock);
		__acquire(&journal->j_state_lock); /* fake out sparse */
		return 1;
	}

	/* No reservation? We are done... */
	if (!rsv_blocks)
		return 0;

	needed = atomic_add_return(rsv_blocks, &journal->j_reserved_credits);
	/* We allow at most half of a transaction to be reserved */
	if (needed > jrnl_comp_jbd2_max_user_trans_buffers(journal) / 2) {
		sub_reserved_credits(journal, rsv_blocks);
		atomic_sub(total, &t->t_outstanding_credits);
		read_unlock(&journal->j_state_lock);
		jrnl_comp_jbd2_might_wait_for_commit(journal);
		ji_wait(journal, 0, JI_RESERVED_WAIT, 0,
			wait_event(journal->j_wait_reserved,
			 atomic_read(&journal->j_reserved_credits) + rsv_blocks
			 <= jrnl_comp_jbd2_max_user_trans_buffers(journal) / 2));
		__acquire(&journal->j_state_lock); /* fake out sparse */
		return 1;
	}
	return 0;
}

/*
 * start_this_handle: Given a handle, deal with any locking or stalling
 * needed to make sure that there is enough journal space for the handle
 * to begin.  Attach the handle to a transaction and set up the
 * transaction's buffer credits.
 */

static int start_this_handle(jrnl_comp_journal_t *journal, jrnl_comp_handle_t *handle,
			     gfp_t gfp_mask)
{
	jrnl_comp_transaction_t	*transaction, *new_transaction = NULL;
	int		blocks = handle->h_total_credits;
	int		rsv_blocks = 0;
	unsigned long ts = jiffies;

	if (handle->h_rsv_handle)
		rsv_blocks = handle->h_rsv_handle->h_total_credits;

	/*
	 * Limit the number of reserved credits to 1/2 of maximum transaction
	 * size and limit the number of total credits to not exceed maximum
	 * transaction size per operation.
	 */
	if (rsv_blocks > jrnl_comp_jbd2_max_user_trans_buffers(journal) / 2 ||
	    rsv_blocks + blocks > jrnl_comp_jbd2_max_user_trans_buffers(journal)) {
		printk(KERN_ERR "JRNL_COMP_JBD2: %s wants too many credits "
		       "credits:%d rsv_credits:%d max:%d\n",
		       current->comm, blocks, rsv_blocks,
		       jrnl_comp_jbd2_max_user_trans_buffers(journal));
		WARN_ON(1);
		return -ENOSPC;
	}

alloc_transaction:
	/*
	 * This check is racy but it is just an optimization of allocating new
	 * transaction early if there are high chances we'll need it. If we
	 * guess wrong, we'll retry or free unused transaction.
	 */
	if (!data_race(journal->j_running_transaction)) {
		/*
		 * If __GFP_FS is not present, then we may be being called from
		 * inside the fs writeback layer, so we MUST NOT fail.
		 */
		if ((gfp_mask & __GFP_FS) == 0)
			gfp_mask |= __GFP_NOFAIL;
		new_transaction = kmem_cache_zalloc(transaction_cache,
						    gfp_mask);
		if (!new_transaction)
			return -ENOMEM;
		/* Without its table a transaction is simply not tracked. */
		jrnl_comp_closure_alloc(new_transaction, gfp_mask & ~__GFP_NOFAIL);
	}

	jrnl_comp_jbd2_debug(3, "New handle %p going live.\n", handle);

	/*
	 * We need to hold j_state_lock until t_updates has been incremented,
	 * for proper journal barrier handling
	 */
repeat:
	read_lock(&journal->j_state_lock);
	BUG_ON(journal->j_flags & JRNL_COMP_JBD2_UNMOUNT);
	if (is_journal_aborted(journal) ||
	    (journal->j_errno != 0 && !(journal->j_flags & JRNL_COMP_JBD2_ACK_ERR))) {
		read_unlock(&journal->j_state_lock);
		jrnl_comp_jbd2_journal_free_transaction(new_transaction);
		return -EROFS;
	}

	/*
	 * Wait on the journal's transaction barrier if necessary. Specifically
	 * we allow reserved handles to proceed because otherwise commit could
	 * deadlock on page writeback not being able to complete.
	 */
	if (!handle->h_reserved && journal->j_barrier_count) {
		read_unlock(&journal->j_state_lock);
		ji_wait(journal, 0, JI_BARRIER, 0,
			wait_event(journal->j_wait_transaction_locked,
				journal->j_barrier_count == 0));
		goto repeat;
	}

	if (!journal->j_running_transaction) {
		read_unlock(&journal->j_state_lock);
		if (!new_transaction)
			goto alloc_transaction;
		write_lock(&journal->j_state_lock);
		if (!journal->j_running_transaction &&
		    (handle->h_reserved || !journal->j_barrier_count)) {
			jrnl_comp_jbd2_get_transaction(journal, new_transaction);
			new_transaction = NULL;
		}
		write_unlock(&journal->j_state_lock);
		goto repeat;
	}

	transaction = journal->j_running_transaction;

	if (!handle->h_reserved) {
		/* We may have dropped j_state_lock - restart in that case */
		if (add_transaction_credits(journal, blocks, rsv_blocks)) {
			/*
			 * add_transaction_credits releases
			 * j_state_lock on a non-zero return
			 */
			__release(&journal->j_state_lock);
			goto repeat;
		}
	} else {
		/*
		 * We have handle reserved so we are allowed to join T_LOCKED
		 * transaction and we don't have to check for transaction size
		 * and journal space. But we still have to wait while running
		 * transaction is being switched to a committing one as it
		 * won't wait for any handles anymore.
		 */
		if (transaction->t_state == T_SWITCH) {
			wait_transaction_switching(journal);
			goto repeat;
		}
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, transaction->t_tid,
			transaction->t_jrnl_comp_cjfs_generation, "reserved_handle", blocks);
		sub_reserved_credits(journal, blocks);
		handle->h_reserved = 0;
	}

	/* OK, account for the buffers that this operation expects to
	 * use and add the handle to the running transaction.
	 */
	update_t_max_wait(transaction, ts);
	handle->h_transaction = transaction;
	handle->h_group = jrnl_comp_closure_new_group(transaction);
	handle->h_requested_credits = blocks;
	handle->h_revoke_credits_requested = handle->h_revoke_credits;
	handle->h_start_jiffies = jiffies;
	atomic_inc(&transaction->t_updates);
	atomic_inc(&transaction->t_handle_count);
	jrnl_comp_jbd2_debug(4, "Handle %p given %d credits (total %d, free %lu)\n",
		  handle, blocks,
		  atomic_read(&transaction->t_outstanding_credits),
		  jrnl_comp_jbd2_log_space_left(journal));
	read_unlock(&journal->j_state_lock);
	jrnl_comp_journal_set_current_handle(handle);

	rwsem_acquire_read(&journal->j_trans_commit_map, 0, 1, _THIS_IP_);
	jrnl_comp_jbd2_journal_free_transaction(new_transaction);
	/*
	 * Ensure that no allocations done while the transaction is open are
	 * going to recurse back to the fs layer.
	 */
	handle->saved_alloc_context = memalloc_nofs_save();
	return 0;
}

/* Allocate a new handle.  This should probably be in a slab... */
static jrnl_comp_handle_t *new_handle(int nblocks)
{
	jrnl_comp_handle_t *handle = jrnl_comp_jbd2_alloc_handle(GFP_NOFS);
	if (!handle)
		return NULL;
	handle->h_total_credits = nblocks;
	handle->h_ref = 1;

	return handle;
}

#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static jrnl_comp_handle_t *ji_impl_jrnl_comp_jbd2__journal_start(jrnl_comp_journal_t *journal, int nblocks, int rsv_blocks,
			      int revoke_records, gfp_t gfp_mask,
			      unsigned int type, unsigned int line_no)
#else
jrnl_comp_handle_t *jrnl_comp_jbd2__journal_start(jrnl_comp_journal_t *journal, int nblocks, int rsv_blocks,
			      int revoke_records, gfp_t gfp_mask,
			      unsigned int type, unsigned int line_no)
#endif
{
	jrnl_comp_handle_t *handle = jrnl_comp_journal_current_handle();
	int err;

	if (!journal)
		return ERR_PTR(-EROFS);

	if (handle) {
		if (WARN_ON_ONCE(handle->h_transaction->t_journal != journal))
			return ERR_PTR(-EINVAL);
		handle->h_ref++;
		return handle;
	}

	nblocks += DIV_ROUND_UP(revoke_records,
				journal->j_revoke_records_per_block);
	handle = new_handle(nblocks);
	if (!handle)
		return ERR_PTR(-ENOMEM);
	if (rsv_blocks) {
		jrnl_comp_handle_t *rsv_handle;

		rsv_handle = new_handle(rsv_blocks);
		if (!rsv_handle) {
			jrnl_comp_jbd2_free_handle(handle);
			return ERR_PTR(-ENOMEM);
		}
		rsv_handle->h_reserved = 1;
		rsv_handle->h_journal = journal;
		handle->h_rsv_handle = rsv_handle;
	}
	handle->h_revoke_credits = revoke_records;

	err = start_this_handle(journal, handle, gfp_mask);
	if (err < 0) {
		if (handle->h_rsv_handle)
			jrnl_comp_jbd2_free_handle(handle->h_rsv_handle);
		jrnl_comp_jbd2_free_handle(handle);
		return ERR_PTR(err);
	}
	handle->h_type = type;
	handle->h_line_no = line_no;
	trace_jrnl_comp_jbd2_handle_start(journal->j_fs_dev->bd_dev,
				handle->h_transaction->t_tid, type,
				line_no, nblocks);

	return handle;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
jrnl_comp_handle_t *jrnl_comp_jbd2__journal_start(jrnl_comp_journal_t *journal, int nblocks, int rsv_blocks,
			      int revoke_records, gfp_t gfp_mask,
			      unsigned int type, unsigned int line_no)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	jrnl_comp_handle_t *ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2__journal_start(journal, nblocks, rsv_blocks, revoke_records, gfp_mask, type, line_no);
	ctx = ji_journal(journal, 0, 0);
	ji_emit(ctx, JI_START, true, 0);
	ret = ji_impl_jrnl_comp_jbd2__journal_start(journal, nblocks, rsv_blocks, revoke_records, gfp_mask, type, line_no);
	if (!IS_ERR(ret))
		ctx = ji_handle(ret);
	ji_emit(ctx, JI_START, false, IS_ERR(ret) ? PTR_ERR(ret) : 0);
	return ret;
}
#endif
EXPORT_SYMBOL(jrnl_comp_jbd2__journal_start);


/**
 * jrnl_comp_jbd2_journal_start() - Obtain a new handle.
 * @journal: Journal to start transaction on.
 * @nblocks: number of block buffer we might modify
 *
 * We make sure that the transaction can guarantee at least nblocks of
 * modified buffers in the log.  We block until the log can guarantee
 * that much space. Additionally, if rsv_blocks > 0, we also create another
 * handle with rsv_blocks reserved blocks in the journal. This handle is
 * stored in h_rsv_handle. It is not attached to any particular transaction
 * and thus doesn't block transaction commit. If the caller uses this reserved
 * handle, it has to set h_rsv_handle to NULL as otherwise jrnl_comp_jbd2_journal_stop()
 * on the parent handle will dispose the reserved one. Reserved handle has to
 * be converted to a normal handle using jrnl_comp_jbd2_journal_start_reserved() before
 * it can be used.
 *
 * Return a pointer to a newly allocated handle, or an ERR_PTR() value
 * on failure.
 */
jrnl_comp_handle_t *jrnl_comp_jbd2_journal_start(jrnl_comp_journal_t *journal, int nblocks)
{
	return jrnl_comp_jbd2__journal_start(journal, nblocks, 0, 0, GFP_NOFS, 0, 0);
}
EXPORT_SYMBOL(jrnl_comp_jbd2_journal_start);

static void __jrnl_comp_jbd2_journal_unreserve_handle(jrnl_comp_handle_t *handle, jrnl_comp_transaction_t *t)
{
	jrnl_comp_journal_t *journal = handle->h_journal;

	WARN_ON(!handle->h_reserved);
	sub_reserved_credits(journal, handle->h_total_credits);
	if (t)
		atomic_sub(handle->h_total_credits, &t->t_outstanding_credits);
}

void jrnl_comp_jbd2_journal_free_reserved(jrnl_comp_handle_t *handle)
{
	jrnl_comp_journal_t *journal = handle->h_journal;

	/* Get j_state_lock to pin running transaction if it exists */
	read_lock(&journal->j_state_lock);
	__jrnl_comp_jbd2_journal_unreserve_handle(handle, journal->j_running_transaction);
	read_unlock(&journal->j_state_lock);
	jrnl_comp_jbd2_free_handle(handle);
}
EXPORT_SYMBOL(jrnl_comp_jbd2_journal_free_reserved);

/**
 * jrnl_comp_jbd2_journal_start_reserved() - start reserved handle
 * @handle: handle to start
 * @type: for handle statistics
 * @line_no: for handle statistics
 *
 * Start handle that has been previously reserved with jrnl_comp_jbd2_journal_reserve().
 * This attaches @handle to the running transaction (or creates one if there's
 * not transaction running). Unlike jrnl_comp_jbd2_journal_start() this function cannot
 * block on journal commit, checkpointing, or similar stuff. It can block on
 * memory allocation or frozen journal though.
 *
 * Return 0 on success, non-zero on error - handle is freed in that case.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_start_reserved(jrnl_comp_handle_t *handle, unsigned int type,
				unsigned int line_no)
#else
int jrnl_comp_jbd2_journal_start_reserved(jrnl_comp_handle_t *handle, unsigned int type,
				unsigned int line_no)
#endif
{
	jrnl_comp_journal_t *journal = handle->h_journal;
	int ret = -EIO;

	if (WARN_ON(!handle->h_reserved)) {
		/* Someone passed in normal handle? Just stop it. */
		jrnl_comp_jbd2_journal_stop(handle);
		return ret;
	}
	/*
	 * Usefulness of mixing of reserved and unreserved handles is
	 * questionable. So far nobody seems to need it so just error out.
	 */
	if (WARN_ON(jrnl_comp_journal_current_handle())) {
		jrnl_comp_jbd2_journal_free_reserved(handle);
		return ret;
	}

	handle->h_journal = NULL;
	/*
	 * GFP_NOFS is here because callers are likely from writeback or
	 * similarly constrained call sites
	 */
	ret = start_this_handle(journal, handle, GFP_NOFS);
	if (ret < 0) {
		handle->h_journal = journal;
		jrnl_comp_jbd2_journal_free_reserved(handle);
		return ret;
	}
	handle->h_type = type;
	handle->h_line_no = line_no;
	trace_jrnl_comp_jbd2_handle_start(journal->j_fs_dev->bd_dev,
				handle->h_transaction->t_tid, type,
				line_no, handle->h_total_credits);
	return 0;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_start_reserved(jrnl_comp_handle_t *handle, unsigned int type,
				unsigned int line_no)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_start_reserved(handle, type, line_no);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_RESERVED, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_start_reserved(handle, type, line_no);
	if (!ret)
		ctx = ji_handle(handle);
	ji_emit(ctx, JI_RESERVED, false, ret);
	return ret;
}
#endif
EXPORT_SYMBOL(jrnl_comp_jbd2_journal_start_reserved);

/**
 * jrnl_comp_jbd2_journal_extend() - extend buffer credits.
 * @handle:  handle to 'extend'
 * @nblocks: nr blocks to try to extend by.
 * @revoke_records: number of revoke records to try to extend by.
 *
 * Some transactions, such as large extends and truncates, can be done
 * atomically all at once or in several stages.  The operation requests
 * a credit for a number of buffer modifications in advance, but can
 * extend its credit if it needs more.
 *
 * jrnl_comp_jbd2_journal_extend tries to give the running handle more buffer credits.
 * It does not guarantee that allocation - this is a best-effort only.
 * The calling process MUST be able to deal cleanly with a failure to
 * extend here.
 *
 * Return 0 on success, non-zero on failure.
 *
 * return code < 0 implies an error
 * return code > 0 implies normal transaction-full status.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_extend(jrnl_comp_handle_t *handle, int nblocks, int revoke_records)
#else
int jrnl_comp_jbd2_journal_extend(jrnl_comp_handle_t *handle, int nblocks, int revoke_records)
#endif
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	int result;
	int wanted;

	if (is_handle_aborted(handle))
		return -EROFS;
	journal = transaction->t_journal;

	result = 1;

	read_lock(&journal->j_state_lock);

	/* Don't extend a locked-down transaction! */
	if (transaction->t_state != T_RUNNING) {
		jrnl_comp_jbd2_debug(3, "denied handle %p %d blocks: "
			  "transaction not running\n", handle, nblocks);
		goto error_out;
	}

	nblocks += DIV_ROUND_UP(
			handle->h_revoke_credits_requested + revoke_records,
			journal->j_revoke_records_per_block) -
		DIV_ROUND_UP(
			handle->h_revoke_credits_requested,
			journal->j_revoke_records_per_block);
	wanted = atomic_add_return(nblocks,
				   &transaction->t_outstanding_credits);

	if (wanted > journal->j_max_transaction_buffers) {
		jrnl_comp_jbd2_debug(3, "denied handle %p %d blocks: "
			  "transaction too large\n", handle, nblocks);
		atomic_sub(nblocks, &transaction->t_outstanding_credits);
		goto error_out;
	}

	trace_jrnl_comp_jbd2_handle_extend(journal->j_fs_dev->bd_dev,
				 transaction->t_tid,
				 handle->h_type, handle->h_line_no,
				 handle->h_total_credits,
				 nblocks);

	handle->h_total_credits += nblocks;
	handle->h_requested_credits += nblocks;
	handle->h_revoke_credits += revoke_records;
	handle->h_revoke_credits_requested += revoke_records;
	result = 0;

	jrnl_comp_jbd2_debug(3, "extended handle %p by %d\n", handle, nblocks);
error_out:
	read_unlock(&journal->j_state_lock);
	return result;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_extend(jrnl_comp_handle_t *handle, int nblocks, int revoke_records)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_extend(handle, nblocks, revoke_records);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_EXTEND, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_extend(handle, nblocks, revoke_records);
	ji_emit(ctx, JI_EXTEND, false, ret);
	return ret;
}
#endif

static void stop_this_handle(jrnl_comp_handle_t *handle)
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal = transaction->t_journal;
	int revokes;

	J_ASSERT(jrnl_comp_journal_current_handle() == handle);
	J_ASSERT(atomic_read(&transaction->t_updates) > 0);
	jrnl_comp_journal_set_current_handle(NULL);
	/*
	 * Subtract necessary revoke descriptor blocks from handle credits. We
	 * take care to account only for revoke descriptor blocks the
	 * transaction will really need as large sequences of transactions with
	 * small numbers of revokes are relatively common.
	 */
	revokes = handle->h_revoke_credits_requested - handle->h_revoke_credits;
	if (revokes) {
		int t_revokes, revoke_descriptors;
		int rr_per_blk = journal->j_revoke_records_per_block;

		WARN_ON_ONCE(DIV_ROUND_UP(revokes, rr_per_blk)
				> handle->h_total_credits);
		t_revokes = atomic_add_return(revokes,
				&transaction->t_outstanding_revokes);
		revoke_descriptors =
			DIV_ROUND_UP(t_revokes, rr_per_blk) -
			DIV_ROUND_UP(t_revokes - revokes, rr_per_blk);
		handle->h_total_credits -= revoke_descriptors;
	}
	atomic_sub(handle->h_total_credits,
		   &transaction->t_outstanding_credits);
	if (handle->h_rsv_handle)
		__jrnl_comp_jbd2_journal_unreserve_handle(handle->h_rsv_handle,
						transaction);
	if (atomic_dec_and_test(&transaction->t_updates))
		wake_up(&journal->j_wait_updates);

	rwsem_release(&journal->j_trans_commit_map, _THIS_IP_);
	/*
	 * Scope of the GFP_NOFS context is over here and so we can restore the
	 * original alloc context.
	 */
	memalloc_nofs_restore(handle->saved_alloc_context);
}

/**
 * jrnl_comp_jbd2__journal_restart() - restart a handle .
 * @handle:  handle to restart
 * @nblocks: nr credits requested
 * @revoke_records: number of revoke record credits requested
 * @gfp_mask: memory allocation flags (for start_this_handle)
 *
 * Restart a handle for a multi-transaction filesystem
 * operation.
 *
 * If the jrnl_comp_jbd2_journal_extend() call above fails to grant new buffer credits
 * to a running handle, a call to jrnl_comp_jbd2_journal_restart will commit the
 * handle's transaction so far and reattach the handle to a new
 * transaction capable of guaranteeing the requested number of
 * credits. We preserve reserved handle if there's any attached to the
 * passed in handle.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2__journal_restart(jrnl_comp_handle_t *handle, int nblocks, int revoke_records,
			  gfp_t gfp_mask)
#else
int jrnl_comp_jbd2__journal_restart(jrnl_comp_handle_t *handle, int nblocks, int revoke_records,
			  gfp_t gfp_mask)
#endif
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	jrnl_comp_tid_t		tid;
	int		need_to_start;
	int		ret;

	/* If we've had an abort of any type, don't even think about
	 * actually doing the restart! */
	if (is_handle_aborted(handle))
		return 0;
	journal = transaction->t_journal;
	tid = transaction->t_tid;

	/*
	 * First unlink the handle from its current transaction, and start the
	 * commit on that.
	 */
	jrnl_comp_jbd2_debug(2, "restarting handle %p\n", handle);
	stop_this_handle(handle);
	handle->h_transaction = NULL;

	/*
	 * TODO: If we use READ_ONCE / WRITE_ONCE for j_commit_request we can
 	 * get rid of pointless j_state_lock traffic like this.
	 */
	read_lock(&journal->j_state_lock);
	need_to_start = !tid_geq(journal->j_commit_request, tid);
	read_unlock(&journal->j_state_lock);
	if (need_to_start)
		jrnl_comp_jbd2_log_start_commit(journal, tid);
	handle->h_total_credits = nblocks +
		DIV_ROUND_UP(revoke_records,
			     journal->j_revoke_records_per_block);
	handle->h_revoke_credits = revoke_records;
	ret = start_this_handle(journal, handle, gfp_mask);
	trace_jrnl_comp_jbd2_handle_restart(journal->j_fs_dev->bd_dev,
				 ret ? 0 : handle->h_transaction->t_tid,
				 handle->h_type, handle->h_line_no,
				 handle->h_total_credits);
	return ret;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2__journal_restart(jrnl_comp_handle_t *handle, int nblocks, int revoke_records,
			  gfp_t gfp_mask)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2__journal_restart(handle, nblocks, revoke_records, gfp_mask);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_RESTART, true, 0);
	ret = ji_impl_jrnl_comp_jbd2__journal_restart(handle, nblocks, revoke_records, gfp_mask);
	if (!ret)
		ctx = ji_handle(handle);
	ji_emit(ctx, JI_RESTART, false, ret);
	return ret;
}
#endif
EXPORT_SYMBOL(jrnl_comp_jbd2__journal_restart);


int jrnl_comp_jbd2_journal_restart(jrnl_comp_handle_t *handle, int nblocks)
{
	return jrnl_comp_jbd2__journal_restart(handle, nblocks, 0, GFP_NOFS);
}
EXPORT_SYMBOL(jrnl_comp_jbd2_journal_restart);

/*
 * Waits for any outstanding t_updates to finish.
 * This is called with write j_state_lock held.
 */
void jrnl_comp_jbd2_journal_wait_updates(jrnl_comp_journal_t *journal)
{
	DEFINE_WAIT(wait);

	while (1) {
		/*
		 * Note that the running transaction can get freed under us if
		 * this transaction is getting committed in
		 * jrnl_comp_jbd2_journal_commit_transaction() ->
		 * jrnl_comp_jbd2_journal_free_transaction(). This can only happen when we
		 * release j_state_lock -> schedule() -> acquire j_state_lock.
		 * Hence we should everytime retrieve new j_running_transaction
		 * value (after j_state_lock release acquire cycle), else it may
		 * lead to use-after-free of old freed transaction.
		 */
		jrnl_comp_transaction_t *transaction = journal->j_running_transaction;

		if (!transaction)
			break;

		prepare_to_wait(&journal->j_wait_updates, &wait,
				TASK_UNINTERRUPTIBLE);
		if (!atomic_read(&transaction->t_updates)) {
			finish_wait(&journal->j_wait_updates, &wait);
			break;
		}
		write_unlock(&journal->j_state_lock);
		schedule();
		finish_wait(&journal->j_wait_updates, &wait);
		write_lock(&journal->j_state_lock);
	}
}

/**
 * jrnl_comp_jbd2_journal_lock_updates () - establish a transaction barrier.
 * @journal:  Journal to establish a barrier on.
 *
 * This locks out any further updates from being started, and blocks
 * until all existing updates have completed, returning only once the
 * journal is in a quiescent state with no updates running.
 *
 * The journal lock should not be held on entry.
 */
void jrnl_comp_jbd2_journal_lock_updates(jrnl_comp_journal_t *journal)
{
	jrnl_comp_jbd2_might_wait_for_commit(journal);

	write_lock(&journal->j_state_lock);
	++journal->j_barrier_count;

	/* Wait until there are no reserved handles */
	if (atomic_read(&journal->j_reserved_credits)) {
		write_unlock(&journal->j_state_lock);
		ji_wait(journal, 0, JI_RESERVED_WAIT, 0,
			wait_event(journal->j_wait_reserved,
			   atomic_read(&journal->j_reserved_credits) == 0));
		write_lock(&journal->j_state_lock);
	}

	/* Wait until there are no running t_updates */
	jrnl_comp_jbd2_journal_wait_updates(journal);

	write_unlock(&journal->j_state_lock);

	/*
	 * We have now established a barrier against other normal updates, but
	 * we also need to barrier against other jrnl_comp_jbd2_journal_lock_updates() calls
	 * to make sure that we serialise special journal-locked operations
	 * too.
	 */
	mutex_lock(&journal->j_barrier);
}

/**
 * jrnl_comp_jbd2_journal_unlock_updates () - release barrier
 * @journal:  Journal to release the barrier on.
 *
 * Release a transaction barrier obtained with jrnl_comp_jbd2_journal_lock_updates().
 *
 * Should be called without the journal lock held.
 */
void jrnl_comp_jbd2_journal_unlock_updates (jrnl_comp_journal_t *journal)
{
	J_ASSERT(journal->j_barrier_count != 0);

	mutex_unlock(&journal->j_barrier);
	write_lock(&journal->j_state_lock);
	--journal->j_barrier_count;
	write_unlock(&journal->j_state_lock);
	wake_up_all(&journal->j_wait_transaction_locked);
}

/* JRNL_COMP_CJFS */ /*
static void warn_dirty_buffer(struct buffer_head *bh)
{
	printk(KERN_WARNING
	       "JRNL_COMP_JBD2: Spotted dirty metadata buffer (dev = %pg, blocknr = %llu). "
	       "There's a risk of filesystem corruption in case of system "
	       "crash.\n",
	       bh->b_bdev, (unsigned long long)bh->b_blocknr);
} */

/* JRNL_COMP_CJFS */
/* Call t_frozen trigger and copy buffer data into jh->b_frozen_data. */
static void jrnl_comp_jbd2_freeze_jh_data(struct jrnl_comp_journal_head *jh, unsigned int tid)
{
	char *source;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	J_EXPECT_JH(jh, buffer_uptodate(bh), "Possible IO failure.\n");
	source = kmap_local_folio(bh->b_folio, bh_offset(bh));
	/* Fire data frozen trigger just before we copy the data */
	jrnl_comp_jbd2_buffer_frozen_trigger(jh, source, jh->b_jh_entry[tid]->b_triggers);
	memcpy(jh->b_jh_entry[tid]->b_frozen_data, source, bh->b_size);
	kunmap_local(source);

	/*
	 * Now that the frozen data is saved off, we need to store any matching
	 * triggers.
	 */
	jh->b_jh_entry[tid]->b_frozen_triggers = jh->b_jh_entry[tid]->b_triggers;
}

/*
 * If the buffer is already part of the current transaction, then there
 * is nothing we need to do.  If it is already part of a prior
 * transaction which we are still committing to disk, then we need to
 * make sure that we do not overwrite the old copy: we do copy-out to
 * preserve the copy going to disk.  We also account the buffer against
 * the handle's metadata buffer credits (unless the buffer is already
 * part of the transaction, that is).
 *
 */
static int
do_get_write_access(jrnl_comp_handle_t *handle, struct jrnl_comp_journal_head *jh,
		    int force_copy)
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal = transaction->t_journal;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);
	struct b_jh_entry *entry;
	char *frozen = NULL;
	int version = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);
	int v, error = 0;

retry:
	ji_wait(journal, transaction->t_tid, JI_BUFFER_LOCK, bh,
		lock_buffer(bh));
	spin_lock(&jh->b_state_lock);
	entry = jh->b_jh_entry[version];
	if (is_handle_aborted(handle)) {
		error = -EROFS;
		goto unlock;
	}
	if (entry->b_transaction == transaction ||
	    entry->b_next_transaction == transaction)
		goto unlock;

	/* A slot supports its current owner and one pending owner. */
	if (entry->b_next_transaction) {
		u64 begin = ktime_get_ns();
		spin_unlock(&jh->b_state_lock);
		unlock_buffer(bh);
		wake_up(&journal->j_wait_commit);
		jrnl_comp_jbd2_wake_flush(journal);
		ji_wait(journal, transaction->t_tid, JI_SLOT_WAIT, bh,
				wait_event(journal->j_wait_done_flush,
			!READ_ONCE(entry->b_next_transaction) ||
			is_journal_aborted(journal)));
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, transaction->t_tid,
			transaction->t_jrnl_comp_cjfs_generation, "slot_wait_ns", ktime_get_ns() - begin);
		goto retry;
	}

	/*
	 * A free slot does not imply that older slots have already taken their
	 * snapshot. Preserve every older owner before the caller changes bh.
	 */
	for (v = 0; v < JRNL_COMP_CJFS_MAX_VERSIONS; v++) {
		struct b_jh_entry *old = jh->b_jh_entry[v];

		if (!old->b_transaction || old->b_transaction == transaction ||
		    old->b_frozen_data)
			continue;
		if (old->b_jlist == BJ_Shadow) {
			if (test_bit(0, &old->b_io_state)) {
				u64 begin = ktime_get_ns();
				spin_unlock(&jh->b_state_lock);
				unlock_buffer(bh);
				ji_wait(journal, transaction->t_tid, JI_DIRECT_IO, bh,
				wait_on_bit_io(&old->b_io_state, 0,
					       TASK_UNINTERRUPTIBLE));
				trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev,
					transaction->t_tid, transaction->t_jrnl_comp_cjfs_generation,
					"direct_io_wait_ns", ktime_get_ns() - begin);
				goto retry;
			}
			/* The completed journal write no longer reads this buffer. */
			continue;
		}
		if (old->b_jlist != BJ_Metadata && !force_copy)
			continue;
		if (!frozen) {
			spin_unlock(&jh->b_state_lock);
			unlock_buffer(bh);
			ji_wait(journal, transaction->t_tid, JI_COPY_ALLOC, bh,
				frozen = jrnl_comp_jbd2_alloc(bh->b_size, GFP_NOFS | __GFP_NOFAIL));
			goto retry;
		}
		old->b_frozen_data = frozen;
		frozen = NULL;
		ji_wait(journal, transaction->t_tid, JI_LAZY_COPY, bh,
				jrnl_comp_jbd2_freeze_jh_data(jh, v));
		trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, transaction->t_tid,
			transaction->t_jrnl_comp_cjfs_generation, "lazy_copy", bh->b_size);
	}

	entry->b_modified = 0;
	entry->b_subblock_tid = transaction->t_tid;
	entry->b_subblock_dirty = 0;
	entry->b_triggers = jh->b_triggers;
	spin_lock(&journal->j_list_lock);
	if (test_clear_buffer_dirty(bh))
		set_buffer_jbddirty(bh);
	/* Publish initialization before the lockless access-granted check. */
	smp_wmb();
	if (!entry->b_transaction) {
		__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Reserved);
	} else {
		WRITE_ONCE(entry->b_next_transaction, transaction);
		jh->b_ver_count++;
		atomic_inc(&transaction->t_conflict_count);
		atomic_inc(&transaction->t_pconflict_count);
	}
	trace_jrnl_comp_cjfs_event(journal->j_fs_dev->bd_dev, transaction->t_tid,
		transaction->t_jrnl_comp_cjfs_generation, "buffer_versions", jh->b_ver_count);
	spin_unlock(&journal->j_list_lock);
unlock:
	spin_unlock(&jh->b_state_lock);
	unlock_buffer(bh);
	if (!error)
		jrnl_comp_jbd2_journal_cancel_revoke(handle, jh);
	if (frozen)
		jrnl_comp_jbd2_free(frozen, bh->b_size);
	return error;
}

/* Fast check whether buffer is already attached to the required transaction */
static bool jrnl_comp_jbd2_write_access_granted(jrnl_comp_handle_t *handle, struct buffer_head *bh,
							bool undo)
{
	struct jrnl_comp_journal_head *jh;
	struct b_jh_entry *entry;
	bool ret = false;

	/* JRNL_COMP_CJFS */
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);

	/* Dirty buffers require special handling... */
	if (buffer_dirty(bh))
		return false;

	/*
	 * RCU protects us from dereferencing freed pages. So the checks we do
	 * are guaranteed not to oops. However the jh slab object can get freed
	 * & reallocated while we work with it. So we have to be careful. When
	 * we see jh attached to the running transaction, we know it must stay
	 * so until the transaction is committed. Thus jh won't be freed and
	 * will be attached to the same bh while we run.  However it can
	 * happen jh gets freed, reallocated, and attached to the transaction
	 * just after we get pointer to it from bh. So we have to be careful
	 * and recheck jh still belongs to our bh before we return success.
	 */
	rcu_read_lock();
	if (!buffer_jbd(bh))
		goto out;
	/* This should be jrnl_comp_bh2jh() but that doesn't work with inline functions */
	jh = READ_ONCE(bh->b_private);
	if (!jh)
		goto out;
	entry = READ_ONCE(jh->b_jh_entry[ver_tid]);
	if (!entry)
		goto out;
	/* For undo access buffer must have data copied */
	if (undo && !entry->b_committed_data)
		goto out;
	if (READ_ONCE(entry->b_transaction) != handle->h_transaction &&
	    READ_ONCE(entry->b_next_transaction) != handle->h_transaction)
		goto out;
	/*
	 * There are two reasons for the barrier here:
	 * 1) Make sure to fetch b_bh after we did previous checks so that we
	 * detect when jh went through free, realloc, attach to transaction
	 * while we were checking. Paired with implicit barrier in that path.
	 * 2) So that access to bh done after jrnl_comp_jbd2_write_access_granted()
	 * doesn't get reordered and see inconsistent state of concurrent
	 * do_get_write_access().
	 */
	smp_mb();
	if (unlikely(jh->b_bh != bh ||
		     READ_ONCE(jh->b_jh_entry[ver_tid]) != entry))
		goto out;
	ret = true;
out:
	rcu_read_unlock();
	return ret;
}

/**
 * jrnl_comp_jbd2_journal_get_write_access() - notify intent to modify a buffer
 *				     for metadata (not data) update.
 * @handle: transaction to add buffer modifications to
 * @bh:     bh to be used for metadata writes
 *
 * Returns: error code or 0 on success.
 *
 * In full data journalling mode the buffer may be of type BJ_AsyncData,
 * because we're ``write()ing`` a buffer which is also part of a shared mapping.
 */

#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_get_write_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#else
int jrnl_comp_jbd2_journal_get_write_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#endif
{
	struct jrnl_comp_journal_head *jh;
	jrnl_comp_journal_t *journal;
	int rc;

	if (is_handle_aborted(handle))
		return -EROFS;

	journal = handle->h_transaction->t_journal;
	rc = jrnl_comp_jbd2_check_fs_dev_write_error(journal);
	if (rc) {
		/*
		 * If the fs dev has writeback errors, it may have failed
		 * to async write out metadata buffers in the background.
		 * In this case, we could read old data from disk and write
		 * it out again, which may lead to on-disk filesystem
		 * inconsistency. Aborting journal can avoid it happen.
		 */
		jrnl_comp_jbd2_journal_abort(journal, rc);
		return -EIO;
	}

	if (jrnl_comp_jbd2_write_access_granted(handle, bh, false))
		return 0;

	jh = jrnl_comp_jbd2_journal_add_journal_head(bh);
	/* We do not want to get caught playing with fields which the
	 * log thread also manipulates.  Make sure that the buffer
	 * completes any outstanding IO before proceeding. */
	rc = do_get_write_access(handle, jh, 0);
	jrnl_comp_jbd2_journal_put_journal_head(jh);
	return rc;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_get_write_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_get_write_access(handle, bh);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_WRITE_ACCESS, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_get_write_access(handle, bh);
	ji_emit(ctx, JI_WRITE_ACCESS, false, ret);
	return ret;
}
#endif


/*
 * When the user wants to journal a newly created buffer_head
 * (ie. getblk() returned a new buffer and we are going to populate it
 * manually rather than reading off disk), then we need to keep the
 * buffer_head locked until it has been completely filled with new
 * data.  In this case, we should be able to make the assertion that
 * the bh is not already part of an existing transaction.
 *
 * The buffer should already be locked by the caller by this point.
 * There is no lock ranking violation: it was a newly created,
 * unlocked buffer beforehand. */

/**
 * jrnl_comp_jbd2_journal_get_create_access () - notify intent to use newly created bh
 * @handle: transaction to new buffer to
 * @bh: new buffer.
 *
 * Call this if you create a new bh.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_get_create_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#else
int jrnl_comp_jbd2_journal_get_create_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#endif
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	struct jrnl_comp_journal_head *jh = jrnl_comp_jbd2_journal_add_journal_head(bh);
	int err;
	/* JRNL_COMP_CJFS */
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);
	jrnl_comp_jbd2_wv_invalidate(handle->h_transaction->t_journal,
			   handle->h_transaction->t_tid);

	jrnl_comp_jbd2_debug(5, "jrnl_comp_journal_head %p\n", jh);
	err = -EROFS;
	if (is_handle_aborted(handle))
		goto out;
	journal = transaction->t_journal;
	err = 0;

	JBUFFER_TRACE(jh, "entry");
	/*
	 * The buffer may already belong to this transaction due to pre-zeroing
	 * in the filesystem's new_block code.  It may also be on the previous,
	 * committing transaction's lists, but it HAS to be in Forget state in
	 * that case: the transaction must have deleted the buffer for it to be
	 * reused here.
	 * In the case of file system data inconsistency, for example, if the
	 * block bitmap of a referenced block is not set, it can lead to the
	 * situation where a block being committed is allocated and used again.
	 * As a result, the following condition will not be satisfied, so here
	 * we directly trigger a JBD abort instead of immediately invoking
	 * bugon.
	 */
	spin_lock(&jh->b_state_lock);
	/*
	 * Restore the upstream create-access exclusion for the depth-one
	 * private journal. Its old owner may be in either commit stage, but
	 * must already have left the shadow list. A create caller holds the
	 * buffer lock and must not bypass the lazy direct-source I/O wait by
	 * treating live journal metadata as a newly allocated block.
	 */
	{
		struct b_jh_entry *entry = jh->b_jh_entry[ver_tid];
		bool valid_owner;
		int v;

		spin_lock(&journal->j_list_lock);
		valid_owner = !entry->b_transaction ||
			entry->b_transaction == transaction ||
			(entry->b_jlist == BJ_Forget &&
			 (entry->b_transaction == journal->j_committing_transaction ||
			  entry->b_transaction == journal->j_flushing_transactions));
		/*
		 * Above depth one, an older transaction may own another slot.
		 * The caller is about to overwrite the live buffer without
		 * freezing it, so every other owner must have freed the block
		 * and must not be reading it for journal I/O.
		 */
		for (v = 0; v < JRNL_COMP_CJFS_MAX_VERSIONS; v++) {
			struct b_jh_entry *other = jh->b_jh_entry[v];

			if (v == ver_tid || !other->b_transaction)
				continue;
			if (other->b_transaction == transaction ||
			    other->b_jlist != BJ_Forget ||
			    test_bit(0, &other->b_io_state))
				valid_owner = false;
		}
		if (!valid_owner || entry->b_next_transaction ||
		    test_bit(0, &entry->b_io_state)) {
			err = -EROFS;
			spin_unlock(&journal->j_list_lock);
			spin_unlock(&jh->b_state_lock);
			jrnl_comp_jbd2_journal_abort(journal, err);
			goto out;
		}
		spin_unlock(&journal->j_list_lock);
	}
	if (WARN_ON_ONCE(!buffer_locked(jrnl_comp_jh2bh(jh)))) {
		err = -EINVAL;
		spin_unlock(&jh->b_state_lock);
		jrnl_comp_jbd2_journal_abort(journal, err);
		goto out;
	}
	/* A newly created/reused metadata block needs a complete initializer. */
	jh->b_jh_entry[ver_tid]->b_subblock_tid = transaction->t_tid;
	jh->b_jh_entry[ver_tid]->b_subblock_dirty = ~0ULL;

	/* JRNL_COMP_CJFS */
	if (jh->b_jh_entry[ver_tid]->b_transaction == NULL) {
		/*
		 * Previous jrnl_comp_jbd2_journal_forget() could have left the buffer
		 * with jbddirty bit set because it was being committed. When
		 * the commit finished, we've filed the buffer for
		 * checkpointing and marked it dirty. Now we are reallocating
		 * the buffer so the transaction freeing it must have
		 * committed and so it's safe to clear the dirty bit.
		 */
		clear_buffer_dirty(jrnl_comp_jh2bh(jh));
		/* first access by this transaction */
		jh->b_jh_entry[ver_tid]->b_modified = 0;

		JBUFFER_TRACE(jh, "file as BJ_Reserved");
		spin_lock(&journal->j_list_lock);
		__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Reserved);
		spin_unlock(&journal->j_list_lock);
	} else if (jh->b_jh_entry[ver_tid]->b_transaction != transaction) { /* JRNL_COMP_CJFS */
		/* first access by this transaction */
		jh->b_jh_entry[ver_tid]->b_modified = 0;

		JBUFFER_TRACE(jh, "set next transaction");
		spin_lock(&journal->j_list_lock);
		jh->b_jh_entry[ver_tid]->b_next_transaction = transaction;
		atomic_inc(&jh->b_jh_entry[ver_tid]->b_next_transaction->t_conflict_count);
		atomic_inc(&jh->b_jh_entry[ver_tid]->b_next_transaction->t_pconflict_count);
		jh->b_ver_count++;
		spin_unlock(&journal->j_list_lock);
	}
	spin_unlock(&jh->b_state_lock);

	/*
	 * akpm: I added this.  ext3_alloc_branch can pick up new indirect
	 * blocks which contain freed but then revoked metadata.  We need
	 * to cancel the revoke in case we end up freeing it yet again
	 * and the reallocating as data - this would cause a second revoke,
	 * which hits an assertion error.
	 */
	JBUFFER_TRACE(jh, "cancelling revoke");
	jrnl_comp_jbd2_journal_cancel_revoke(handle, jh);
out:
	jrnl_comp_jbd2_journal_put_journal_head(jh);
	return err;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_get_create_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_get_create_access(handle, bh);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_CREATE_ACCESS, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_get_create_access(handle, bh);
	ji_emit(ctx, JI_CREATE_ACCESS, false, ret);
	return ret;
}
#endif

/**
 * jrnl_comp_jbd2_journal_get_undo_access() -  Notify intent to modify metadata with
 *     non-rewindable consequences
 * @handle: transaction
 * @bh: buffer to undo
 *
 * Sometimes there is a need to distinguish between metadata which has
 * been committed to disk and that which has not.  The ext3fs code uses
 * this for freeing and allocating space, we have to make sure that we
 * do not reuse freed space until the deallocation has been committed,
 * since if we overwrote that space we would make the delete
 * un-rewindable in case of a crash.
 *
 * To deal with that, jrnl_comp_jbd2_journal_get_undo_access requests write access to a
 * buffer for parts of non-rewindable operations such as delete
 * operations on the bitmaps.  The journaling code must keep a copy of
 * the buffer's contents prior to the undo_access call until such time
 * as we know that the buffer has definitely been committed to disk.
 *
 * We never need to know which transaction the committed data is part
 * of, buffers touched here are guaranteed to be dirtied later and so
 * will be committed to a new transaction in due course, at which point
 * we can discard the old committed data pointer.
 *
 * Returns error number or 0 on success.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_get_undo_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#else
int jrnl_comp_jbd2_journal_get_undo_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#endif
{
	int err;
	struct jrnl_comp_journal_head *jh;
	char *committed_data = NULL;
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(handle->h_transaction);

	if (is_handle_aborted(handle))
		return -EROFS;

	if (jrnl_comp_jbd2_write_access_granted(handle, bh, true))
		return 0;


	jh = jrnl_comp_jbd2_journal_add_journal_head(bh);
	JBUFFER_TRACE(jh, "entry");

	/*
	 * Do this first --- it can drop the journal lock, so we want to
	 * make sure that obtaining the committed_data is done
	 * atomically wrt. completion of any outstanding commits.
	 */
	err = do_get_write_access(handle, jh, 1);
	if (err)
		goto out;

repeat:
	if (!jh->b_jh_entry[ver_tid]->b_committed_data)
		committed_data = jrnl_comp_jbd2_alloc(jrnl_comp_jh2bh(jh)->b_size,
					    GFP_NOFS|__GFP_NOFAIL);

	spin_lock(&jh->b_state_lock);
	if (!jh->b_jh_entry[ver_tid]->b_committed_data) {
		/* Copy out the current buffer contents into the
		 * preserved, committed copy. */
		JBUFFER_TRACE(jh, "generate b_committed data");
		if (!committed_data) {
			spin_unlock(&jh->b_state_lock);
			goto repeat;
		}

		jh->b_jh_entry[ver_tid]->b_committed_data = committed_data;
		committed_data = NULL;
		memcpy(jh->b_jh_entry[ver_tid]->b_committed_data, bh->b_data, bh->b_size);
	}
	spin_unlock(&jh->b_state_lock);
out:
	jrnl_comp_jbd2_journal_put_journal_head(jh);
	if (unlikely(committed_data))
		jrnl_comp_jbd2_free(committed_data, bh->b_size);
	return err;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_get_undo_access(jrnl_comp_handle_t *handle, struct buffer_head *bh)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_get_undo_access(handle, bh);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_UNDO_ACCESS, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_get_undo_access(handle, bh);
	ji_emit(ctx, JI_UNDO_ACCESS, false, ret);
	return ret;
}
#endif

/**
 * jrnl_comp_jbd2_journal_set_triggers() - Add triggers for commit writeout
 * @bh: buffer to trigger on
 * @type: struct jrnl_comp_jbd2_buffer_trigger_type containing the trigger(s).
 *
 * Set any triggers on this jrnl_comp_journal_head.  This is always safe, because
 * triggers for a committing buffer will be saved off, and triggers for
 * a running transaction will match the buffer in that transaction.
 *
 * Call with NULL to clear the triggers.
 */
void jrnl_comp_jbd2_journal_set_triggers(struct buffer_head *bh,
			       struct jrnl_comp_jbd2_buffer_trigger_type *type)
{
	struct jrnl_comp_journal_head *jh = jrnl_comp_jbd2_journal_grab_journal_head(bh);
	unsigned int v;

	if (WARN_ON_ONCE(!jh))
		return;
	spin_lock(&jh->b_state_lock);
	jh->b_triggers = type;
	/*
	 * Filesystems install triggers AFTER obtaining write/create access.
	 * Copying b_triggers only when assigning a JRNL_COMP_CJFS slot therefore misses
	 * the first installation (notably the jrnl_comp_ext4 orphan-file checksum).
	 * Access acquisition preserves older metadata before allowing the
	 * caller to modify the live buffer. Update only owners of that live
	 * image; frozen and submitted versions retain their original triggers.
	 */
	for (v = 0; v < JRNL_COMP_CJFS_MAX_VERSIONS; v++) {
		struct b_jh_entry *entry = jh->b_jh_entry[v];

		if (!entry->b_transaction || entry->b_frozen_data ||
		    entry->b_jlist == BJ_Shadow)
			continue;
		entry->b_triggers = type;
		jrnl_comp_jbd2_sb_mark_trigger(&entry->b_subblock_dirty, type);
	}
	spin_unlock(&jh->b_state_lock);
	jrnl_comp_jbd2_journal_put_journal_head(jh);
}

void jrnl_comp_jbd2_buffer_frozen_trigger(struct jrnl_comp_journal_head *jh, void *mapped_data,
				struct jrnl_comp_jbd2_buffer_trigger_type *triggers)
{
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	if (!triggers || !triggers->t_frozen)
		return;

	triggers->t_frozen(triggers, bh, mapped_data, bh->b_size);
}

void jrnl_comp_jbd2_buffer_abort_trigger(struct jrnl_comp_journal_head *jh,
			       struct jrnl_comp_jbd2_buffer_trigger_type *triggers)
{
	if (!triggers || !triggers->t_abort)
		return;

	triggers->t_abort(triggers, jrnl_comp_jh2bh(jh));
}

/**
 * jrnl_comp_jbd2_journal_dirty_metadata() -  mark a buffer as containing dirty metadata
 * @handle: transaction to add buffer to.
 * @bh: buffer to mark
 *
 * mark dirty metadata which needs to be journaled as part of the current
 * transaction.
 *
 * The buffer must have previously had jrnl_comp_jbd2_journal_get_write_access()
 * called so that it has a valid jrnl_comp_journal_head attached to the buffer
 * head.
 *
 * The buffer is placed on the transaction's metadata list and is marked
 * as belonging to the transaction.
 *
 * Returns error number or 0 on success.
 *
 * Special care needs to be taken if the buffer already belongs to the
 * current committing transaction (in which case we should have frozen
 * data present for that commit).  In that case, we don't relink the
 * buffer: that only gets done when the old transaction finally
 * completes its commit.
 */
/*
 * Shadow per-directory shard accounting. With shard_shadow set, every dirty
 * of a handle that carries a directory shard (h_shard, set by the
 * filesystem) is compared with the buffer's last dirtier. Commit behaviour
 * does not change. A hand-off is a dirty by another shard; it is coupled when
 * the previous dirtier's transaction has not committed yet (a per-directory
 * journal would merge or order the two), and coupled at 64 B or 256 B
 * granularity when the two shards' dirty units also overlap. The journal's
 * durable sequence (j_flush_sequence) stands in for the previous shard's own
 * commit.
 */
static bool shard_shadow;
module_param(shard_shadow, bool, 0644);
MODULE_PARM_DESC(shard_shadow, "Count per-directory shard hand-offs of journaled buffers (diagnostic)");

enum { SH_DIRTIES, SH_UNKNOWN, SH_CROSS, SH_HANDOFFS, SH_COUPLED, SH_COUPLED64, SH_COUPLED256, SH_NR };
static atomic_long_t shard_stats[SH_NR];
#define SH_TYPES 16	/* handle types (h_type), for dirties of handles without a shard */
static atomic_long_t shard_unknown_type[SH_TYPES];

static int shard_stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "dirties %ld unknown %ld cross_dir %ld handoffs %ld coupled %ld coupled64 %ld coupled256 %ld\n",
		atomic_long_read(&shard_stats[SH_DIRTIES]), atomic_long_read(&shard_stats[SH_UNKNOWN]),
		atomic_long_read(&shard_stats[SH_CROSS]), atomic_long_read(&shard_stats[SH_HANDOFFS]),
		atomic_long_read(&shard_stats[SH_COUPLED]), atomic_long_read(&shard_stats[SH_COUPLED64]),
		atomic_long_read(&shard_stats[SH_COUPLED256]));
}

static int shard_unknown_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	for (i = 0; i < SH_TYPES; i++)
		n += sysfs_emit_at(buf, n, "%s%ld", i ? " " : "", atomic_long_read(&shard_unknown_type[i]));
	return n + sysfs_emit_at(buf, n, "\n");
}

static const struct kernel_param_ops shard_unknown_ops = { .get = shard_unknown_get };
module_param_cb(shard_unknown_by_type, &shard_unknown_ops, NULL, 0444);
MODULE_PARM_DESC(shard_unknown_by_type, "Dirties of handles without a shard, by handle type 0..15");

static int shard_stats_set(const char *val, const struct kernel_param *kp)
{
	int i;

	for (i = 0; i < SH_NR; i++)
		atomic_long_set(&shard_stats[i], 0);
	for (i = 0; i < SH_TYPES; i++)
		atomic_long_set(&shard_unknown_type[i], 0);
	return 0;
}

static const struct kernel_param_ops shard_stats_ops = {
	.get = shard_stats_get,
	.set = shard_stats_set,	/* any write resets */
};
module_param_cb(shard_stats, &shard_stats_ops, NULL, 0644);
MODULE_PARM_DESC(shard_stats, "Shadow shard counters; write anything to reset");

bool jrnl_comp_jbd2_shard_shadow_enabled(void)
{
	return READ_ONCE(shard_shadow);
}
EXPORT_SYMBOL_GPL(jrnl_comp_jbd2_shard_shadow_enabled);

static void shard_shadow_account(jrnl_comp_handle_t *handle, struct jrnl_comp_journal_head *jh,
				 jrnl_comp_transaction_t *transaction, unsigned int offset,
				 unsigned int length)
{
	jrnl_comp_journal_t *journal = transaction->t_journal;
	unsigned long long mask = 0;
	u32 shard = handle->h_shard;

	if (!shard) {
		atomic_long_inc(&shard_stats[SH_UNKNOWN]);
		atomic_long_inc(&shard_unknown_type[min_t(unsigned int, handle->h_type, SH_TYPES - 1)]);
		return;
	}
	if (jrnl_comp_jbd2_sb_mark(&mask, offset, length))
		mask = ~0ULL;
	atomic_long_inc(&shard_stats[SH_DIRTIES]);
	if (handle->h_shard_cross)
		atomic_long_inc(&shard_stats[SH_CROSS]);
	spin_lock(&jh->b_state_lock);
	if (jh->b_shard && jh->b_shard != shard) {
		atomic_long_inc(&shard_stats[SH_HANDOFFS]);
		/* Durable, not merely handed to the flush stage (pipeline_commit). */
		if (!jrnl_comp_jbd2_transaction_committed(journal, jh->b_shard_tid)) {
			atomic_long_inc(&shard_stats[SH_COUPLED]);
			if (jh->b_shard_mask & mask)
				atomic_long_inc(&shard_stats[SH_COUPLED64]);
			if (jrnl_comp_jbd2_sb_expand(jh->b_shard_mask, 256) &
			    jrnl_comp_jbd2_sb_expand(mask, 256))
				atomic_long_inc(&shard_stats[SH_COUPLED256]);
		}
	}
	if (jh->b_shard == shard && jh->b_shard_tid == transaction->t_tid) {
		jh->b_shard_mask |= mask;
	} else {
		jh->b_shard = shard;
		jh->b_shard_tid = transaction->t_tid;
		jh->b_shard_mask = mask;
	}
	spin_unlock(&jh->b_state_lock);
}

enum dirty_kind { DIRTY_BYTES, DIRTY_BITS, DIRTY_DERIVED };

/*
 * Derive mode: record bits first..first+count-1 (DIRTY_BITS) or the derivable
 * state (DIRTY_DERIVED) in this version, leaving the byte mask alone. Returns
 * false if the transaction does not derive; the caller then marks bytes.
 */
static bool dirty_derive(jrnl_comp_transaction_t *transaction, struct jrnl_comp_journal_head *jh,
			 struct b_jh_entry *entry, struct buffer_head *bh, enum dirty_kind kind,
			 unsigned int first, unsigned int count)
{
	unsigned char *bits = NULL;

	if (kind == DIRTY_BYTES || !transaction->t_subblock_derive)
		return false;
	if (kind == DIRTY_BITS && !READ_ONCE(entry->b_derive_bits))
		bits = kzalloc(bh->b_size, GFP_NOFS | __GFP_NOFAIL);
	spin_lock(&jh->b_state_lock);
	if (bits && !entry->b_derive_bits) {
		entry->b_derive_bits = bits;
		bits = NULL;
	}
	if (entry->b_subblock_tid != transaction->t_tid) {
		entry->b_subblock_tid = transaction->t_tid;
		entry->b_subblock_dirty = 0;
	}
	if (entry->b_derive_tid != transaction->t_tid) {
		if (entry->b_derive_bits && (entry->b_derive_state & JRNL_COMP_JBD2_DERIVE_BITS))
			memset(entry->b_derive_bits, 0, bh->b_size);
		entry->b_derive_tid = transaction->t_tid;
		entry->b_derive_state = 0;
	}
	if (kind == DIRTY_BITS) {
		jrnl_comp_jbd2_sb_touch_bits(entry->b_derive_bits, first, count);
		entry->b_derive_state |= JRNL_COMP_JBD2_DERIVE_BITS;
	} else {
		entry->b_derive_state |= JRNL_COMP_JBD2_DERIVE_UNLOGGED;
	}
	/* A trigger rewrites bytes at commit: those must still be logged. */
	jrnl_comp_jbd2_sb_mark_trigger(&entry->b_subblock_dirty, entry->b_triggers);
	spin_unlock(&jh->b_state_lock);
	kfree(bits);
	return true;
}

/*
 * Closure tracking: this handle's group takes the units (or, for derive-mode
 * bits, the bits) the dirty will log, merging with their previous owners.
 * Derivable bytes are recomputed after replay and join no group. Bytes a
 * commit trigger writes belong to every group that dirties the buffer.
 */
static void closure_own(jrnl_comp_handle_t *handle, struct jrnl_comp_journal_head *jh,
			struct b_jh_entry *entry, struct buffer_head *bh, unsigned int offset,
			unsigned int length, enum dirty_kind kind, unsigned int first,
			unsigned int count)
{
	jrnl_comp_transaction_t *t = handle->h_transaction;
	unsigned int gran = t->t_subblock_granularity;
	bool derive = kind != DIRTY_BYTES && t->t_subblock_derive;
	struct jrnl_comp_jbd2_owner *o = NULL;
	unsigned long long units = 0, trig = 0;
	u32 g = handle->h_group;

	if (!READ_ONCE(entry->b_owner))
		o = kzalloc(sizeof(*o), GFP_NOFS | __GFP_NOFAIL);
	spin_lock(&jh->b_state_lock);
	if (o && !entry->b_owner) {
		entry->b_owner = o;
		o = NULL;
	}
	if (entry->b_owner_tid != t->t_tid) {
		memset(entry->b_owner, 0, sizeof(*entry->b_owner));
		entry->b_owner_tid = t->t_tid;
	}
	if (!derive) {
		if (!gran || jrnl_comp_jbd2_sb_mark(&units, offset, length))
			units = ~0ULL;
		else
			units = jrnl_comp_jbd2_sb_expand(units, gran);
	} else if (kind == DIRTY_BITS) {
		jrnl_comp_closure_own_bits(t, entry->b_owner, first, count, g);
	}
	jrnl_comp_jbd2_sb_mark_trigger(&trig, entry->b_triggers);
	if (trig)
		units |= gran && trig != ~0ULL ? jrnl_comp_jbd2_sb_expand(trig, gran) : ~0ULL;
	if (units)
		jrnl_comp_closure_own_units(t, entry->b_owner, units, g);
	spin_unlock(&jh->b_state_lock);
	kfree(o);
}

static int __jrnl_comp_jbd2_journal_dirty_metadata(jrnl_comp_handle_t *handle, struct buffer_head *bh,
				       unsigned int offset, unsigned int length,
				       enum dirty_kind kind, unsigned int first, unsigned int count)
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal = transaction->t_journal;
	struct jrnl_comp_journal_head *jh;
	int ret = 0;
	/* JRNL_COMP_CJFS */
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);

	if (offset >= bh->b_size || !length || length > bh->b_size - offset)
		return -EINVAL;
	if (kind == DIRTY_BITS && (!count || first >= bh->b_size * 8 ||
				   count > bh->b_size * 8 - first))
		return -EINVAL;
	if (!buffer_jbd(bh))
		return -EUCLEAN;

	/*
	 * We don't grab jh reference here since the buffer must be part
	 * of the running transaction.
	 */
	jh = jrnl_comp_bh2jh(bh);
	jrnl_comp_jbd2_debug(5, "jrnl_comp_journal_head %p\n", jh);
	JBUFFER_TRACE(jh, "entry");

	/*
	 * This and the following assertions are unreliable since we may see jh
	 * in inconsistent state unless we grab bh_state lock. But this is
	 * crucial to catch bugs so let's do a reliable check until the
	 * lockless handling is fully proven.
	 */
	/*
	 * Because there are multiple committing transactions in BarrierFS,
	 * I commented this check code out.
	 * - 2022. 8. 29. Joontaek Oh.
	 */
	/*if (data_race(jh->b_transaction != transaction &&
	    jh->b_next_transaction != transaction)) {
		spin_lock(&jh->b_state_lock);
		if (WARN_ON_ONCE(jh->b_transaction != transaction &&
				 jh->b_next_transaction != transaction)) {
			pr_err("JRNL_COMP_JBD2: %s: assertion failure: b_transaction=%p transaction=%p b_next_transaction=%p\n",
			       journal->j_devname, jh->b_transaction,
			       transaction, jh->b_next_transaction);
			ret = -EINVAL;
			goto out_unlock_bh;
		}
		spin_unlock(&jh->b_state_lock);
	}*/
	/*
	 * Even an already-dirty buffer may acquire new dirty ranges. Union before
	 * the first-dirty fast path; full-buffer callers conservatively dominate.
	 * Payload is not read here: other handles may still update this version.
	 */
	if (transaction->t_subblock_granularity) {
		struct b_jh_entry *entry = jh->b_jh_entry[ver_tid];

		if (!jrnl_comp_jbd2_sb_size_valid(bh->b_size) ||
		    bh->b_size != journal->j_blocksize)
			return -EINVAL;
		if (dirty_derive(transaction, jh, entry, bh, kind, first, count))
			goto marked;
		spin_lock(&jh->b_state_lock);
		if (entry->b_subblock_tid != transaction->t_tid) {
			entry->b_subblock_tid = transaction->t_tid;
			entry->b_subblock_dirty = 0;
		}
		/*
		 * Ranges were validated above; if the bitmap still cannot
		 * represent one, log the whole block rather than nothing.
		 */
		if (jrnl_comp_jbd2_sb_mark(&entry->b_subblock_dirty, offset, length))
			entry->b_subblock_dirty = ~0ULL;
		jrnl_comp_jbd2_sb_mark_trigger(&entry->b_subblock_dirty, entry->b_triggers);
		spin_unlock(&jh->b_state_lock);
	}
marked:
	if (jrnl_comp_closure_tracking(transaction))
		closure_own(handle, jh, jh->b_jh_entry[ver_tid], bh, offset, length, kind,
			    first, count);
	if (READ_ONCE(shard_shadow))
		shard_shadow_account(handle, jh, transaction, offset, length);
	if (jh->b_jh_entry[ver_tid]->b_modified == 1) {
		/* If it's in our transaction it must be in BJ_Metadata list. */
		if (data_race(jh->b_jh_entry[ver_tid]->b_transaction == transaction &&
		    jh->b_jh_entry[ver_tid]->b_jlist != BJ_Metadata)) {
			spin_lock(&jh->b_state_lock);
			if (jh->b_jh_entry[ver_tid]->b_transaction == transaction &&
			    jh->b_jh_entry[ver_tid]->b_jlist != BJ_Metadata)
				pr_err("JRNL_COMP_JBD2: assertion failure: h_type=%u "
				       "h_line_no=%u block_no=%llu jlist=%u\n",
				       handle->h_type, handle->h_line_no,
				       (unsigned long long) bh->b_blocknr,
				       jh->b_jlist);
			J_ASSERT_JH(jh, jh->b_jh_entry[ver_tid]->b_transaction != transaction ||
					jh->b_jh_entry[ver_tid]->b_jlist == BJ_Metadata);
			spin_unlock(&jh->b_state_lock);
		}
		goto out;
	}

	spin_lock(&jh->b_state_lock);

	if (is_handle_aborted(handle)) {
		/*
		 * Check journal aborting with @jh->b_state_lock locked,
		 * since 'jh->b_transaction' could be replaced with
		 * 'jh->b_next_transaction' during old transaction
		 * committing if journal aborted, which may fail
		 * assertion on 'jh->b_frozen_data == NULL'.
		 */
		ret = -EROFS;
		goto out_unlock_bh;
	}

	if (jh->b_jh_entry[ver_tid]->b_modified == 0) {
		/*
		 * This buffer's got modified and becoming part
		 * of the transaction. This needs to be done
		 * once a transaction -bzzz
		 */
		if (WARN_ON_ONCE(jrnl_comp_jbd2_handle_buffer_credits(handle) <= 0)) {
			ret = -ENOSPC;
			goto out_unlock_bh;
		}
		jh->b_jh_entry[ver_tid]->b_modified = 1;
		handle->h_total_credits--;
	}

	/*
	 * fastpath, to avoid expensive locking.  If this buffer is already
	 * on the running transaction's metadata list there is nothing to do.
	 * Nobody can take it off again because there is a handle open.
	 * I _think_ we're OK here with SMP barriers - a mistaken decision will
	 * result in this test being false, so we go in and take the locks.
	 */
	if (jh->b_jh_entry[ver_tid]->b_transaction == transaction
			&& jh->b_jh_entry[ver_tid]->b_jlist == BJ_Metadata) {
		JBUFFER_TRACE(jh, "fastpath");
		if (unlikely(jh->b_jh_entry[ver_tid]->b_transaction !=
			     journal->j_running_transaction)) {
			printk(KERN_ERR "JRNL_COMP_JBD2: %s: "
			       "jh->b_transaction (%llu, %p, %u) != "
			       "journal->j_running_transaction (%p, %u)\n",
			       journal->j_devname,
			       (unsigned long long) bh->b_blocknr,
			       jh->b_transaction,
			       jh->b_transaction ? jh->b_transaction->t_tid : 0,
			       journal->j_running_transaction,
			       journal->j_running_transaction ?
			       journal->j_running_transaction->t_tid : 0);
			ret = -EINVAL;
		}
		goto out_unlock_bh;
	}

	set_buffer_jbddirty(bh);

	/*
	 * Metadata already on the current transaction list doesn't
	 * need to be filed.  Metadata on another transaction's list must
	 * be committing, and will be refiled once the commit completes:
	 * leave it alone for now.
	 */
	if (jh->b_jh_entry[ver_tid]->b_transaction != transaction) {
		JBUFFER_TRACE(jh, "already on other transaction");
		/*
		 * Because there are multiple committing transactions in BarrierFS,
		 * I commented this check code out.
		 * - 2022. 8. 29. Joontaek Oh.
		 */
		/*if (unlikely(((jh->b_transaction !=
			       journal->j_committing_transaction) &&
			      (jh->b_transaction !=
			       journal->j_flushing_transactions)) ||
			     (jh->b_next_transaction != transaction))) {
			printk(KERN_ERR "jrnl_comp_jbd2_journal_dirty_metadata: %s: "
			       "bad jh for block %llu: "
			       "transaction (%p, %u), "
			       "jh->b_transaction (%p, %u), "
			       "jh->b_next_transaction (%p, %u), jlist %u\n",
			       journal->j_devname,
			       (unsigned long long) bh->b_blocknr,
			       transaction, transaction->t_tid,
			       jh->b_transaction,
			       jh->b_transaction ?
			       jh->b_transaction->t_tid : 0,
			       jh->b_next_transaction,
			       jh->b_next_transaction ?
			       jh->b_next_transaction->t_tid : 0,
			       jh->b_jlist);
			WARN_ON(1);
			ret = -EINVAL;
		}*/
		/* And this case is illegal: we can't reuse another
		 * transaction's data buffer, ever. */
		goto out_unlock_bh;
	}

	/* That test should have eliminated the following case: */
	J_ASSERT_JH(jh, jh->b_jh_entry[ver_tid]->b_frozen_data == NULL);

	JBUFFER_TRACE(jh, "file as BJ_Metadata");
	spin_lock(&journal->j_list_lock);
	__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Metadata);
	spin_unlock(&journal->j_list_lock);
out_unlock_bh:
	spin_unlock(&jh->b_state_lock);
out:
	JBUFFER_TRACE(jh, "exit");
	return ret;
}
/**
 * jrnl_comp_jbd2_journal_dirty_metadata_range - conservatively mark a byte write-set
 * @handle: active handle protecting the transaction lifetime
 * @bh: buffer previously acquired with journal write/create access
 * @offset: first possibly modified byte
 * @length: number of possibly modified bytes, including checksums
 *
 * Callers must cover all their modifications under the same filesystem locking
 * rules as jrnl_comp_jbd2_journal_dirty_metadata(). This does not snapshot source bytes.
 */
int jrnl_comp_jbd2_journal_dirty_metadata_range(jrnl_comp_handle_t *handle, struct buffer_head *bh,
				      unsigned int offset, unsigned int length)
{
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return __jrnl_comp_jbd2_journal_dirty_metadata(handle, bh, offset, length,
							       DIRTY_BYTES, 0, 0);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_DIRTY, true, 0);
	ret = __jrnl_comp_jbd2_journal_dirty_metadata(handle, bh, offset, length,
						      DIRTY_BYTES, 0, 0);
	ji_emit(ctx, JI_DIRTY, false, ret);
	return ret;
#else
	return __jrnl_comp_jbd2_journal_dirty_metadata(handle, bh, offset, length,
						       DIRTY_BYTES, 0, 0);
#endif
}

/**
 * jrnl_comp_jbd2_journal_dirty_bits - mark changed bits of a bitmap block
 * @handle: active handle
 * @bh: buffer acquired with journal write access
 * @first: first changed bit (ext4 little-endian bit order)
 * @count: number of changed bits
 *
 * With SUBBLOCK_DERIVE the commit logs the committed value of exactly these
 * bits (a bit record); otherwise the bytes holding them. Any checksum of the
 * block kept elsewhere must be recomputed by the filesystem's j_derive_replay.
 */
int jrnl_comp_jbd2_journal_dirty_bits(jrnl_comp_handle_t *handle, struct buffer_head *bh,
				      unsigned int first, unsigned int count)
{
	if (!count || first >= bh->b_size * 8 || count > bh->b_size * 8 - first)
		return -EINVAL;
	return __jrnl_comp_jbd2_journal_dirty_metadata(handle, bh, first / 8,
			(first + count - 1) / 8 - first / 8 + 1, DIRTY_BITS, first, count);
}

/**
 * jrnl_comp_jbd2_journal_dirty_derived - mark bytes recomputed after replay
 * @handle: active handle
 * @bh: buffer acquired with journal write access
 * @offset: first modified byte
 * @length: modified bytes
 *
 * With SUBBLOCK_DERIVE these bytes are not logged: the filesystem's
 * j_derive_replay recomputes them from replayed blocks. The buffer still
 * belongs to the transaction for checkpointing. Otherwise the bytes are logged.
 */
int jrnl_comp_jbd2_journal_dirty_derived(jrnl_comp_handle_t *handle, struct buffer_head *bh,
					 unsigned int offset, unsigned int length)
{
	return __jrnl_comp_jbd2_journal_dirty_metadata(handle, bh, offset, length,
						       DIRTY_DERIVED, 0, 0);
}

int jrnl_comp_jbd2_journal_dirty_metadata(jrnl_comp_handle_t *handle, struct buffer_head *bh)
{
	return jrnl_comp_jbd2_journal_dirty_metadata_range(handle, bh, 0, bh->b_size);
}

/**
 * jrnl_comp_jbd2_journal_forget() - bforget() for potentially-journaled buffers.
 * @handle: transaction handle
 * @bh:     bh to 'forget'
 *
 * We can only do the bforget if there are no commits pending against the
 * buffer.  If the buffer is dirty in the current running transaction we
 * can safely unlink it.
 *
 * bh may not be a journalled buffer at all - it may be a non-JBD
 * buffer which came off the hashtable.  Check for this.
 *
 * Decrements bh->b_count by one.
 *
 * Allow this call even if the handle has aborted --- it may be part of
 * the caller's cleanup after an abort.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_forget(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#else
int jrnl_comp_jbd2_journal_forget(jrnl_comp_handle_t *handle, struct buffer_head *bh)
#endif
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	struct jrnl_comp_journal_head *jh;
	int drop_reserve = 0;
	int err = 0;
	int was_modified = 0;
	int wait_for_writeback = 0;
	int abort_journal = 0;
	/* JRNL_COMP_CJFS */
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);
	jrnl_comp_jbd2_wv_invalidate(handle->h_transaction->t_journal,
			   handle->h_transaction->t_tid);

	if (is_handle_aborted(handle))
		return -EROFS;
	journal = transaction->t_journal;

	BUFFER_TRACE(bh, "entry");

	jh = jrnl_comp_jbd2_journal_grab_journal_head(bh);

	if (!jh) {
		__bforget(bh);
		return 0;
	}

	spin_lock(&jh->b_state_lock);

	/* Critical error: attempting to delete a bitmap buffer, maybe?
	 * Don't do any jbd operations, and return an error. */
	if (!J_EXPECT_JH(jh, !jh->b_jh_entry[ver_tid]->b_committed_data,
			 "inconsistent data on disk")) {
		err = -EIO;
		goto drop;
	}

	/* keep track of whether or not this transaction modified us */
	was_modified = jh->b_jh_entry[ver_tid]->b_modified;

	/*
	 * The buffer's going from the transaction, we must drop
	 * all references -bzzz
	 */
	jh->b_jh_entry[ver_tid]->b_modified = 0;

	if (jh->b_jh_entry[ver_tid]->b_transaction == transaction) {
		J_ASSERT_JH(jh, !jh->b_jh_entry[ver_tid]->b_frozen_data);

		/* If we are forgetting a buffer which is already part
		 * of this transaction, then we can just drop it from
		 * the transaction immediately. */
		clear_buffer_dirty(bh);
		if (jh->b_ver_count == 1)
			clear_buffer_jbddirty(bh);
		else
			set_buffer_freed(bh);

		JBUFFER_TRACE(jh, "belongs to current transaction: unfile");

		/*
		 * we only want to drop a reference if this transaction
		 * modified the buffer
		 */
		if (was_modified)
			drop_reserve = 1;

		/*
		 * We are no longer going to journal this buffer.
		 * However, the commit of this transaction is still
		 * important to the buffer: the delete that we are now
		 * processing might obsolete an old log entry, so by
		 * committing, we can satisfy the buffer's checkpoint.
		 *
		 * So, if we have a checkpoint on the buffer, we should
		 * now refile the buffer on our BJ_Forget list so that
		 * we know to remove the checkpoint after we commit.
		 */

		spin_lock(&journal->j_list_lock);
		if (jh->b_cp_transaction || jh->b_ver_count > 1) {
			__jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(jh, ver_tid);
			__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Forget);

		} else {
			__jrnl_comp_jbd2_journal_unfile_buffer_entry(jh, ver_tid);
			jrnl_comp_jbd2_journal_put_journal_head(jh);
		}
		spin_unlock(&journal->j_list_lock);
	} else if (jh->b_jh_entry[ver_tid]->b_transaction) {
		//J_ASSERT_JH(jh, ((jh->b_jh_entry[ver_tid]->b_transaction ==
		//		 journal->j_committing_transaction)) ||
		//               (jh->b_jh_entry[ver_tid]->b_transaction ==
		//                 journal->j_flushing_transactions));
		/* However, if the buffer is still owned by a prior
		 * (committing) transaction, we can't drop it yet... */
		JBUFFER_TRACE(jh, "belongs to older transaction");
		/* ... but we CAN drop it from the new transaction through
		 * marking the buffer as freed and set j_next_transaction to
		 * the new transaction, so that not only the commit code
		 * knows it should clear dirty bits when it is done with the
		 * buffer, but also the buffer can be checkpointed only
		 * after the new transaction commits. */

		set_buffer_freed(bh);


		if (!jh->b_jh_entry[ver_tid]->b_next_transaction) {
			spin_lock(&journal->j_list_lock);
			jh->b_jh_entry[ver_tid]->b_next_transaction = transaction;
			jh->b_ver_count++;
			atomic_inc(&jh->b_jh_entry[ver_tid]
					->b_next_transaction->t_conflict_count);
			atomic_inc(&jh->b_jh_entry[ver_tid]
					->b_next_transaction->t_pconflict_count);
			spin_unlock(&journal->j_list_lock);
		} else {
			J_ASSERT(jh->b_jh_entry[ver_tid]->b_next_transaction
					== transaction);

			/*
			 * only drop a reference if this transaction modified
			 * the buffer
			 */
			if (was_modified)
				drop_reserve = 1;
		}
	} else {
		/*
		 * Finally, if the buffer is not belongs to any
		 * transaction, we can just drop it now if it has no
		 * checkpoint.
		 */
		spin_lock(&journal->j_list_lock);
		if (jh->b_ver_count) {
			/* Pin older versions until this deletion is durable. */
			set_buffer_freed(bh);
			clear_buffer_dirty(bh);
			__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Forget);
			spin_unlock(&journal->j_list_lock);
			goto drop;
		}
		if (!jh->b_cp_transaction) {
			JBUFFER_TRACE(jh, "belongs to none transaction");
			spin_unlock(&journal->j_list_lock);
			goto drop;
		}

		/*
		 * Otherwise, if the buffer has been written to disk,
		 * it is safe to remove the checkpoint and drop it.
		 */
		if (jrnl_comp_jbd2_journal_try_remove_checkpoint(jh) >= 0) {
			spin_unlock(&journal->j_list_lock);
			goto drop;
		}

		/*
		 * The buffer has not yet been written to disk. We should
		 * either clear the buffer or ensure that the ongoing I/O
		 * is completed, and attach this buffer to current
		 * transaction so that the buffer can be checkpointed only
		 * after the current transaction commits.
		 */
		clear_buffer_dirty(bh);
		wait_for_writeback = 1;
		__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Forget);
		spin_unlock(&journal->j_list_lock);
	}
drop:
	__brelse(bh);
	spin_unlock(&jh->b_state_lock);
	if (abort_journal)
		jrnl_comp_jbd2_journal_abort(journal, err);
	if (wait_for_writeback)
		ji_wait(journal, transaction->t_tid, JI_FORGET_IO, bh,
			wait_on_buffer(bh));
	jrnl_comp_jbd2_journal_put_journal_head(jh);
	if (drop_reserve) {
		/* no need to reserve log space for this block -bzzz */
		handle->h_total_credits++;
	}
	return err;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_forget(jrnl_comp_handle_t *handle, struct buffer_head *bh)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_forget(handle, bh);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_FORGET, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_forget(handle, bh);
	ji_emit(ctx, JI_FORGET, false, ret);
	return ret;
}
#endif

/**
 * jrnl_comp_jbd2_journal_stop() - complete a transaction
 * @handle: transaction to complete.
 *
 * All done for a particular handle.
 *
 * There is not much action needed here.  We just return any remaining
 * buffer credits to the transaction and remove the handle.  The only
 * complication is that we need to start a commit operation if the
 * filesystem is marked for synchronous update.
 *
 * jrnl_comp_jbd2_journal_stop itself will not usually return an error, but it may
 * do so in unusual circumstances.  In particular, expect it to
 * return -EIO if a jrnl_comp_jbd2_journal_abort has been executed since the
 * transaction began.
 */
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
static int ji_impl_jrnl_comp_jbd2_journal_stop(jrnl_comp_handle_t *handle)
#else
int jrnl_comp_jbd2_journal_stop(jrnl_comp_handle_t *handle)
#endif
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	int err = 0, wait_for_commit = 0;
	jrnl_comp_tid_t tid;
	pid_t pid;

	if (--handle->h_ref > 0) {
		jrnl_comp_jbd2_debug(4, "h_ref %d -> %d\n", handle->h_ref + 1,
						 handle->h_ref);
		if (is_handle_aborted(handle))
			return -EIO;
		return 0;
	}
	if (!transaction) {
		/*
		 * Handle is already detached from the transaction so there is
		 * nothing to do other than free the handle.
		 */
		memalloc_nofs_restore(handle->saved_alloc_context);
		goto free_and_exit;
	}
	journal = transaction->t_journal;
	tid = transaction->t_tid;

	if (is_handle_aborted(handle))
		err = -EIO;

	jrnl_comp_jbd2_debug(4, "Handle %p going down\n", handle);
	trace_jrnl_comp_jbd2_handle_stats(journal->j_fs_dev->bd_dev,
				tid, handle->h_type, handle->h_line_no,
				jiffies - handle->h_start_jiffies,
				handle->h_sync, handle->h_requested_credits,
				(handle->h_requested_credits -
				 handle->h_total_credits));

	/*
	 * Implement synchronous transaction batching.  If the handle
	 * was synchronous, don't force a commit immediately.  Let's
	 * yield and let another thread piggyback onto this
	 * transaction.  Keep doing that while new threads continue to
	 * arrive.  It doesn't cost much - we're about to run a commit
	 * and sleep on IO anyway.  Speeds up many-threaded, many-dir
	 * operations by 30x or more...
	 *
	 * We try and optimize the sleep time against what the
	 * underlying disk can do, instead of having a static sleep
	 * time.  This is useful for the case where our storage is so
	 * fast that it is more optimal to go ahead and force a flush
	 * and wait for the transaction to be committed than it is to
	 * wait for an arbitrary amount of time for new writers to
	 * join the transaction.  We achieve this by measuring how
	 * long it takes to commit a transaction, and compare it with
	 * how long this transaction has been running, and if run time
	 * < commit time then we sleep for the delta and commit.  This
	 * greatly helps super fast disks that would see slowdowns as
	 * more threads started doing fsyncs.
	 *
	 * But don't do this if this process was the most recent one
	 * to perform a synchronous write.  We do this to detect the
	 * case where a single process is doing a stream of sync
	 * writes.  No point in waiting for joiners in that case.
	 *
	 * Setting max_batch_time to 0 disables this completely.
	 */
	pid = current->pid;
	if (handle->h_sync && journal->j_last_sync_writer != pid &&
	    journal->j_max_batch_time) {
		u64 commit_time, trans_time;

		journal->j_last_sync_writer = pid;

		read_lock(&journal->j_state_lock);
		commit_time = journal->j_average_commit_time;
		read_unlock(&journal->j_state_lock);

		trans_time = ktime_to_ns(ktime_sub(ktime_get(),
						   transaction->t_start_time));

		commit_time = max_t(u64, commit_time,
				    1000*journal->j_min_batch_time);
		commit_time = min_t(u64, commit_time,
				    1000*journal->j_max_batch_time);

		if (trans_time < commit_time) {
			ktime_t expires = ktime_add_ns(ktime_get(),
						       commit_time);
			set_current_state(TASK_UNINTERRUPTIBLE);
			ji_wait(journal, tid, JI_SYNC_BATCH, handle,
				schedule_hrtimeout(&expires, HRTIMER_MODE_ABS));
		}
	}

	if (handle->h_sync)
		transaction->t_synchronous_commit = 1;

	/*
	 * If the handle is marked SYNC, we need to set another commit
	 * going!  We also want to force a commit if the transaction is too
	 * old now.
	 */
	if (handle->h_sync ||
	    time_after_eq(jiffies, transaction->t_expires)) {
		/* Do this even for aborted journals: an abort still
		 * completes the commit thread, it just doesn't write
		 * anything to disk. */

		jrnl_comp_jbd2_debug(2, "transaction too old, requesting commit for "
					"handle %p\n", handle);
		/* This is non-blocking */
		jrnl_comp_jbd2_log_start_commit(journal, tid);

		/*
		 * Special case: JRNL_COMP_JBD2_SYNC synchronous updates require us
		 * to wait for the commit to complete.
		 */
		if (handle->h_sync && !(current->flags & PF_MEMALLOC))
			wait_for_commit = 1;
	}

	/*
	 * Once stop_this_handle() drops t_updates, the transaction could start
	 * committing on us and eventually disappear.  So we must not
	 * dereference transaction pointer again after calling
	 * stop_this_handle().
	 */
	stop_this_handle(handle);

	if (wait_for_commit)
		err = jrnl_comp_jbd2_log_wait_commit(journal, tid);

free_and_exit:
	if (handle->h_rsv_handle)
		jrnl_comp_jbd2_free_handle(handle->h_rsv_handle);
	jrnl_comp_jbd2_free_handle(handle);
	return err;
}
#ifdef CONFIG_JRNL_COMP_JBD2_INTERVAL_DIAG
int jrnl_comp_jbd2_journal_stop(jrnl_comp_handle_t *handle)
{
	struct jrnl_comp_jbd2_interval_ctx ctx;
	int ret;

	if (!trace_jrnl_comp_jbd2_interval_enabled())
		return ji_impl_jrnl_comp_jbd2_journal_stop(handle);
	ctx = ji_handle(handle);
	ji_emit(ctx, JI_STOP, true, 0);
	ret = ji_impl_jrnl_comp_jbd2_journal_stop(handle);
	ji_emit(ctx, JI_STOP, false, ret);
	return ret;
}
#endif

/*
 *
 * List management code snippets: various functions for manipulating the
 * transaction buffer lists.
 *
 */

/*
 * Append a buffer to a transaction list, given the transaction's list head
 * pointer.
 *
 * j_list_lock is held.
 *
 * jh->b_state_lock is held.
 */

static inline void
__blist_add_buffer(struct jrnl_comp_journal_head **list, struct jrnl_comp_journal_head *jh)
{
	if (!*list) {
		jh->b_tnext = jh->b_tprev = jh;
		*list = jh;
	} else {
		/* Insert at the tail of the list to preserve order */
		struct jrnl_comp_journal_head *first = *list, *last = first->b_tprev;
		jh->b_tprev = last;
		jh->b_tnext = first;
		last->b_tnext = first->b_tprev = jh;
	}
}

/* JRNL_COMP_CJFS */
static inline void
__blist_add_buffer_entry(struct jrnl_comp_journal_head **list, struct jrnl_comp_journal_head *jh, int tid)
{
	struct jrnl_comp_journal_head *first;
	struct jrnl_comp_journal_head *last;

	if (!*list) {
		jh->b_jh_entry[tid]->b_tnext = jh->b_jh_entry[tid]->b_tprev = jh;
		*list = jh;
	} else {
		first = *list;
		last = first->b_jh_entry[tid]->b_tprev;
		/* Insert at the tail of the list to preserve order */
		jh->b_jh_entry[tid]->b_tprev = last;
		jh->b_jh_entry[tid]->b_tnext = first;
		last->b_jh_entry[tid]->b_tnext = first->b_jh_entry[tid]->b_tprev = jh;
	}
}

/*
 * Remove a buffer from a transaction list, given the transaction's list
 * head pointer.
 *
 * Called with j_list_lock held, and the journal may not be locked.
 *
 * jh->b_state_lock is held.
 */

static inline void
__blist_del_buffer(struct jrnl_comp_journal_head **list, struct jrnl_comp_journal_head *jh)
{
	if (*list == jh) {
		*list = jh->b_tnext;
		if (*list == jh)
			*list = NULL;
	}
	jh->b_tprev->b_tnext = jh->b_tnext;
	jh->b_tnext->b_tprev = jh->b_tprev;
}

/* JRNL_COMP_CJFS */
static inline void
__blist_del_buffer_entry(struct jrnl_comp_journal_head **list, struct jrnl_comp_journal_head *jh, int tid)
{
	struct jrnl_comp_journal_head *next = jh->b_jh_entry[tid]->b_tnext;
	struct jrnl_comp_journal_head *prev = jh->b_jh_entry[tid]->b_tprev;

	if (*list == jh) {
		*list = jh->b_jh_entry[tid]->b_tnext;
		if (*list == jh)
			*list = NULL;
	}
	prev->b_jh_entry[tid]->b_tnext = next;
	next->b_jh_entry[tid]->b_tprev = prev;
}

/*
 * Remove a buffer from the appropriate transaction list.
 *
 * Note that this function can *change* the value of
 * bh->b_transaction->t_buffers, t_forget, t_shadow_list, t_log_list or
 * t_reserved_list.  If the caller is holding onto a copy of one of these
 * pointers, it could go bad.  Generally the caller needs to re-read the
 * pointer from the jrnl_comp_transaction_t.
 *
 * Called under j_list_lock.
 */
static void __jrnl_comp_jbd2_journal_temp_unlink_buffer(struct jrnl_comp_journal_head *jh)
{
	struct jrnl_comp_journal_head **list = NULL;
	jrnl_comp_transaction_t *transaction;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	lockdep_assert_held(&jh->b_state_lock);
	transaction = jh->b_transaction;
	if (transaction)
		assert_spin_locked(&transaction->t_journal->j_list_lock);

	J_ASSERT_JH(jh, jh->b_jlist < BJ_Types);
	if (jh->b_jlist != BJ_None)
		J_ASSERT_JH(jh, transaction != NULL);

	switch (jh->b_jlist) {
	case BJ_None:
		return;
	case BJ_Metadata:
		transaction->t_nr_buffers--;
		J_ASSERT_JH(jh, transaction->t_nr_buffers >= 0);
		list = &transaction->t_buffers;
		break;
	case BJ_Forget:
		list = &transaction->t_forget;
		break;
	case BJ_Shadow:
		list = &transaction->t_shadow_list;
		break;
	case BJ_Reserved:
		list = &transaction->t_reserved_list;
		break;
	}

	__blist_del_buffer(list, jh);
	jh->b_jlist = BJ_None;
	if (transaction && is_journal_aborted(transaction->t_journal))
		clear_buffer_jbddirty(bh);
	else if (test_clear_buffer_jbddirty(bh))
		mark_buffer_dirty(bh);	/* Expose it to the VM */
}

/* JRNL_COMP_CJFS */
static void __jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(struct jrnl_comp_journal_head *jh, int tid)
{
	struct jrnl_comp_journal_head **list = NULL;
	jrnl_comp_transaction_t *transaction;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	lockdep_assert_held(&jh->b_state_lock);
	transaction = jh->b_jh_entry[tid]->b_transaction;
	if (transaction)
		assert_spin_locked(&transaction->t_journal->j_list_lock);

	J_ASSERT_JH(jh, jh->b_jh_entry[tid]->b_jlist < BJ_Types);
	if (jh->b_jh_entry[tid]->b_jlist != BJ_None)
		J_ASSERT_JH(jh, transaction != NULL);

	switch (jh->b_jh_entry[tid]->b_jlist) {
	case BJ_None:
		return;
	case BJ_Metadata:
		transaction->t_nr_buffers--;
		J_ASSERT_JH(jh, transaction->t_nr_buffers >= 0);
		list = &transaction->t_buffers;
		break;
	case BJ_Forget:
		list = &transaction->t_forget;
		break;
	case BJ_Shadow:
		list = &transaction->t_shadow_list;
		break;
	case BJ_Reserved:
		list = &transaction->t_reserved_list;
		break;
	}

	__blist_del_buffer_entry(list, jh, tid);

	jh->b_jh_entry[tid]->b_jlist = BJ_None;
	if (transaction && is_journal_aborted(transaction->t_journal))
		clear_buffer_jbddirty(bh);
	else if (jh->b_ver_count == 1 && test_clear_buffer_jbddirty(bh))
		mark_buffer_dirty(bh);	/* Expose it to the VM */
}

/*
 * Remove buffer from all transactions. The caller is responsible for dropping
 * the jh reference that belonged to the transaction.
 *
 * Called with bh_state lock and j_list_lock
 */
static void __jrnl_comp_jbd2_journal_unfile_buffer(struct jrnl_comp_journal_head *jh)
{
	J_ASSERT_JH(jh, jh->b_transaction != NULL);
	J_ASSERT_JH(jh, jh->b_next_transaction == NULL);

	__jrnl_comp_jbd2_journal_temp_unlink_buffer(jh);
	jh->b_transaction = NULL;
}

/* JRNL_COMP_CJFS */
static void __jrnl_comp_jbd2_journal_unfile_buffer_entry(struct jrnl_comp_journal_head *jh, int tid)
{
	J_ASSERT_JH(jh, jh->b_jh_entry[tid]->b_transaction != NULL);
	J_ASSERT_JH(jh, jh->b_jh_entry[tid]->b_next_transaction == NULL);

	__jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(jh, tid);
	jh->b_jh_entry[tid]->b_transaction = NULL;
	jh->b_ver_count--;
}

void jrnl_comp_jbd2_journal_unfile_buffer_entry(jrnl_comp_journal_t *journal, struct jrnl_comp_journal_head *jh, int tid)
{
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	/* Get reference so that buffer cannot be freed before we unlock it */
	get_bh(bh);
	spin_lock(&jh->b_state_lock);
	spin_lock(&journal->j_list_lock);
	__jrnl_comp_jbd2_journal_unfile_buffer_entry(jh, tid);
	spin_unlock(&journal->j_list_lock);
	spin_unlock(&jh->b_state_lock);
	jrnl_comp_jbd2_journal_put_journal_head(jh);
	__brelse(bh);
}

/**
 * jrnl_comp_jbd2_journal_try_to_free_buffers() - try to free page buffers.
 * @journal: journal for operation
 * @folio: Folio to detach data from.
 *
 * For all the buffers on this page,
 * if they are fully written out ordered data, move them onto BUF_CLEAN
 * so try_to_free_buffers() can reap them.
 *
 * This function returns non-zero if we wish try_to_free_buffers()
 * to be called. We do this if the page is releasable by try_to_free_buffers().
 * We also do it if the page has locked or dirty buffers and the caller wants
 * us to perform sync or async writeout.
 *
 * This complicates JBD locking somewhat.  We aren't protected by the
 * BKL here.  We wish to remove the buffer from its committing or
 * running transaction's ->t_datalist via __jrnl_comp_jbd2_journal_unfile_buffer.
 *
 * This may *change* the value of jrnl_comp_transaction_t->t_datalist, so anyone
 * who looks at t_datalist needs to lock against this function.
 *
 * Even worse, someone may be doing a jrnl_comp_jbd2_journal_dirty_data on this
 * buffer.  So we need to lock against that.  jrnl_comp_jbd2_journal_dirty_data()
 * will come out of the lock with the buffer dirty, which makes it
 * ineligible for release here.
 *
 * Who else is affected by this?  hmm...  Really the only contender
 * is do_get_write_access() - it could be looking at the buffer while
 * journal_try_to_free_buffer() is changing its state.  But that
 * cannot happen because we never reallocate freed data as metadata
 * while the data is part of a transaction.  Yes?
 *
 * Return false on failure, true on success
 */
bool jrnl_comp_jbd2_journal_try_to_free_buffers(jrnl_comp_journal_t *journal, struct folio *folio)
{
	struct buffer_head *head;
	struct buffer_head *bh;
	bool ret = false;

	if (WARN_ON_ONCE(!folio_test_locked(folio)))
		return false;

	head = folio_buffers(folio);
	bh = head;
	do {
		struct jrnl_comp_journal_head *jh;

		/*
		 * We take our own ref against the jrnl_comp_journal_head here to avoid
		 * having to add tons of locking around each instance of
		 * jrnl_comp_jbd2_journal_put_journal_head().
		 */
		jh = jrnl_comp_jbd2_journal_grab_journal_head(bh);
		if (!jh)
			continue;

		spin_lock(&jh->b_state_lock);
		if (!jrnl_comp_jbd2_jh_latest_transaction(jh)) {
			spin_lock(&journal->j_list_lock);
			/* Remove written-back checkpointed metadata buffer */
			if (jh->b_cp_transaction != NULL)
				jrnl_comp_jbd2_journal_try_remove_checkpoint(jh);
			spin_unlock(&journal->j_list_lock);
		}
		spin_unlock(&jh->b_state_lock);
		jrnl_comp_jbd2_journal_put_journal_head(jh);
		if (buffer_jbd(bh))
			goto busy;
	} while ((bh = bh->b_this_page) != head);

	ret = try_to_free_buffers(folio);
busy:
	return ret;
}

/*
 * This buffer is no longer needed.  If it is on an older transaction's
 * checkpoint list we need to record it on this transaction's forget list
 * to pin this buffer (and hence its checkpointing transaction) down until
 * this transaction commits.  If the buffer isn't on a checkpoint list, we
 * release it.
 * Returns non-zero if JBD no longer has an interest in the buffer.
 *
 * Called under j_list_lock.
 *
 * Called under jh->b_state_lock.
 */
static int __dispose_buffer(struct jrnl_comp_journal_head *jh, jrnl_comp_transaction_t *transaction)
{
	int may_free = 1;
	int ver = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	if (jh->b_cp_transaction) {
		JBUFFER_TRACE(jh, "on running+cp transaction");
		__jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(jh, ver);
		/*
		 * We don't want to write the buffer anymore, clear the
		 * bit so that we don't confuse checks in
		 * __jrnl_comp_jbd2_journal_file_buffer
		 */
		clear_buffer_dirty(bh);
		__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, BJ_Forget);
		may_free = 0;
	} else {
		JBUFFER_TRACE(jh, "on running transaction");
		__jrnl_comp_jbd2_journal_unfile_buffer_entry(jh, ver);
		jrnl_comp_jbd2_journal_put_journal_head(jh);
	}
	return may_free;
}

/*
 * jrnl_comp_jbd2_journal_invalidate_folio
 *
 * This code is tricky.  It has a number of cases to deal with.
 *
 * There are two invariants which this code relies on:
 *
 * i_size must be updated on disk before we start calling invalidate_folio
 * on the data.
 *
 *  This is done in ext3 by defining an ext3_setattr method which
 *  updates i_size before truncate gets going.  By maintaining this
 *  invariant, we can be sure that it is safe to throw away any buffers
 *  attached to the current transaction: once the transaction commits,
 *  we know that the data will not be needed.
 *
 *  Note however that we can *not* throw away data belonging to the
 *  previous, committing transaction!
 *
 * Any disk blocks which *are* part of the previous, committing
 * transaction (and which therefore cannot be discarded immediately) are
 * not going to be reused in the new running transaction
 *
 *  The bitmap committed_data images guarantee this: any block which is
 *  allocated in one transaction and removed in the next will be marked
 *  as in-use in the committed_data bitmap, so cannot be reused until
 *  the next transaction to delete the block commits.  This means that
 *  leaving committing buffers dirty is quite safe: the disk blocks
 *  cannot be reallocated to a different file and so buffer aliasing is
 *  not possible.
 *
 *
 * The above applies mainly to ordered data mode.  In writeback mode we
 * don't make guarantees about the order in which data hits disk --- in
 * particular we don't guarantee that new dirty data is flushed before
 * transaction commit --- so it is always safe just to discard data
 * immediately in that mode.  --sct
 */

/*
 * The journal_unmap_buffer helper function returns zero if the buffer
 * concerned remains pinned as an anonymous buffer belonging to an older
 * transaction.
 *
 * We're outside-transaction here.  Either or both of j_running_transaction
 * and j_committing_transaction may be NULL.
 */
/* JRNL_COMP_CJFS, Sorry... -swon */
static int journal_unmap_buffer(jrnl_comp_journal_t *journal, struct buffer_head *bh,
				int partial_page)
{
	jrnl_comp_transaction_t *transaction;
	struct jrnl_comp_journal_head *jh;
	int may_free = 1;
	int ver;

	BUFFER_TRACE(bh, "entry");

	/*
	 * It is safe to proceed here without the j_list_lock because the
	 * buffers cannot be stolen by try_to_free_buffers as long as we are
	 * holding the page lock. --sct
	 */

	jh = jrnl_comp_jbd2_journal_grab_journal_head(bh);
	if (!jh)
		goto zap_buffer_unlocked;

	/* OK, we have data buffer in journaled mode */
	write_lock(&journal->j_state_lock);
	spin_lock(&jh->b_state_lock);
	spin_lock(&journal->j_list_lock);

	/*
	 * We cannot remove the buffer from checkpoint lists until the
	 * transaction adding inode to orphan list (let's call it T)
	 * is committed.  Otherwise if the transaction changing the
	 * buffer would be cleaned from the journal before T is
	 * committed, a crash will cause that the correct contents of
	 * the buffer will be lost.  On the other hand we have to
	 * clear the buffer dirty bit at latest at the moment when the
	 * transaction marking the buffer as freed in the filesystem
	 * structures is committed because from that moment on the
	 * block can be reallocated and used by a different page.
	 * Since the block hasn't been freed yet but the inode has
	 * already been added to orphan list, it is safe for us to add
	 * the buffer to BJ_Forget list of the newest transaction.
	 *
	 * Also we have to clear buffer_mapped flag of a truncated buffer
	 * because the buffer_head may be attached to the page straddling
	 * i_size (can happen only when blocksize < pagesize) and thus the
	 * buffer_head can be reused when the file is extended again. So we end
	 * up keeping around invalidated buffers attached to transactions'
	 * BJ_Forget list just to stop checkpointing code from cleaning up
	 * the transaction this buffer was modified in.
	 */
	for (ver = 0; ver < JRNL_COMP_CJFS_MAX_VERSIONS; ver++) {
		transaction = jh->b_jh_entry[ver]->b_transaction;
		/* An empty slot says nothing about another slot's ownership. */
		if (!transaction && jh->b_ver_count)
			continue;
		if (transaction == NULL) {
			/* First case: not on any transaction.  If it
			 * has no checkpoint link, then we can zap it:
			 * it's a writeback-mode buffer so we don't care
			 * if it hits disk safely. */
			if (!jh->b_cp_transaction) {
				JBUFFER_TRACE(jh, "not on any transaction: zap");
				if (ver == JRNL_COMP_CJFS_MAX_VERSIONS - 1)
					goto zap_buffer;
				else
					continue;
			}

			if (!buffer_dirty(bh)) {
				/* bdflush has written it.  We can drop it now */
				__jrnl_comp_jbd2_journal_remove_checkpoint(jh);
				if (ver == JRNL_COMP_CJFS_MAX_VERSIONS - 1)
					goto zap_buffer;
				else
					continue;
			}

			/* OK, it must be in the journal but still not
			 * written fully to disk: it's metadata or
			 * journaled data... */

			if (journal->j_running_transaction) {
				/* ... and once the current transaction has
				 * committed, the buffer won't be needed any
				 * longer. */
				JBUFFER_TRACE(jh, "checkpointed: add to BJ_Forget");
				may_free = __dispose_buffer(jh,
						journal->j_running_transaction);
				if (ver == JRNL_COMP_CJFS_MAX_VERSIONS - 1)
					goto zap_buffer;
				else
					continue;
			} else {
				/* There is no currently-running transaction. So the
				 * orphan record which we wrote for this file must have
				 * passed into commit.  We must attach this buffer to
				 * the committing transaction, if it exists. */
				if (journal->j_committing_transaction) {
					JBUFFER_TRACE(jh, "give to committing trans");
					may_free = __dispose_buffer(jh,
						journal->j_committing_transaction);
					if (ver == JRNL_COMP_CJFS_MAX_VERSIONS - 1)
						goto zap_buffer;
					else
						continue;
				} else {
					/* The orphan record's transaction has
					 * committed.  We can cleanse this buffer */
					clear_buffer_jbddirty(bh);
					__jrnl_comp_jbd2_journal_remove_checkpoint(jh);
					if (ver == JRNL_COMP_CJFS_MAX_VERSIONS - 1)
						goto zap_buffer;
					else
						continue;
				}
			}
		} else if (transaction != journal->j_running_transaction) {
			JBUFFER_TRACE(jh, "on committing transaction");
			/*
			 * The buffer is committing, we simply cannot touch
			 * it. If the page is straddling i_size we have to wait
			 * for commit and try again.
			 */
			if (partial_page) {
				spin_unlock(&journal->j_list_lock);
				spin_unlock(&jh->b_state_lock);
				write_unlock(&journal->j_state_lock);
				jrnl_comp_jbd2_journal_put_journal_head(jh);
				return -EBUSY;
			}
			/*
			* OK, buffer won't be reachable after truncate. We just clear
			* b_modified to not confuse transaction credit accounting, and
			* set j_next_transaction to the running transaction (if there
			* is one) and mark buffer as freed so that commit code knows
			* it should clear dirty bits when it is done with the buffer.
			*/
			set_buffer_freed(bh);
			if (journal->j_running_transaction && buffer_jbddirty(bh)) {
				jrnl_comp_transaction_t *running = journal->j_running_transaction;
				struct b_jh_entry *entry =
					jh->b_jh_entry[jrnl_comp_jbd2_jrnl_comp_cjfs_slot(running)];

				if (!entry->b_transaction) {
					entry->b_modified = 0;
					__jrnl_comp_jbd2_journal_file_buffer(jh, running, BJ_Forget);
				} else if (entry->b_transaction != running &&
					   !entry->b_next_transaction) {
					entry->b_modified = 0;
					entry->b_next_transaction = running;
					jh->b_ver_count++;
					atomic_inc(&running->t_conflict_count);
					atomic_inc(&running->t_pconflict_count);
				}
			}
			jh->b_jh_entry[ver]->b_modified = 0;
			spin_unlock(&journal->j_list_lock);
			spin_unlock(&jh->b_state_lock);
			write_unlock(&journal->j_state_lock);
			jrnl_comp_jbd2_journal_put_journal_head(jh);
			return 0;
		} else {
			/* Good, the buffer belongs to the running transaction.
			 * We are writing our own transaction's data, not any
			 * previous one's, so it is safe to throw it away
			 * (remember that we expect the filesystem to have set
			 * i_size already for this truncate so recovery will not
			 * expose the disk blocks we are discarding here.) */
			J_ASSERT_JH(jh, transaction == journal->j_running_transaction);
			JBUFFER_TRACE(jh, "on running transaction");
			may_free = __dispose_buffer(jh, transaction);
		}
	}
zap_buffer:
	/*
	 * This is tricky. Although the buffer is truncated, it may be reused
	 * if blocksize < pagesize and it is attached to the page straddling
	 * EOF. Since the buffer might have been added to BJ_Forget list of the
	 * running transaction, journal_get_write_access() won't clear
	 * b_modified and credit accounting gets confused. So clear b_modified
	 * here.
	 */
	for (ver = 0; ver < JRNL_COMP_CJFS_MAX_VERSIONS; ver++)
		jh->b_jh_entry[ver]->b_modified = 0;
	spin_unlock(&journal->j_list_lock);
	spin_unlock(&jh->b_state_lock);
	write_unlock(&journal->j_state_lock);
	jrnl_comp_jbd2_journal_put_journal_head(jh);
zap_buffer_unlocked:
	clear_buffer_dirty(bh);
	J_ASSERT_BH(bh, !buffer_jbddirty(bh));
	clear_buffer_mapped(bh);
	clear_buffer_req(bh);
	clear_buffer_new(bh);
	clear_buffer_delay(bh);
	clear_buffer_unwritten(bh);
	bh->b_bdev = NULL;
	return may_free;
}

/**
 * jrnl_comp_jbd2_journal_invalidate_folio()
 * @journal: journal to use for flush...
 * @folio:    folio to flush
 * @offset:  start of the range to invalidate
 * @length:  length of the range to invalidate
 *
 * Reap page buffers containing data after in the specified range in page.
 * Can return -EBUSY if buffers are part of the committing transaction and
 * the page is straddling i_size. Caller then has to wait for current commit
 * and try again.
 */
int jrnl_comp_jbd2_journal_invalidate_folio(jrnl_comp_journal_t *journal, struct folio *folio,
				size_t offset, size_t length)
{
	struct buffer_head *head, *bh, *next;
	unsigned int stop = offset + length;
	unsigned int curr_off = 0;
	int partial_page = (offset || length < folio_size(folio));
	int may_free = 1;
	int ret = 0;

	if (!folio_test_locked(folio))
		BUG();
	head = folio_buffers(folio);
	if (!head)
		return 0;

	BUG_ON(stop > folio_size(folio) || stop < length);

	/* We will potentially be playing with lists other than just the
	 * data lists (especially for journaled data mode), so be
	 * cautious in our locking. */

	bh = head;
	do {
		unsigned int next_off = curr_off + bh->b_size;
		next = bh->b_this_page;

		if (next_off > stop)
			return 0;

		if (offset <= curr_off) {
			/* This block is wholly outside the truncation point */
			lock_buffer(bh);
			ret = journal_unmap_buffer(journal, bh, partial_page);
			unlock_buffer(bh);
			if (ret < 0)
				return ret;
			may_free &= ret;
		}
		curr_off = next_off;
		bh = next;

	} while (bh != head);

	if (!partial_page) {
		if (may_free && try_to_free_buffers(folio))
			J_ASSERT(!folio_buffers(folio));
	}
	return 0;
}

/*
 * File a buffer on the given transaction list.
 */
void __jrnl_comp_jbd2_journal_file_buffer(struct jrnl_comp_journal_head *jh,
			jrnl_comp_transaction_t *transaction, int jlist)
{
	struct jrnl_comp_journal_head **list = NULL;
	int was_dirty = 0;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);
	/* JRNL_COMP_CJFS */
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);

	lockdep_assert_held(&jh->b_state_lock);
	assert_spin_locked(&transaction->t_journal->j_list_lock);

	/* JRNL_COMP_CJFS */
	J_ASSERT_JH(jh, jh->b_jh_entry[ver_tid]->b_jlist < BJ_Types);
	J_ASSERT_JH(jh, jh->b_jh_entry[ver_tid]->b_transaction == transaction ||
				jh->b_jh_entry[ver_tid]->b_transaction == NULL);

	if (!jh->b_ver_count) {
		int v;
		for (v = 0; v < JRNL_COMP_CJFS_MAX_VERSIONS; v++) {
			struct b_jh_entry *e = jh->b_jh_entry[v];
			J_ASSERT(!e->b_transaction && !e->b_next_transaction);
			J_ASSERT(!test_bit(0, &e->b_io_state));
			if (e->b_frozen_data)
				jrnl_comp_jbd2_free(e->b_frozen_data, bh->b_size);
			if (e->b_committed_data)
				jrnl_comp_jbd2_free(e->b_committed_data, bh->b_size);
			e->b_frozen_data = e->b_committed_data = NULL;
			e->b_frozen_triggers = NULL;
		}
	}

	if (jh->b_jh_entry[ver_tid]->b_transaction
		&& jh->b_jh_entry[ver_tid]->b_jlist == jlist)
		return;

	if (jlist == BJ_Metadata || jlist == BJ_Reserved ||
	    jlist == BJ_Shadow || jlist == BJ_Forget) {
		/*
		 * For metadata buffers, we track dirty bit in buffer_jbddirty
		 * instead of buffer_dirty. We should not see a dirty bit set
		 * here because we clear it in do_get_write_access but e.g.
		 * tune2fs can modify the sb and set the dirty bit at any time
		 * so we try to gracefully handle that.
		 */
		// if (buffer_dirty(bh))
		//	warn_dirty_buffer(bh);
		if (test_clear_buffer_dirty(bh) ||
		    test_clear_buffer_jbddirty(bh))
			was_dirty = 1;
	}

	if (jh->b_jh_entry[ver_tid]->b_transaction)
		__jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(jh, ver_tid);
	else {
		jrnl_comp_jbd2_journal_grab_journal_head(bh);
		jh->b_ver_count++;
	}
	jh->b_jh_entry[ver_tid]->b_transaction = transaction;

	switch (jlist) {
	case BJ_None:
		J_ASSERT_JH(jh, !jh->b_jh_entry[ver_tid]->b_committed_data);
		J_ASSERT_JH(jh, !jh->b_jh_entry[ver_tid]->b_frozen_data);
		return;
	case BJ_Metadata:
		transaction->t_nr_buffers++;
		list = &transaction->t_buffers;
		break;
	case BJ_Forget:
		list = &transaction->t_forget;
		break;
	case BJ_Shadow:
		list = &transaction->t_shadow_list;
		break;
	case BJ_Reserved:
		list = &transaction->t_reserved_list;
		break;
	}

	__blist_add_buffer_entry(list, jh, ver_tid);
	jh->b_jh_entry[ver_tid]->b_jlist = jlist;

	if (was_dirty)
		set_buffer_jbddirty(bh);
}

void jrnl_comp_jbd2_journal_file_buffer(struct jrnl_comp_journal_head *jh,
				jrnl_comp_transaction_t *transaction, int jlist)
{
	spin_lock(&jh->b_state_lock);
	spin_lock(&transaction->t_journal->j_list_lock);
	__jrnl_comp_jbd2_journal_file_buffer(jh, transaction, jlist);
	spin_unlock(&transaction->t_journal->j_list_lock);
	spin_unlock(&jh->b_state_lock);
}

/*
 * Remove a buffer from its current buffer list in preparation for
 * dropping it from its current transaction entirely.  If the buffer has
 * already started to be used by a subsequent transaction, refile the
 * buffer on that transaction's metadata list.
 *
 * Called under j_list_lock
 * Called under jh->b_state_lock
 *
 * When this function returns true, there's no next transaction to refile to
 * and the caller has to drop jh reference through
 * jrnl_comp_jbd2_journal_put_journal_head().
 */
bool __jrnl_comp_jbd2_journal_refile_buffer(struct jrnl_comp_journal_head *jh)
{
	int was_dirty, jlist;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);

	lockdep_assert_held(&jh->b_state_lock);
	if (jh->b_transaction)
		assert_spin_locked(&jh->b_transaction->t_journal->j_list_lock);

	/* If the buffer is now unused, just drop it. */
	if (jh->b_next_transaction == NULL) {
		__jrnl_comp_jbd2_journal_unfile_buffer(jh);
		return true;
	}

	/*
	 * It has been modified by a later transaction: add it to the new
	 * transaction's metadata list.
	 */

	was_dirty = test_clear_buffer_jbddirty(bh);
	__jrnl_comp_jbd2_journal_temp_unlink_buffer(jh);

	/*
	 * b_transaction must be set, otherwise the new b_transaction won't
	 * be holding jh reference
	 */
	J_ASSERT_JH(jh, jh->b_transaction != NULL);

	/*
	 * We set b_transaction here because b_next_transaction will inherit
	 * our jh reference and thus __jrnl_comp_jbd2_journal_file_buffer() must not
	 * take a new one.
	 */
	WRITE_ONCE(jh->b_transaction, jh->b_next_transaction);
	atomic_dec(&jh->b_next_transaction->t_conflict_count);
	WRITE_ONCE(jh->b_next_transaction, NULL);
	if (buffer_freed(bh))
		jlist = BJ_Forget;
	else if (jh->b_modified)
		jlist = BJ_Metadata;
	else
		jlist = BJ_Reserved;
	__jrnl_comp_jbd2_journal_file_buffer(jh, jh->b_transaction, jlist);

	if (was_dirty)
		set_buffer_jbddirty(bh);
	return false;
}

/* JRNL_COMP_CJFS */
bool __jrnl_comp_jbd2_journal_refile_buffer_entry(struct jrnl_comp_journal_head *jh, jrnl_comp_transaction_t *transaction)
{
	int was_dirty, jlist;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);
	int ver_tid = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(transaction);

	lockdep_assert_held(&jh->b_state_lock);
	if (jh->b_jh_entry[ver_tid]->b_transaction)
		assert_spin_locked(&jh->b_jh_entry[ver_tid]->b_transaction
				->t_journal->j_list_lock);

	/* If the buffer is now unused, just drop it. */
	if (jh->b_jh_entry[ver_tid]->b_next_transaction == NULL) {
		__jrnl_comp_jbd2_journal_unfile_buffer_entry(jh, ver_tid);
		return true;
	}

	/*
	 * It has been modified by a later transaction: add it to the new
	 * transaction's metadata list.
	 */

	was_dirty = test_clear_buffer_jbddirty(bh);
	__jrnl_comp_jbd2_journal_temp_unlink_buffer_entry(jh, ver_tid);

	/*
	 * b_transaction must be set, otherwise the new b_transaction won't
	 * be holding jh reference
	 */
	J_ASSERT_JH(jh, jh->b_jh_entry[ver_tid]->b_transaction != NULL);

	/*
	 * We set b_transaction here because b_next_transaction will inherit
	 * our jh reference and thus __jrnl_comp_jbd2_journal_file_buffer() must not
	 * take a new one.
	 */
	WRITE_ONCE(jh->b_jh_entry[ver_tid]->b_transaction,
			jh->b_jh_entry[ver_tid]->b_next_transaction);
	atomic_dec(&jh->b_jh_entry[ver_tid]->b_next_transaction->t_conflict_count);
	WRITE_ONCE(jh->b_jh_entry[ver_tid]->b_next_transaction, NULL);
	jh->b_ver_count--;

	if (buffer_freed(bh))
		jlist = BJ_Forget;
	else if (jh->b_jh_entry[ver_tid]->b_modified)
		jlist = BJ_Metadata;
	else
		jlist = BJ_Reserved;
	__jrnl_comp_jbd2_journal_file_buffer(jh, jh->b_jh_entry[ver_tid]->b_transaction, jlist);

	if (was_dirty)
		set_buffer_jbddirty(bh);
	return false;
}
/*
 * __jrnl_comp_jbd2_journal_refile_buffer() with necessary locking added. We take our
 * bh reference so that we can safely unlock bh.
 *
 * The jh and bh may be freed by this call.
 */
void jrnl_comp_jbd2_journal_refile_buffer(jrnl_comp_journal_t *journal, struct jrnl_comp_journal_head *jh)
{
	bool drop;

	spin_lock(&jh->b_state_lock);
	spin_lock(&journal->j_list_lock);
	drop = __jrnl_comp_jbd2_journal_refile_buffer(jh);
	spin_unlock(&jh->b_state_lock);
	spin_unlock(&journal->j_list_lock);
	if (drop)
		jrnl_comp_jbd2_journal_put_journal_head(jh);
}

/* JRNL_COMP_CJFS */
void jrnl_comp_jbd2_journal_refile_buffer_entry(jrnl_comp_journal_t *journal, struct jrnl_comp_journal_head *jh,
		jrnl_comp_transaction_t *transaction)
{
	bool drop;

	spin_lock(&jh->b_state_lock);
	spin_lock(&journal->j_list_lock);
	drop = __jrnl_comp_jbd2_journal_refile_buffer_entry(jh, transaction);
	spin_unlock(&jh->b_state_lock);
	spin_unlock(&journal->j_list_lock);
	if (drop)
		jrnl_comp_jbd2_journal_put_journal_head(jh);
}
/*
 * File inode in the inode list of the handle's transaction
 */
static int jrnl_comp_jbd2_journal_file_inode(jrnl_comp_handle_t *handle, struct jrnl_comp_jbd2_inode *jinode,
		unsigned long flags, loff_t start_byte, loff_t end_byte)
{
	jrnl_comp_transaction_t *transaction = handle->h_transaction;
	jrnl_comp_journal_t *journal;
	pgoff_t start_page, end_page;
	int err = 0;
	int abort_transaction = 0;

	if (is_handle_aborted(handle))
		return -EROFS;
	journal = transaction->t_journal;

	jrnl_comp_jbd2_debug(4, "Adding inode %llu, tid:%d\n", jinode->i_vfs_inode->i_ino,
			transaction->t_tid);

	start_page = (pgoff_t)(start_byte >> PAGE_SHIFT);
	end_page = (pgoff_t)(end_byte >> PAGE_SHIFT) + 1;

	spin_lock(&journal->j_list_lock);
	WRITE_ONCE(jinode->i_flags, jinode->i_flags | flags);

	if (jinode->i_dirty_start_page != jinode->i_dirty_end_page) {
		WRITE_ONCE(jinode->i_dirty_start_page,
			   min(jinode->i_dirty_start_page, start_page));
		WRITE_ONCE(jinode->i_dirty_end_page,
			   max(jinode->i_dirty_end_page, end_page));
	} else {
		/* Publish a new non-empty range by making end visible first. */
		WRITE_ONCE(jinode->i_dirty_end_page, end_page);
		WRITE_ONCE(jinode->i_dirty_start_page, start_page);
	}

	if (jrnl_comp_closure_tracking(transaction)) {
		if (jinode->i_grp_tid != transaction->t_tid) {
			jinode->i_grp_tid = transaction->t_tid;
			jinode->i_grp = handle->h_group;
		} else if (jinode->i_grp && handle->h_group) {
			jrnl_comp_closure_union(transaction, jinode->i_grp, handle->h_group);
		} else {
			jinode->i_grp = 0;	/* a filer without a group: always flushed */
		}
	}

	/* Is inode already attached where we need it? */
	if (jinode->i_transaction == transaction ||
	    jinode->i_next_transaction == transaction)
		goto done;

	/*
	 * We only ever set this variable to 1 so the test is safe. Since
	 * t_need_data_flush is likely to be set, we do the test to save some
	 * cacheline bouncing
	 */
	if (!transaction->t_need_data_flush)
		transaction->t_need_data_flush = 1;
	/* On some different transaction's list - should be
	 * the committing one */
	if (jinode->i_transaction) {
		if (WARN_ON_ONCE(jinode->i_next_transaction ||
				 jinode->i_transaction !=
				 journal->j_committing_transaction)) {
			pr_err("JRNL_COMP_JBD2: %s: assertion failure: i_next_transaction=%p i_transaction=%p j_committing_transaction=%p\n",
			       journal->j_devname, jinode->i_next_transaction,
			       jinode->i_transaction,
			       journal->j_committing_transaction);
			err = -EINVAL;
			abort_transaction = 1;
			goto done;
		}
		jinode->i_next_transaction = transaction;
		goto done;
	}
	/* Not on any transaction list... */
	if (WARN_ON_ONCE(jinode->i_next_transaction)) {
		err = -EINVAL;
		abort_transaction = 1;
		goto done;
	}
	jinode->i_transaction = transaction;
	list_add(&jinode->i_list, &transaction->t_inode_list);
done:
	spin_unlock(&journal->j_list_lock);
	if (abort_transaction)
		jrnl_comp_jbd2_journal_abort(journal, err);
	return err;
}

int jrnl_comp_jbd2_journal_inode_ranged_write(jrnl_comp_handle_t *handle,
		struct jrnl_comp_jbd2_inode *jinode, loff_t start_byte, loff_t length)
{
	return jrnl_comp_jbd2_journal_file_inode(handle, jinode,
			JI_WRITE_DATA | JI_WAIT_DATA, start_byte,
			start_byte + length - 1);
}

int jrnl_comp_jbd2_journal_inode_ranged_wait(jrnl_comp_handle_t *handle, struct jrnl_comp_jbd2_inode *jinode,
		loff_t start_byte, loff_t length)
{
	return jrnl_comp_jbd2_journal_file_inode(handle, jinode, JI_WAIT_DATA,
			start_byte, start_byte + length - 1);
}

/*
 * File truncate and transaction commit interact with each other in a
 * non-trivial way.  If a transaction writing data block A is
 * committing, we cannot discard the data by truncate until we have
 * written them.  Otherwise if we crashed after the transaction with
 * write has committed but before the transaction with truncate has
 * committed, we could see stale data in block A.  This function is a
 * helper to solve this problem.  It starts writeout of the truncated
 * part in case it is in the committing transaction.
 *
 * Filesystem code must call this function when inode is journaled in
 * ordered mode before truncation happens and after the inode has been
 * placed on orphan list with the new inode size. The second condition
 * avoids the race that someone writes new data and we start
 * committing the transaction after this function has been called but
 * before a transaction for truncate is started (and furthermore it
 * allows us to optimize the case where the addition to orphan list
 * happens in the same transaction as write --- we don't have to write
 * any data in such case).
 */
int jrnl_comp_jbd2_journal_begin_ordered_truncate(jrnl_comp_journal_t *journal,
					struct jrnl_comp_jbd2_inode *jinode,
					loff_t new_size)
{
	jrnl_comp_transaction_t *inode_trans, *commit_trans;
	int ret = 0;

	/* This is a quick check to avoid locking if not necessary */
	if (!READ_ONCE(jinode->i_transaction))
		goto out;
	/* Locks are here just to force reading of recent values, it is
	 * enough that the transaction was not committing before we started
	 * a transaction adding the inode to orphan list */
	read_lock(&journal->j_state_lock);
	commit_trans = journal->j_committing_transaction;
	read_unlock(&journal->j_state_lock);
	spin_lock(&journal->j_list_lock);
	inode_trans = jinode->i_transaction;
	spin_unlock(&journal->j_list_lock);
	if (inode_trans == commit_trans) {
		ret = filemap_fdatawrite_range(jinode->i_vfs_inode->i_mapping,
			new_size, LLONG_MAX);
		if (ret)
			jrnl_comp_jbd2_journal_abort(journal, ret);
	}
out:
	return ret;
}
