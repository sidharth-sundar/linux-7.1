// SPDX-License-Identifier: GPL-2.0
/*
 * Closure tracking for per-directory (per-inode) commit isolation; see
 * closure.h. Stage one only measures: at each commit it counts how much of the
 * transaction the fsync seeds' groups reach, and how much a split commit would
 * leave running. Commit behaviour does not change.
 */
#include <linux/jrnl_comp_jbd2.h>
#include <linux/jrnl_comp_journal-head.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/buffer_head.h>
#include "closure.h"
#include "subblock.h"

static bool closure_track;
module_param(closure_track, bool, 0644);
MODULE_PARM_DESC(closure_track, "Track which handles of a transaction must commit together (read at transaction start)");

bool jrnl_comp_closure_track_enabled(void)
{
	return READ_ONCE(closure_track);
}

enum {
	CL_COMMITS, CL_SEEDED, CL_SEEDS, CL_SEED_OVERFLOW, CL_GROUP_OVERFLOW,
	CL_GROUPS, CL_GROUPS_IN, CL_ROOTS, CL_BUFS, CL_BUFS_IN, CL_BUFS_OUT, CL_BUFS_SPLIT,
	CL_BUFS_UNTRACKED, CL_BUFS_UNOWNED, CL_UNITS_IN, CL_UNITS_OUT, CL_RUNS_IN, CL_RUNS_OUT, CL_NR
};
static const char *const cl_names[CL_NR] = {
	"commits", "seeded", "seeds", "seed_overflow", "group_overflow",
	"groups", "groups_in", "roots", "bufs", "bufs_in", "bufs_out", "bufs_split",
	"bufs_untracked", "bufs_unowned", "units_in", "units_out", "runs_in", "runs_out",
};
static atomic_long_t cl_stats[CL_NR];

static int closure_stats_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	for (i = 0; i < CL_NR; i++)
		n += sysfs_emit_at(buf, n, "%s%s %ld", i ? " " : "", cl_names[i],
				   atomic_long_read(&cl_stats[i]));
	return n + sysfs_emit_at(buf, n, "\n");
}

static int closure_stats_set(const char *val, const struct kernel_param *kp)
{
	int i;

	for (i = 0; i < CL_NR; i++)
		atomic_long_set(&cl_stats[i], 0);
	return 0;
}

static const struct kernel_param_ops closure_stats_ops = {
	.get = closure_stats_get,
	.set = closure_stats_set,	/* any write resets */
};
module_param_cb(closure_stats, &closure_stats_ops, NULL, 0644);
MODULE_PARM_DESC(closure_stats, "Closure tracking counters summed over commits; write anything to reset");

int jrnl_comp_closure_alloc(jrnl_comp_transaction_t *t, gfp_t gfp)
{
	if (!READ_ONCE(closure_track))
		return 0;
	/* Index 0 means "no group"; a zero parent marks a root. */
	t->t_grp_parent = kvcalloc(JRNL_COMP_CLOSURE_MAX_GROUPS, sizeof(u32), gfp);
	atomic_set(&t->t_grp_next, 0);
	spin_lock_init(&t->t_seed_lock);
	return t->t_grp_parent ? 0 : -ENOMEM;
}

void jrnl_comp_closure_free(jrnl_comp_transaction_t *t)
{
	kvfree(t->t_grp_parent);
	t->t_grp_parent = NULL;
}

u32 jrnl_comp_closure_new_group(jrnl_comp_transaction_t *t)
{
	int g;

	if (!jrnl_comp_closure_tracking(t))
		return 0;
	g = atomic_inc_return(&t->t_grp_next);
	if (g >= JRNL_COMP_CLOSURE_MAX_GROUPS) {
		/* Past the table every handle is group 0: the closure is everything. */
		WRITE_ONCE(t->t_grp_overflow, true);
		return 0;
	}
	return g;
}

