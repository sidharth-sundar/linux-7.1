/* SPDX-License-Identifier: GPL-2.0 */
#ifndef JRNL_COMP_JBD2_FLUSH_INLINE_H
#define JRNL_COMP_JBD2_FLUSH_INLINE_H

#include <linux/jrnl_comp_jbd2.h>

/* commit.c: module parameter flush_inline (0 off, 1-2 lone commits, 3 one thread). */
extern int jrnl_comp_jbd2_flush_inline;

/* Wake the flush thread unless flush_inline=3 (the commit thread drains every hand-off). */
static inline void jrnl_comp_jbd2_wake_flush(jrnl_comp_journal_t *journal)
{
	if (READ_ONCE(jrnl_comp_jbd2_flush_inline) < 3)
		wake_up(&journal->j_wait_flush);
}

#endif
