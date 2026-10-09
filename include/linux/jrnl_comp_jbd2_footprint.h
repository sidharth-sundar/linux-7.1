/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_JRNL_COMP_JBD2_FOOTPRINT_H
#define _LINUX_JRNL_COMP_JBD2_FOOTPRINT_H
/*
 * Footprint tracing helpers (CONFIG_JRNL_COMP_JBD2_FOOTPRINT). Each helper is a
 * no-op when the option is off and costs one static-branch test per site when
 * the option is on but the tracepoint is disabled. Buffer events are sampled
 * by block-number hash so a sampled buffer keeps its complete history;
 * handle and epoch events are not sampled. Include after <linux/jrnl_comp_jbd2.h>.
 */
#include <linux/types.h>

/* IDs are stable within one footprint artifact, not a public ABI. */
enum jrnl_comp_fp_handle_phase { FP_H_START = 1, FP_H_STOP };
enum jrnl_comp_fp_join_kind { FP_J_WRITE = 1, FP_J_CREATE, FP_J_UNDO };
enum jrnl_comp_fp_join_result { FP_R_NEW = 1, FP_R_PENDING, FP_R_ALREADY, FP_R_ERROR };
/* State of the newest other owner observed on the first pass. */
enum jrnl_comp_fp_owner_state {
	FP_O_NONE = 0, FP_O_METADATA, FP_O_SHADOW_IO, FP_O_SHADOW_DONE,
	FP_O_FROZEN, FP_O_OTHER,
};
enum jrnl_comp_fp_epoch_phase {
	FP_E_CREATE = 1, FP_E_REQUEST, FP_E_LOCKED, FP_E_SWITCH, FP_E_REOPEN,
	FP_E_FLUSH, FP_E_COMMIT, FP_E_COMMIT_DFLUSH, FP_E_COMMIT_JFLUSH,
	FP_E_FINISHED, FP_E_DURABLE, FP_E_RETIRED_ERROR,
};
enum jrnl_comp_fp_log_phase { FP_L_SUBMIT = 1, FP_L_DONE, FP_L_FROZEN };
enum jrnl_comp_fp_log_source {
	FP_S_FROZEN_PRIOR = 1, FP_S_EAGER_COPY, FP_S_LIVE, FP_S_ESCAPE_COPY,
};
enum jrnl_comp_fp_owner_role { FP_ROLE_HANDLE = 1, FP_ROLE_DIRTY, FP_ROLE_ITABLE };

struct jrnl_comp_fp_join_obs {
	bool observed;
	u64 begin_ns;	/* first observation under b_state_lock (decision point) */
	unsigned int owner_tid, owner_state, owner_tstate;
	unsigned int lazy_copies, io_waits, slot_waits;
	/* Time spent allocating a frozen buffer with locks dropped; the copy is
	 * decided on the retry after it, so commit freeze/submit can win the race. */
	u64 alloc_ns;
};

#ifdef CONFIG_JRNL_COMP_JBD2_FOOTPRINT
#include <linux/hash.h>
#include <trace/events/jrnl_comp_footprint.h>

extern unsigned int jrnl_comp_fp_sample_shift;

static inline bool jrnl_comp_fp_sampled(u64 block)
{
	unsigned int shift = min(READ_ONCE(jrnl_comp_fp_sample_shift), 16U);

	return !shift || !(hash_64(block, 32) & ((1U << shift) - 1));
}

static inline dev_t jrnl_comp_fp_dev(jrnl_comp_journal_t *journal)
{
	return journal->j_fs_dev->bd_dev;
}

static inline void jrnl_comp_fp_handle(jrnl_comp_handle_t *handle, unsigned int phase)
{
	jrnl_comp_transaction_t *t = handle->h_transaction;

	if (trace_jrnl_comp_fp_handle_enabled() && t)
		trace_jrnl_comp_fp_handle(jrnl_comp_fp_dev(t->t_journal), t->t_tid,
			(unsigned long)handle, phase, handle->h_type,
			handle->h_line_no, handle->h_sync);
}

static inline bool jrnl_comp_fp_join_on(struct buffer_head *bh)
{
	return trace_jrnl_comp_fp_join_enabled() && jrnl_comp_fp_sampled(bh->b_blocknr);
}

/*
 * Record the newest other owner of any version slot and the decision time:
 * the first pass under b_state_lock, after any buffer-lock wait, is where the
 * copy/wait decision is made. Caller holds jh->b_state_lock; the owner's
 * t_state is read racily (diagnostic only).
 */
static inline void jrnl_comp_fp_join_observe(struct jrnl_comp_fp_join_obs *obs,
	struct jrnl_comp_journal_head *jh, jrnl_comp_transaction_t *self)
{
	struct b_jh_entry *best = NULL;
	int v;