u32 jrnl_comp_closure_find(jrnl_comp_transaction_t *t, u32 g)
{
	u32 p;

	if (!g || WARN_ON_ONCE(g >= JRNL_COMP_CLOSURE_MAX_GROUPS))
		return 0;
	while ((p = READ_ONCE(t->t_grp_parent[g]))) {
		u32 gp = READ_ONCE(t->t_grp_parent[p]);

		/* Path halving: a racing link only makes the parent older (smaller). */
		if (gp)
			cmpxchg(&t->t_grp_parent[g], p, gp);
		g = p;
	}
	return g;
}

/* Link the larger root under the smaller; a lost race retries from the roots. */
void jrnl_comp_closure_union(jrnl_comp_transaction_t *t, u32 a, u32 b)
{
	if (!a || !b || WARN_ON_ONCE(a >= JRNL_COMP_CLOSURE_MAX_GROUPS ||
				     b >= JRNL_COMP_CLOSURE_MAX_GROUPS))
		return;
	for (;;) {
		u32 ra = jrnl_comp_closure_find(t, a), rb = jrnl_comp_closure_find(t, b);

		if (ra == rb)
			return;
		if (ra > rb)
			swap(ra, rb);
		if (cmpxchg(&t->t_grp_parent[rb], 0, ra) == 0)
			return;
	}
}

/* 64-byte units holding bits first..first+count-1. */
static unsigned long long bits_units(unsigned int first, unsigned int count)
{
	unsigned int lo = first / 512, hi = (first + count - 1) / 512;

	if (hi >= 63)
		return ~0ULL << lo;
	return ((1ULL << (hi + 1)) - 1) & (~0ULL << lo);
}

void jrnl_comp_closure_own_units(jrnl_comp_transaction_t *t, struct jrnl_comp_jbd2_owner *o,
				 unsigned long long units, u32 g)
{
	unsigned int i;

	/* Bytes over changed bits: the byte writer and the bit writers commit together. */
	if (o->bits_any)
		jrnl_comp_closure_union(t, o->bits_any, g);
	for (i = 0; i < o->nr; i++)
		if (bits_units(o->run[i].first, o->run[i].count) & units)
			jrnl_comp_closure_union(t, o->run[i].grp, g);
	for (i = 0; i < 64; i++) {
		if (!(units & (1ULL << i)))
			continue;
		if (o->unit[i] && o->unit[i] != g)
			jrnl_comp_closure_union(t, o->unit[i], g);
		o->unit[i] = g ?: o->unit[i];
		if (!g)
			o->untracked = true;
	}
}

void jrnl_comp_closure_own_bits(jrnl_comp_transaction_t *t, struct jrnl_comp_jbd2_owner *o,
				unsigned int first, unsigned int count, u32 g)
{
	unsigned int i, end = first + count;

	if (!g) {
		o->untracked = true;
		return;
	}
	/* Bits inside bytes another group wrote (e.g. a bitmap it initialized). */
	{
		unsigned long long u = bits_units(first, count);

		for (i = 0; i < 64; i++)
			if ((u & (1ULL << i)) && o->unit[i] && o->unit[i] != g)
				jrnl_comp_closure_union(t, o->unit[i], g);
	}
	if (o->bits_any) {
		jrnl_comp_closure_union(t, o->bits_any, g);
		return;
	}
	for (i = 0; i < o->nr; i++) {
		unsigned int f = o->run[i].first, e = f + o->run[i].count;

		if (f < end && first < e && o->run[i].grp != g)
			jrnl_comp_closure_union(t, o->run[i].grp, g);
	}
	if (o->nr && o->run[o->nr - 1].grp == g &&
	    o->run[o->nr - 1].first + o->run[o->nr - 1].count == first &&
	    o->run[o->nr - 1].count + count <= U16_MAX) {
		o->run[o->nr - 1].count += count;
		return;
	}
	if (o->nr == ARRAY_SIZE(o->run) || first > U16_MAX || count > U16_MAX) {
		/* Too many runs: every bit of this block now belongs to one group. */
		for (i = 0; i < o->nr; i++)
			jrnl_comp_closure_union(t, o->run[i].grp, g);
		o->bits_any = g;
		o->nr = 0;
		return;
	}
	o->run[o->nr].first = first;
	o->run[o->nr].count = count;
	o->run[o->nr].grp = g;
	o->nr++;
}

