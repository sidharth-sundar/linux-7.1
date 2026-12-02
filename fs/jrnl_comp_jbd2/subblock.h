/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _JRNL_COMP_JBD2_SUBBLOCK_H
#define _JRNL_COMP_JBD2_SUBBLOCK_H
#include <linux/jrnl_comp_jbd2.h>
#include "subblock_format.h"

/*
 * Add the bytes a commit trigger writes to a sub-block dirty mask; a trigger
 * that does not declare them makes the buffer a full image.
 */
static inline void jrnl_comp_jbd2_sb_mark_trigger(unsigned long long *mask,
		const struct jrnl_comp_jbd2_buffer_trigger_type *type)
{
	if (!type)
		return;
	if (!type->t_frozen_length ||
	    jrnl_comp_jbd2_sb_mark(mask, type->t_frozen_offset, type->t_frozen_length))
		*mask = ~0ULL;
}

/* b_derive_state bits (journal feature SUBBLOCK_DERIVE). */
#define JRNL_COMP_JBD2_DERIVE_BITS	0x1U	/* b_derive_bits holds changed bits */
#define JRNL_COMP_JBD2_DERIVE_UNLOGGED	0x2U	/* recomputed after replay; not logged */

/* These functions do not enable compact logging; commit/replay must opt in. */
void jrnl_comp_jbd2_subblock_set_csum(jrnl_comp_journal_t *journal, struct buffer_head *bh);
int jrnl_comp_jbd2_subblock_validate(jrnl_comp_journal_t *journal, struct buffer_head *bh, jrnl_comp_tid_t tid);
int jrnl_comp_jbd2_subblock_validate_type(jrnl_comp_journal_t *journal, struct buffer_head *bh,
					  jrnl_comp_tid_t tid, unsigned int type);
#endif