	if (obs->observed)
		return;
	obs->observed = true;
	obs->begin_ns = ktime_get_ns();
	for (v = 0; v < JRNL_COMP_CJFS_MAX_VERSIONS; v++) {
		struct b_jh_entry *e = jh->b_jh_entry[v];

		if (!e || !e->b_transaction || e->b_transaction == self)
			continue;
		if (!best || tid_gt(e->b_transaction->t_tid,
				    best->b_transaction->t_tid))
			best = e;
	}
	if (!best)
		return;
	obs->owner_tid = best->b_transaction->t_tid;
	obs->owner_tstate = data_race(best->b_transaction->t_state);
	if (best->b_frozen_data)
		obs->owner_state = FP_O_FROZEN;
	else if (best->b_jlist == BJ_Metadata)
		obs->owner_state = FP_O_METADATA;
	else if (best->b_jlist == BJ_Shadow)
		obs->owner_state = test_bit(0, &best->b_io_state) ?
			FP_O_SHADOW_IO : FP_O_SHADOW_DONE;
	else
		obs->owner_state = FP_O_OTHER;
}

static inline void jrnl_comp_fp_join(jrnl_comp_handle_t *handle, struct buffer_head *bh,
	unsigned int kind, unsigned int result, const struct jrnl_comp_fp_join_obs *obs)
{
	jrnl_comp_transaction_t *t = handle->h_transaction;

	trace_jrnl_comp_fp_join(jrnl_comp_fp_dev(t->t_journal), t->t_tid,
		(unsigned long)handle, bh->b_blocknr, kind, result, obs,
		obs->begin_ns ? ktime_get_ns() - obs->begin_ns : 0);
}

static inline void jrnl_comp_fp_dirty(jrnl_comp_handle_t *handle, struct buffer_head *bh,
				      unsigned int offset, unsigned int length)
{
	jrnl_comp_transaction_t *t = handle->h_transaction;

	if (trace_jrnl_comp_fp_dirty_enabled() && t &&
	    jrnl_comp_fp_sampled(bh->b_blocknr))
		trace_jrnl_comp_fp_dirty(jrnl_comp_fp_dev(t->t_journal), t->t_tid,
			(unsigned long)handle, bh->b_blocknr, offset, length);
}

static inline void jrnl_comp_fp_owner(jrnl_comp_handle_t *handle, dev_t dev,
				      u64 block, u64 ino, unsigned int role)
{
	if (trace_jrnl_comp_fp_owner_enabled() &&
	    (!block || jrnl_comp_fp_sampled(block)))
		trace_jrnl_comp_fp_owner(dev, (unsigned long)handle, block, ino, role);
}

static inline void jrnl_comp_fp_epoch(jrnl_comp_journal_t *journal, unsigned int tid,
				      unsigned int phase, u64 value)
{
	if (trace_jrnl_comp_fp_epoch_enabled())
		trace_jrnl_comp_fp_epoch(jrnl_comp_fp_dev(journal), tid, phase, value);
}

/*
 * FP_L_FROZEN marks the commit copying the version (eager or escape) under
 * b_state_lock, which ends the window in which a join would copy it;
 * FP_L_SUBMIT marks the version's journal I/O bit being set (end of the lazy
 * copy window); FP_L_DONE marks journal write completion for that version.
 */
static inline void jrnl_comp_fp_logbuf(dev_t dev, unsigned int tid, u64 block,
	unsigned int phase, unsigned int source, int ok)
{
	if (trace_jrnl_comp_fp_logbuf_enabled() && jrnl_comp_fp_sampled(block))
		trace_jrnl_comp_fp_logbuf(dev, tid, block, phase, source, ok);
}
#else
static inline void jrnl_comp_fp_handle(jrnl_comp_handle_t *handle, unsigned int phase) {}
static inline bool jrnl_comp_fp_join_on(struct buffer_head *bh) { return false; }
static inline void jrnl_comp_fp_join_observe(struct jrnl_comp_fp_join_obs *obs,
	struct jrnl_comp_journal_head *jh, jrnl_comp_transaction_t *self) {}
static inline void jrnl_comp_fp_join(jrnl_comp_handle_t *handle, struct buffer_head *bh,
	unsigned int kind, unsigned int result, const struct jrnl_comp_fp_join_obs *obs) {}
static inline void jrnl_comp_fp_dirty(jrnl_comp_handle_t *handle, struct buffer_head *bh,
				      unsigned int offset, unsigned int length) {}
static inline void jrnl_comp_fp_owner(jrnl_comp_handle_t *handle, dev_t dev,
				      u64 block, u64 ino, unsigned int role) {}
static inline void jrnl_comp_fp_epoch(jrnl_comp_journal_t *journal, unsigned int tid,
				      unsigned int phase, u64 value) {}
static inline void jrnl_comp_fp_logbuf(dev_t dev, unsigned int tid, u64 block,
	unsigned int phase, unsigned int source, int ok) {}
#endif
#endif