static bool seed_root(jrnl_comp_transaction_t *t, const u32 *roots, unsigned int n, u32 g)
{
	unsigned int i;

	g = jrnl_comp_closure_find(t, g);
	for (i = 0; i < n; i++)
		if (roots[i] == g)
			return true;
	return false;
}

/*
 * Count, for the transaction's fsync seeds, what a commit of only their
 * closure would include and leave running. Called with no handle running in
 * t and before t stops being the running transaction, so no buffer joins or
 * leaves t's lists and no owner changes; j_list_lock guards the walk.
 */
void jrnl_comp_closure_commit_stats(jrnl_comp_transaction_t *t)
{
	jrnl_comp_journal_t *journal = t->t_journal;
	unsigned int slot = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(t), n, i, ngroups;
	u32 roots[ARRAY_SIZE(t->t_seeds)];
	struct jrnl_comp_journal_head *jh, *first;
	long c[CL_NR] = { 0 };

	if (!jrnl_comp_closure_tracking(t))
		return;
	c[CL_COMMITS] = 1;
	spin_lock(&t->t_seed_lock);
	n = t->t_nseeds;
	for (i = 0; i < n; i++)
		roots[i] = jrnl_comp_closure_find(t, t->t_seeds[i]);
	c[CL_SEED_OVERFLOW] = t->t_seed_overflow;
	spin_unlock(&t->t_seed_lock);
	c[CL_SEEDED] = n > 0;
	c[CL_SEEDS] = n;
	c[CL_GROUP_OVERFLOW] = READ_ONCE(t->t_grp_overflow);
	ngroups = min_t(unsigned int, atomic_read(&t->t_grp_next), JRNL_COMP_CLOSURE_MAX_GROUPS - 1);
	c[CL_GROUPS] = ngroups;
	for (i = 1; i <= ngroups; i++) {
		if (!READ_ONCE(t->t_grp_parent[i]))
			c[CL_ROOTS]++;
		if (seed_root(t, roots, n, i))
			c[CL_GROUPS_IN]++;
	}
	spin_lock(&journal->j_list_lock);
	first = jh = t->t_buffers;
	while (jh) {
		struct b_jh_entry *e = jh->b_jh_entry[slot];
		struct jrnl_comp_jbd2_owner *o = e->b_owner;
		long in = 0, out = 0;

		c[CL_BUFS]++;
		if (!o || e->b_owner_tid != t->t_tid || o->untracked) {
			c[CL_BUFS_UNTRACKED]++;
			goto next;
		}
		for (i = 0; i < 64; i++) {
			if (!o->unit[i])
				continue;
			if (seed_root(t, roots, n, o->unit[i]))
				c[CL_UNITS_IN]++, in++;
			else
				c[CL_UNITS_OUT]++, out++;
		}
		if (o->bits_any) {
			if (seed_root(t, roots, n, o->bits_any))
				c[CL_RUNS_IN]++, in++;
			else
				c[CL_RUNS_OUT]++, out++;
		}
		for (i = 0; i < o->nr; i++) {
			if (seed_root(t, roots, n, o->run[i].grp))
				c[CL_RUNS_IN]++, in++;
			else
				c[CL_RUNS_OUT]++, out++;
		}
		if (in && out)
			c[CL_BUFS_SPLIT]++;
		else if (in)
			c[CL_BUFS_IN]++;
		else if (out)
			c[CL_BUFS_OUT]++;
		else
			c[CL_BUFS_UNOWNED]++;	/* derivable bytes only: joins no group */
next:
		jh = e->b_tnext;
		if (jh == first)
			break;
	}
	spin_unlock(&journal->j_list_lock);
	for (i = 0; i < CL_NR; i++)
		atomic_long_add(c[i], &cl_stats[i]);
}

