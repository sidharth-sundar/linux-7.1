/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Footprint tracing for the private journal: the metadata write stream on the
 * conflict graph plus the epoch lifecycle. Numeric codes are defined in
 * <linux/jrnl_comp_jbd2_footprint.h>; they are stable within one footprint
 * artifact, not a userspace ABI.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM jrnl_comp_footprint
#if !defined(_TRACE_JRNL_COMP_FOOTPRINT_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_JRNL_COMP_FOOTPRINT_H
#include <linux/tracepoint.h>

/* Defined in <linux/jrnl_comp_jbd2_footprint.h> before this header is included. */
struct jrnl_comp_fp_join_obs;

TRACE_EVENT(jrnl_comp_fp_handle,
	TP_PROTO(dev_t dev, unsigned int tid, unsigned long handle,
		 unsigned int phase, unsigned int type, unsigned int line,
		 unsigned int sync),
	TP_ARGS(dev, tid, handle, phase, type, line, sync),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(unsigned long, handle)
		__field(unsigned int, phase)
		__field(unsigned int, type)
		__field(unsigned int, line)
		__field(unsigned int, sync)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->handle = handle;
		__entry->phase = phase;
		__entry->type = type;
		__entry->line = line;
		__entry->sync = sync;
	),
	TP_printk("dev=%u:%u tid=%u handle=%lx phase=%u type=%u line=%u sync=%u",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->handle, __entry->phase, __entry->type, __entry->line,
		__entry->sync)
);

TRACE_EVENT(jrnl_comp_fp_join,
	/* Tracepoints take at most 12 arguments; observations come by pointer. */
	TP_PROTO(dev_t dev, unsigned int tid, unsigned long handle, u64 block,
		 unsigned int kind, unsigned int result,
		 const struct jrnl_comp_fp_join_obs *obs, u64 elapsed_ns),
	TP_ARGS(dev, tid, handle, block, kind, result, obs, elapsed_ns),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(unsigned long, handle)
		__field(u64, block)
		__field(unsigned int, kind)
		__field(unsigned int, result)
		__field(unsigned int, owner_tid)
		__field(unsigned int, owner_state)
		__field(unsigned int, owner_tstate)
		__field(unsigned int, lazy_copies)
		__field(unsigned int, io_waits)
		__field(unsigned int, slot_waits)
		__field(u64, elapsed_ns)
		__field(u64, alloc_ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->handle = handle;
		__entry->block = block;
		__entry->kind = kind;
		__entry->result = result;
		__entry->owner_tid = obs->owner_tid;
		__entry->owner_state = obs->owner_state;
		__entry->owner_tstate = obs->owner_tstate;
		__entry->lazy_copies = obs->lazy_copies;
		__entry->io_waits = obs->io_waits;
		__entry->slot_waits = obs->slot_waits;
		__entry->elapsed_ns = elapsed_ns;
		__entry->alloc_ns = obs->alloc_ns;
	),
	TP_printk("dev=%u:%u tid=%u handle=%lx block=%llu kind=%u result=%u "
		  "owner_tid=%u owner_state=%u owner_tstate=%u lazy=%u io_wait=%u "
		  "slot_wait=%u elapsed_ns=%llu alloc_ns=%llu",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->handle, __entry->block, __entry->kind, __entry->result,
		__entry->owner_tid, __entry->owner_state, __entry->owner_tstate,
		__entry->lazy_copies, __entry->io_waits, __entry->slot_waits,
		__entry->elapsed_ns, __entry->alloc_ns)
);

TRACE_EVENT(jrnl_comp_fp_dirty,
	TP_PROTO(dev_t dev, unsigned int tid, unsigned long handle, u64 block,
		 unsigned int offset, unsigned int length),
	TP_ARGS(dev, tid, handle, block, offset, length),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(unsigned long, handle)
		__field(u64, block)
		__field(unsigned int, offset)
		__field(unsigned int, length)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->handle = handle;
		__entry->block = block;
		__entry->offset = offset;
		__entry->length = length;
	),
	TP_printk("dev=%u:%u tid=%u handle=%lx block=%llu offset=%u length=%u",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->handle, __entry->block, __entry->offset, __entry->length)
);

