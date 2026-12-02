/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Closure tracking (jrnl_comp_jbd2 parameter closure_track): which handles of a
 * running transaction must commit together. Every handle starts a group; two
 * groups merge (union-find) when their handles dirty the same logged unit of a
 * buffer (the sub-block granularity; the whole block without sub-block
 * logging) or the same bitmap bit (derive mode). Derivable bytes join nothing.
 * The filesystem names the group that last updated an inode, so an fsync can
 * name its seed: the groups the commit must include for that inode.
 */
#ifndef _JRNL_COMP_JBD2_CLOSURE_H
#define _JRNL_COMP_JBD2_CLOSURE_H
#include <linux/jrnl_comp_jbd2.h>

#define JRNL_COMP_CLOSURE_MAX_GROUPS 8192

static inline bool jrnl_comp_closure_tracking(const jrnl_comp_transaction_t *t)
{
	return t->t_grp_parent != NULL;
}

int jrnl_comp_closure_alloc(jrnl_comp_transaction_t *t, gfp_t gfp);
void jrnl_comp_closure_free(jrnl_comp_transaction_t *t);
u32 jrnl_comp_closure_new_group(jrnl_comp_transaction_t *t);
u32 jrnl_comp_closure_find(jrnl_comp_transaction_t *t, u32 g);
void jrnl_comp_closure_union(jrnl_comp_transaction_t *t, u32 a, u32 b);
/* Caller holds b_state_lock; owner is valid for t (b_owner_tid == t_tid). */
void jrnl_comp_closure_own_units(jrnl_comp_transaction_t *t, struct jrnl_comp_jbd2_owner *o,
				 unsigned long long units, u32 g);
void jrnl_comp_closure_own_bits(jrnl_comp_transaction_t *t, struct jrnl_comp_jbd2_owner *o,
				unsigned int first, unsigned int count, u32 g);
/* Commit thread, after the last handle stopped (t_updates == 0). */
void jrnl_comp_closure_commit_stats(jrnl_comp_transaction_t *t);
bool jrnl_comp_closure_track_enabled(void);
bool jrnl_comp_jbd2_pipeline_commit_enabled(void);
#endif