/*
 * The filesystem updated an inode under handle: merge the handle's group with
 * the group recorded for the inode if both are in the same transaction, so the
 * record names every group that updated the inode there, then record the
 * handle's group.
 */
void jrnl_comp_jbd2_closure_note(jrnl_comp_handle_t *handle, u64 *rec)
{
	u64 old = READ_ONCE(*rec), now = jrnl_comp_jbd2_closure_rec(handle);

	if (!now)
		return;
	if (old >> 32 == now >> 32 && (u32)old)
		jrnl_comp_closure_union(handle->h_transaction, (u32)old, (u32)now);
	WRITE_ONCE(*rec, now);
}
EXPORT_SYMBOL_GPL(jrnl_comp_jbd2_closure_note);

/*
 * An fsync names the group that last updated its inode (rec from
 * jrnl_comp_jbd2_closure_rec). If that transaction is still running, the
 * group joins its seeds. More than t_seeds holds: the closure is everything.
 */
void jrnl_comp_jbd2_closure_seed(jrnl_comp_journal_t *journal, u64 rec)
{
	jrnl_comp_tid_t tid = rec >> 32;
	u32 g = (u32)rec, root;
	jrnl_comp_transaction_t *t;
	unsigned int i;

	if (!g)
		return;
	read_lock(&journal->j_state_lock);
	t = journal->j_running_transaction;
	if (t && t->t_tid == tid && jrnl_comp_closure_tracking(t)) {
		root = jrnl_comp_closure_find(t, g);
		spin_lock(&t->t_seed_lock);
		for (i = 0; i < t->t_nseeds; i++)
			if (jrnl_comp_closure_find(t, t->t_seeds[i]) == root)
				break;
		if (i == t->t_nseeds) {
			if (t->t_nseeds < ARRAY_SIZE(t->t_seeds))
				t->t_seeds[t->t_nseeds++] = g;
			else
				t->t_seed_overflow = true;
		}
		spin_unlock(&t->t_seed_lock);
	}
	read_unlock(&journal->j_state_lock);
}
EXPORT_SYMBOL_GPL(jrnl_comp_jbd2_closure_seed);

/*
 * Closure fsync records (parameter closure_fsync, journal feature
 * SUBBLOCK_FSYNC). An fsync whose inode was last updated in the running
 * transaction T writes the closure of that update as one type-8 container
 * instead of committing T. Everything runs under j_commit_run_mutex, so
 * records and commits reach the log in the order their contents were taken,
 * and only while no other transaction is committing or flushing: then every
 * buffer T changed is on T's lists (none waits to be refiled from an older
 * transaction) and every earlier log block is durable.
 *   1. with updates locked out and no handle running, collect the closure's
 *      units (from the live buffers, after their commit triggers) and bitmap
 *      bits into a container, and pin the closure's ordered-data inodes;
 *   2. with updates allowed again, write and wait for those inodes' data
 *      (as a commit does under the same mutex);
 *   3. with T still running, allocate the next log block and write the
 *      container with PREFLUSH|FUA.
 * T keeps running and later commits everything, the closure again included.
 * Until T is checkpointed, the log tail stays at T's first record. The record
 * is skipped (-EAGAIN: the caller commits as before) whenever any condition
 * fails; a skip never leaves anything behind.
 */
enum {
	CF_RECORDS, CF_RECORD_BYTES, CF_SOURCES, CF_DATA_INODES,
	CF_SKIP_OFF, CF_SKIP_STATE, CF_SKIP_UNTRACKED, CF_SKIP_FULL, CF_SKIP_FIT,
	CF_SKIP_EMPTY, CF_SKIP_INODES, CF_SKIP_LATE, CF_SKIP_SPACE, CF_SKIP_DATA, CF_SKIP_INVALIDATE,
	CF_SKIP_PIPELINE, CF_NR
};
static const char *const cf_names[CF_NR] = {
	"records", "record_bytes", "sources", "data_inodes",
	"skip_off", "skip_state", "skip_untracked", "skip_full", "skip_fit",
	"skip_empty", "skip_inodes", "skip_late", "skip_space", "skip_data", "skip_invalidate",
	"skip_pipeline",
};
static atomic_long_t cf_stats[CF_NR];

