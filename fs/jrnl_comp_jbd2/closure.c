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
#include "closure.h"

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

	if (!g)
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
	if (!a || !b)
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

void jrnl_comp_closure_own_units(jrnl_comp_transaction_t *t, struct jrnl_comp_jbd2_owner *o,
				 unsigned long long units, u32 g)
{
	unsigned int i;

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
