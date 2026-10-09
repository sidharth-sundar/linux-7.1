// SPDX-License-Identifier: GPL-2.0
/* Footprint tracepoints and buffer sampling control. */
#include <linux/module.h>
#include <linux/jrnl_comp_jbd2.h>
#define CREATE_TRACE_POINTS
#include <linux/jrnl_comp_jbd2_footprint.h>

/* Keep buffer events for 1 / 2^shift of block numbers (0 = all, max 16). */
unsigned int jrnl_comp_fp_sample_shift;
EXPORT_SYMBOL_GPL(jrnl_comp_fp_sample_shift);
module_param_named(footprint_sample_shift, jrnl_comp_fp_sample_shift, uint, 0644);
MODULE_PARM_DESC(footprint_sample_shift,
		 "Footprint buffer sampling: keep 1/2^N of block numbers (0-16)");

/* Keep 1 / 2^shift of transaction pairs (2k, 2k+1) (0 = all, max 16). */
unsigned int jrnl_comp_fp_txn_sample_shift;
EXPORT_SYMBOL_GPL(jrnl_comp_fp_txn_sample_shift);
module_param_named(footprint_txn_sample_shift, jrnl_comp_fp_txn_sample_shift, uint, 0644);
MODULE_PARM_DESC(footprint_txn_sample_shift,
		 "Footprint transaction sampling: keep 1/2^N of consecutive tid pairs (0-16)");

static_assert(ARRAY_SIZE(((jrnl_comp_transaction_t *)0)->t_fp_ts) == FP_E_NR_TXN_PHASES);

/* jrnl_comp_ext4 attributes buffers and handles to inodes. */
EXPORT_TRACEPOINT_SYMBOL_GPL(jrnl_comp_fp_owner);