static int closure_fsync_stats_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	for (i = 0; i < CF_NR; i++)
		n += sysfs_emit_at(buf, n, "%s%s %ld", i ? " " : "", cf_names[i],
				   atomic_long_read(&cf_stats[i]));
	return n + sysfs_emit_at(buf, n, "\n");
}

static int closure_fsync_stats_set(const char *val, const struct kernel_param *kp)
{
	int i;

	for (i = 0; i < CF_NR; i++)
		atomic_long_set(&cf_stats[i], 0);
	return 0;
}

static const struct kernel_param_ops closure_fsync_stats_ops = {
	.get = closure_fsync_stats_get,
	.set = closure_fsync_stats_set,
};
module_param_cb(closure_fsync_stats, &closure_fsync_stats_ops, NULL, 0644);
MODULE_PARM_DESC(closure_fsync_stats, "Fsync records written and skipped, by reason; write anything to reset");

#define CF_MAX_INODES 16

struct cf_ctx {
	jrnl_comp_transaction_t *t;
	u32 root;
	unsigned int size;
	unsigned char *container, *image, *touched;
	struct inode *inodes[CF_MAX_INODES];
	struct jrnl_comp_jbd2_inode *jinodes[CF_MAX_INODES];
	unsigned int ninodes, sources;
	struct inode *unlocked;	/* grabbed but its invalidate lock was busy */
};

static bool cf_in(struct cf_ctx *c, u32 g)
{
	return g && jrnl_comp_closure_find(c->t, g) == c->root;
}

/* Append jh's closure units and bits. 0, or a CF_SKIP_* reason. */
static int cf_add_buffer(struct cf_ctx *c, struct jrnl_comp_journal_head *jh,
			 struct b_jh_entry *e)
{
	struct jrnl_comp_jbd2_owner *o = e->b_owner;
	struct buffer_head *bh = jrnl_comp_jh2bh(jh);
	unsigned long long mask = 0;
	bool bits = false;
	unsigned int i;
	char *src;

	if (!o || e->b_owner_tid != c->t->t_tid || o->untracked)
		return CF_SKIP_UNTRACKED;
	for (i = 0; i < 64; i++)
		if (cf_in(c, o->unit[i]))
			mask |= 1ULL << i;
	memset(c->touched, 0, c->size);
	if (o->bits_any && cf_in(c, o->bits_any)) {
		/* Every touched bit of the block belongs to this one group. */
		if (!e->b_derive_bits || e->b_derive_tid != c->t->t_tid)
			return CF_SKIP_UNTRACKED;
		memcpy(c->touched, e->b_derive_bits, c->size);
		bits = true;
	}
	for (i = 0; i < o->nr; i++) {
		if (!cf_in(c, o->run[i].grp))
			continue;
		jrnl_comp_jbd2_sb_touch_bits(c->touched, o->run[i].first, o->run[i].count);
		bits = true;
	}
	if (!mask && !bits)
		return 0;
	if (mask == ~0ULL || bh->b_size != c->size)
		return CF_SKIP_FULL;
	/*
	 * The live buffer holds T's state: no handle runs and T is not
	 * committing. Fire the commit trigger on it before copying, as a
	 * commit's freeze does: ext4's orphan-file trigger stores its checksum
	 * in the buffer itself, not in the data it is given.
	 */
	src = kmap_local_folio(bh->b_folio, bh_offset(bh));
	if (e->b_triggers)
		jrnl_comp_jbd2_buffer_frozen_trigger(jh, src, e->b_triggers);
	memcpy(c->image, src, c->size);
	kunmap_local(src);
	for (i = 0; i < 64;) {
		unsigned int first;

		if (!(mask & (1ULL << i))) {
			i++;
			continue;
		}
		first = i++;
		while (i < 64 && (mask & (1ULL << i)))
			i++;
		if (jrnl_comp_jbd2_sb_append(c->container, c->size, bh->b_blocknr, first * 64,
					     (i - first) * 64, c->image))
			return CF_SKIP_FIT;
	}
	if (bits && jrnl_comp_jbd2_sb_append_bits(c->container, c->size, bh->b_blocknr,
						  c->touched, c->image))
		return CF_SKIP_FIT;
	c->sources++;
	return 0;
}