/* Filesystem object attribution; emitted by jrnl_comp_ext4. block 0 = handle. */
TRACE_EVENT(jrnl_comp_fp_owner,
	TP_PROTO(dev_t dev, unsigned long handle, u64 block, u64 ino,
		 unsigned int role),
	TP_ARGS(dev, handle, block, ino, role),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned long, handle)
		__field(u64, block)
		__field(u64, ino)
		__field(unsigned int, role)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->handle = handle;
		__entry->block = block;
		__entry->ino = ino;
		__entry->role = role;
	),
	TP_printk("dev=%u:%u handle=%lx block=%llu ino=%llu role=%u",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->handle,
		__entry->block, __entry->ino, __entry->role)
);

TRACE_EVENT(jrnl_comp_fp_epoch,
	TP_PROTO(dev_t dev, unsigned int tid, unsigned int phase, u64 value),
	TP_ARGS(dev, tid, phase, value),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(unsigned int, phase)
		__field(u64, value)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->phase = phase;
		__entry->value = value;
	),
	TP_printk("dev=%u:%u tid=%u phase=%u value=%llu",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->phase, __entry->value)
);

TRACE_EVENT(jrnl_comp_fp_logbuf,
	TP_PROTO(dev_t dev, unsigned int tid, u64 block, unsigned int phase,
		 unsigned int source, int ok, u64 at_ns),
	TP_ARGS(dev, tid, block, phase, source, ok, at_ns),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(u64, block)
		__field(unsigned int, phase)
		__field(unsigned int, source)
		__field(int, ok)
		__field(u64, at_ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->block = block;
		__entry->phase = phase;
		__entry->source = source;
		__entry->ok = ok;
		__entry->at_ns = at_ns;
	),
	TP_printk("dev=%u:%u tid=%u block=%llu phase=%u source=%u ok=%d at_ns=%llu",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->block, __entry->phase, __entry->source, __entry->ok,
		__entry->at_ns)
);

/* One event per finished transaction: phase times (ktime ns, 0 = not seen). */
TRACE_EVENT(jrnl_comp_fp_txn,
	TP_PROTO(dev_t dev, unsigned int tid, const u64 *ts, unsigned int reopens),
	TP_ARGS(dev, tid, ts, reopens),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(unsigned int, tid)
		__field(u64, create)
		__field(u64, request)
		__field(u64, locked)
		__field(u64, switched)
		__field(u64, reopen_last)
		__field(u64, flush)
		__field(u64, commit)
		__field(u64, dflush)
		__field(u64, jflush)
		__field(u64, finished)
		__field(unsigned int, reopens)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->tid = tid;
		__entry->create = ts[1];
		__entry->request = ts[2];
		__entry->locked = ts[3];
		__entry->switched = ts[4];
		__entry->reopen_last = ts[5];
		__entry->flush = ts[6];
		__entry->commit = ts[7];
		__entry->dflush = ts[8];
		__entry->jflush = ts[9];
		__entry->finished = ts[10];
		__entry->reopens = reopens;
	),
	TP_printk("dev=%u:%u tid=%u create=%llu request=%llu locked=%llu switch=%llu "
		  "reopen_last=%llu flush=%llu commit=%llu dflush=%llu jflush=%llu "
		  "finished=%llu reopens=%u",
		MAJOR(__entry->dev), MINOR(__entry->dev), __entry->tid,
		__entry->create, __entry->request, __entry->locked, __entry->switched,
		__entry->reopen_last, __entry->flush, __entry->commit, __entry->dflush,
		__entry->jflush, __entry->finished, __entry->reopens)
);
#endif
#include <trace/define_trace.h>