/*
 * Step 1, under the update barrier and j_state_lock: fill the container and
 * pin the closure's ordered-data inodes. 0 or a CF_SKIP_* reason.
 */
static int cf_collect(jrnl_comp_journal_t *journal, struct cf_ctx *c)
{
	jrnl_comp_transaction_t *t = c->t;
	unsigned int slot = jrnl_comp_jbd2_jrnl_comp_cjfs_slot(t);
	struct jrnl_comp_journal_head *jh, *first;
	struct jrnl_comp_jbd2_inode *jinode;
	int reason = 0;

	spin_lock(&journal->j_list_lock);
	first = jh = t->t_buffers;
	while (jh && !reason) {
		struct b_jh_entry *e = jh->b_jh_entry[slot];

		/*
		 * No b_state_lock (it ranks above j_list_lock): no handle runs
		 * and no other transaction commits, so nothing changes e.
		 */
		reason = cf_add_buffer(c, jh, e);
		jh = e->b_tnext;
		if (jh == first)
			break;
	}
	list_for_each_entry(jinode, &t->t_inode_list, i_list) {
		if (reason)
			break;
		if (!(jinode->i_flags & (JI_WRITE_DATA | JI_WAIT_DATA)))
			continue;
		/* A filer without a group (or another transaction's tag): flush it too. */
		if (jinode->i_grp_tid == t->t_tid && jinode->i_grp && !cf_in(c, jinode->i_grp))
			continue;
		if (c->ninodes == CF_MAX_INODES) {
			reason = CF_SKIP_INODES;
			break;
		}
		c->inodes[c->ninodes] = igrab(jinode->i_vfs_inode);
		if (!c->inodes[c->ninodes])
			continue;	/* being evicted: its data is no longer ours to order */
		/*
		 * Hold off page-cache invalidation (truncate, hole punch, which
		 * drop pages before they start a handle) until the data is
		 * written. Never wait here: an invalidator holding the lock may
		 * be waiting for the barrier; fall back to a commit instead.
		 */
		if (!down_read_trylock(&c->inodes[c->ninodes]->i_mapping->invalidate_lock)) {
			c->unlocked = c->inodes[c->ninodes];
			reason = CF_SKIP_INVALIDATE;
			break;
		}
		c->jinodes[c->ninodes++] = jinode;
	}
	spin_unlock(&journal->j_list_lock);
	if (!reason && !c->sources)
		reason = CF_SKIP_EMPTY;
	return reason;
}

static void cf_release_inodes(struct cf_ctx *c)
{
	while (c->ninodes) {
		struct inode *inode = c->inodes[--c->ninodes];

		up_read(&inode->i_mapping->invalidate_lock);
		iput(inode);
	}
	if (c->unlocked) {
		iput(c->unlocked);
		c->unlocked = NULL;
	}
}

int jrnl_comp_jbd2_closure_fsync(jrnl_comp_journal_t *journal, u64 rec)
{
	jrnl_comp_tid_t tid = rec >> 32;
	u32 g = (u32)rec;
	struct cf_ctx c = { .size = journal->j_blocksize };
	jrnl_comp_transaction_t *t;
	unsigned long logblk;
	unsigned long long blocknr;
	struct buffer_head *bh;
	struct timespec64 now;
	blk_opf_t flags = REQ_OP_WRITE | REQ_SYNC;
	unsigned int i, ndata;
	int reason = 0, err;
	bool flushed;

	/*
	 * An external journal would also need j_fs_dev flushed after the data
	 * (as commit does); the record path is for internal journals only.
	 */
	if (!g || !journal->j_subblock_fsync || !journal->j_subblock_granularity ||
	    journal->j_fs_dev != journal->j_dev ||
	    !jrnl_comp_jbd2_has_feature_subblock_fsync(journal) ||
	    !jrnl_comp_jbd2_has_feature_csum3(journal) ||
	    !jrnl_comp_jbd2_sb_size_valid(journal->j_blocksize) || current->journal_info) {
		atomic_long_inc(&cf_stats[CF_SKIP_OFF]);
		return -EAGAIN;
	}
	/*
	 * Serial commit at version depth 1 only: with pipelined depth-2 commit
	 * a crash cut showed a transaction with fsync records and no commit
	 * blocks, followed by an emptied log and a home orphan block whose
	 * checksum predates its contents (2026-12-02, not yet explained).
	 */
	if (jrnl_comp_jbd2_pipeline_commit_enabled() || journal->j_jrnl_comp_cjfs_depth != 1) {
		atomic_long_inc(&cf_stats[CF_SKIP_PIPELINE]);
		return -EAGAIN;
	}
	c.container = kmalloc(c.size, GFP_NOFS);
	c.image = kmalloc(c.size, GFP_NOFS);
	c.touched = kmalloc(c.size, GFP_NOFS);
	if (!c.container || !c.image || !c.touched) {
		reason = CF_SKIP_STATE;
		goto out_free;
	}

	mutex_lock(&journal->j_commit_run_mutex);
	/*
	 * Step 1: a moment with no handle running in T. Only the barrier count:
	 * jrnl_comp_jbd2_journal_lock_updates() also takes j_barrier, whose
	 * holders (freeze, reconfiguration) wait for commits, which need the
	 * mutex held here. j_state_lock stays held from the last t_updates check
	 * through the collection, so no reserved handle starts either.
	 */
	write_lock(&journal->j_state_lock);
	++journal->j_barrier_count;
	jrnl_comp_jbd2_journal_wait_updates(journal);
	t = journal->j_running_transaction;
	if (!t || t->t_tid != tid || t->t_state != T_RUNNING || atomic_read(&t->t_updates) ||
	    journal->j_committing_transaction || journal->j_flushing_transactions ||
	    journal->j_commit_sequence != journal->j_flush_sequence ||
	    !jrnl_comp_closure_tracking(t) || READ_ONCE(t->t_grp_overflow) ||
	    t->t_subblock_granularity != journal->j_subblock_granularity ||
	    is_journal_aborted(journal)) {
		reason = CF_SKIP_STATE;
	} else {
		c.t = t;
		c.root = jrnl_comp_closure_find(t, g);
		jrnl_comp_jbd2_sb_init_type(c.container, c.size, tid, t->t_subblock_granularity,
					    JRNL_COMP_JBD2_SB_FSYNC_TYPE);
		reason = cf_collect(journal, &c);
	}
	write_unlock(&journal->j_state_lock);

	/*
	 * Step 2: the closure's ordered data, before the record. New handles
	 * stay out until it is written: otherwise a truncate could update the
	 * size and drop dirty pages the record's mappings point at before they
	 * reach the disk (T is running, so jrnl_comp_jbd2_journal_begin_
	 * ordered_truncate() would not write them). Commit-time data
	 * submission starts no handle, as at commit.
	 */
	for (i = 0; !reason && i < c.ninodes; i++) {
		err = journal->j_submit_inode_data_buffers ?
			journal->j_submit_inode_data_buffers(c.jinodes[i]) : 0;
		if (!err && journal->j_finish_inode_data_buffers)
			err = journal->j_finish_inode_data_buffers(c.jinodes[i]);
		if (err)
			reason = CF_SKIP_DATA;
	}
	write_lock(&journal->j_state_lock);
	--journal->j_barrier_count;
	write_unlock(&journal->j_state_lock);
	wake_up_all(&journal->j_wait_transaction_locked);
	if (reason)
		goto out_inodes;

	/* Step 3: the record, after every earlier log write is durable. */
	read_lock(&journal->j_state_lock);
	flushed = journal->j_flags & JRNL_COMP_JBD2_FLUSHED;
	read_unlock(&journal->j_state_lock);
	if (flushed) {
		/*
		 * The log was empty: point the journal superblock at the tail
		 * first, as a commit does. The record's PREFLUSH makes this
		 * write durable before the record.
		 */
		mutex_lock_io(&journal->j_checkpoint_mutex);
		jrnl_comp_jbd2_journal_update_sb_log_tail(journal, journal->j_tail_sequence,
							  journal->j_tail, REQ_SYNC);
		mutex_unlock(&journal->j_checkpoint_mutex);
	}
	write_lock(&journal->j_state_lock);
	if (journal->j_running_transaction != c.t || c.t->t_state != T_RUNNING ||
	    journal->j_committing_transaction || journal->j_flushing_transactions ||
	    journal->j_commit_sequence != journal->j_flush_sequence ||
	    (journal->j_flags & JRNL_COMP_JBD2_FLUSHED) || is_journal_aborted(journal) ||
	    (flushed && journal->j_tail_sequence != c.t->t_tid) ||
	    !(journal->j_flags & JRNL_COMP_JBD2_BARRIER)) {
		reason = CF_SKIP_LATE;
	} else if (jrnl_comp_jbd2_log_space_left(journal) <=
		   atomic_read(&c.t->t_outstanding_credits) + 8) {
		reason = CF_SKIP_SPACE;
	} else {
		logblk = journal->j_head;
		if (!c.t->t_closure_logged) {
			c.t->t_closure_logged = true;
			c.t->t_closure_log_start = logblk;
		}
	}
	write_unlock(&journal->j_state_lock);
	if (reason)
		goto out_inodes;
	err = jrnl_comp_jbd2_journal_next_log_block(journal, &blocknr);
	bh = err ? NULL : __getblk(journal->j_dev, blocknr, journal->j_blocksize);
	if (!bh) {
		mutex_unlock(&journal->j_commit_run_mutex);
		jrnl_comp_jbd2_journal_abort(journal, -EIO);
		cf_release_inodes(&c);
		err = -EIO;
		goto out_free_err;
	}
	ktime_get_coarse_real_ts64(&now);
	jrnl_comp_jbd2_sb_put32(c.container + JRNL_COMP_JBD2_SB_TIME_OFFSET, (u32)now.tv_sec);
	lock_buffer(bh);
	memcpy(bh->b_data, c.container, c.size);
	jrnl_comp_jbd2_subblock_set_csum(journal, bh);
	clear_buffer_dirty(bh);
	set_buffer_uptodate(bh);
	get_bh(bh);
	bh->b_end_io = end_buffer_write_sync;
	if (journal->j_flags & JRNL_COMP_JBD2_BARRIER)
		flags |= REQ_PREFLUSH | REQ_FUA;
	submit_bh(flags, bh);
	wait_on_buffer(bh);
	err = buffer_uptodate(bh) ? 0 : -EIO;
	brelse(bh);
	mutex_unlock(&journal->j_commit_run_mutex);
	if (err)
		jrnl_comp_jbd2_journal_abort(journal, err);
	ndata = c.ninodes;
	cf_release_inodes(&c);
	if (!err) {
		atomic_long_inc(&cf_stats[CF_RECORDS]);
		atomic_long_add(jrnl_comp_jbd2_sb_get16(c.container + 16), &cf_stats[CF_RECORD_BYTES]);
		atomic_long_add(c.sources, &cf_stats[CF_SOURCES]);
		atomic_long_add(ndata, &cf_stats[CF_DATA_INODES]);
	}
	goto out_free_err;

out_inodes:
	mutex_unlock(&journal->j_commit_run_mutex);
	cf_release_inodes(&c);
out_free:
	atomic_long_inc(&cf_stats[reason ?: CF_SKIP_STATE]);
	err = -EAGAIN;
out_free_err:
	kfree(c.container);
	kfree(c.image);
	kfree(c.touched);
	return err;
}
EXPORT_SYMBOL_GPL(jrnl_comp_jbd2_closure_fsync);
