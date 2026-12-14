// SPDX-License-Identifier: GPL-2.0
/*
 *  Burst-Oriented Response Enhancer (BORE) CPU Scheduler
 *  Copyright (C) 2021-2025 Masahito Suzuki <firelzrd@gmail.com>
 *
 *  SM8250 (Qualcomm Kona) performance optimizations:
 *  - Static branch jump labels on scheduler hot paths
 *  - Fast-path short-circuiting for kthreads and unchanged penalty scores
 *  - Heterogeneous big.LITTLE capacity-aware burst time normalization
 *  - Reduced fork burst-cache scan footprint and bounded RCU-safe traversal
 */
#include <linux/binfmts.h>
#include <linux/cpuset.h>
#include <linux/jump_label.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/sched/bore.h>
#include <linux/sysctl.h>
#include "sched.h"

#ifdef CONFIG_SCHED_BORE
DEFINE_STATIC_KEY_TRUE(sched_bore_key);
#ifdef CONFIG_SMP
DEFINE_STATIC_KEY_TRUE(sched_burst_cap_scale_key);
#endif

u8   __read_mostly sched_bore                   = 1;
u8   __read_mostly sched_burst_inherit_type     = 2;
u8   __read_mostly sched_burst_smoothness       = 1;
u8   __read_mostly sched_burst_penalty_offset   = 24;
uint __read_mostly sched_burst_penalty_scale    = 1280;
uint __read_mostly sched_burst_cache_lifetime   = 100000000;
#ifdef CONFIG_SMP
u8   __read_mostly sched_burst_capacity_scale   = 1;
#endif
static unsigned int __maybe_unused bore_zero    =    0;
static unsigned int __maybe_unused bore_one     =    1;
static unsigned int __maybe_unused bore_two     =    2;
static unsigned int __maybe_unused bore_three   =    3;
static int __maybe_unused maxval_prio           =   39;
static unsigned int __maybe_unused maxval_6_bits  =   63;
static unsigned int __maybe_unused maxval_8_bits  =  255;
static unsigned int __maybe_unused maxval_12_bits = 4095;

#define MAX_BURST_PENALTY ((40U << 8) - 1)
#define BURST_CACHE_SAMPLE_LIMIT 32
#define BURST_CACHE_SCAN_LIMIT (BURST_CACHE_SAMPLE_LIMIT * 2)
#define BURST_CACHE_DEPTH_LIMIT 16

static u32 bore_reciprocal_lut[BURST_CACHE_SAMPLE_LIMIT + 1];

static u32 (*inherit_penalty_fn)(struct task_struct *, u64, u64);

static inline u32 log2p1_u64_u32fp(u64 v, u8 fp)
{
	int clz, exponent;
	u32 mantissa;

	if (unlikely(!v))
		return 0;
	clz = __builtin_clzll(v);
	exponent = 64 - clz;
	mantissa = (u32)((v << clz) << 1 >> (64 - fp));
	return exponent << fp | mantissa;
}

static inline u32 calc_burst_penalty(u64 burst_time)
{
	u32 greed = log2p1_u64_u32fp(burst_time, 8);
	u32 tolerance = sched_burst_penalty_offset << 8;
	s32 diff = (s32)(greed - tolerance);
	u32 penalty = diff & ~(diff >> 31);
	u32 scaled_penalty = penalty * sched_burst_penalty_scale >> 10;
	s32 overflow = scaled_penalty - MAX_BURST_PENALTY;

	return scaled_penalty - (overflow & ~(overflow >> 31));
}

static inline u64 rescale_slice(u64 delta, u8 old_prio, u8 new_prio)
{
	u64 unscaled, rescaled;

	unscaled = mul_u64_u32_shr(delta, sched_prio_to_weight[old_prio], 10);
	rescaled = mul_u64_u32_shr(unscaled, sched_prio_to_wmult[new_prio], 22);
	return rescaled;
}

static inline u32 binary_smooth(u32 new, u32 old)
{
	u32 is_growing = (new > old);
	u32 increment = (new - old) * is_growing;
	u32 shift = sched_burst_smoothness;
	u32 smoothed = old + ((increment + (1U << shift) - 1) >> shift);

	return (new & ~(-is_growing)) | (smoothed & (-is_growing));
}

#ifdef CONFIG_FAIR_GROUP_SCHED
static inline struct cfs_rq *bore_cfs_rq_of(struct task_struct *p)
{
	return p->se.cfs_rq;
}
#else
static inline struct cfs_rq *bore_cfs_rq_of(struct task_struct *p)
{
	return &task_rq(p)->cfs;
}
#endif

static void reweight_task_by_prio(struct task_struct *p, int prio)
{
	struct sched_entity *se = &p->se;
	unsigned long weight;

	if (task_has_idle_policy(p))
		return;

	weight = scale_load(sched_prio_to_weight[prio]);

	if (se->on_rq) {
		p->bore.stop_update = true;
		reweight_entity(bore_cfs_rq_of(p), se, weight);
		p->bore.stop_update = false;
	} else {
		se->load.weight = weight;
	}
	se->load.inv_weight = sched_prio_to_wmult[prio];
}

u8 effective_prio_bore(struct task_struct *p)
{
	int prio = p->static_prio - MAX_RT_PRIO;

	if (static_branch_likely(&sched_bore_key))
		prio += p->bore.score;
	prio &= ~(prio >> 31);
	if (unlikely(prio > maxval_prio))
		prio = maxval_prio;
	return (u8)prio;
}

static inline void update_penalty(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;
	u16 max_val;
	u8 prev_score, prev_prio, new_prio;

	if (unlikely(p->flags & PF_KTHREAD)) {
		ctx->penalty = 0;
		return;
	}

	max_val = max(ctx->curr_penalty, ctx->prev_penalty);
	prev_score = ctx->score;

	/*
	 * Fast path: skip effective priority computation and entity reweight
	 * whenever only the fractional penalty bits change (score unchanged).
	 */
	if (likely((max_val >> 8) == prev_score)) {
		ctx->penalty = max_val;
		return;
	}

	prev_prio = effective_prio_bore(p);
	ctx->penalty = max_val;
	new_prio = effective_prio_bore(p);

	if (new_prio != prev_prio)
		reweight_task_by_prio(p, new_prio);
}

void update_curr_bore(struct task_struct *p, u64 delta_exec)
{
	struct bore_ctx *ctx = &p->bore;
	u32 curr_penalty;
	u64 burst_time;
	bool lat_sens;

	if (unlikely(ctx->stop_update) || unlikely(p->flags & PF_KTHREAD))
		return;

#ifdef CONFIG_SMP
	/*
	 * Normalize burst duration by CPU compute capacity on asymmetric
	 * big.LITTLE topologies (SM8250: Cortex-A55 / Cortex-A77 / Prime)
	 * so interactive tasks scheduled on Little cores do not accumulate
	 * disproportionate wall-clock burst penalties.
	 */
	if (static_branch_likely(&sched_burst_cap_scale_key)) {
		unsigned long cap = arch_scale_cpu_capacity(task_cpu(p));

		if (cap < SCHED_CAPACITY_SCALE) {
			delta_exec = cap_scale(delta_exec, cap);
			if (unlikely(!delta_exec))
				delta_exec = 1;
		}
	}
#endif

	ctx->burst_time += delta_exec;
	lat_sens = uclamp_latency_sensitive(p);
	burst_time = lat_sens ? (ctx->burst_time >> 2) : ctx->burst_time;
	curr_penalty = calc_burst_penalty(burst_time);
	if (lat_sens && curr_penalty > (4U << 8))
		curr_penalty = 4U << 8;
	ctx->curr_penalty = curr_penalty;

	if (curr_penalty <= ctx->prev_penalty)
		return;
	update_penalty(p);
}

void restart_burst_bore(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;
	u32 new_penalty;

	if (unlikely(p->flags & PF_KTHREAD))
		return;

	/* Fast path for short interactive bursts with zero accumulated penalty */
	if (likely(!ctx->curr_penalty && !ctx->prev_penalty)) {
		ctx->burst_time = 0;
		return;
	}

	new_penalty = binary_smooth(ctx->curr_penalty, ctx->prev_penalty);
	ctx->prev_penalty = new_penalty;
	ctx->curr_penalty = 0;
	ctx->burst_time = 0;
	update_penalty(p);
}

void restart_burst_rescale_deadline_bore(struct task_struct *p)
{
	struct sched_entity *se = &p->se;
	s64 vscaled, vremain = se->deadline - se->vruntime;
	u8 old_prio = effective_prio_bore(p);
	u8 new_prio;

	restart_burst_bore(p);
	new_prio = effective_prio_bore(p);

	if (old_prio > new_prio) {
		vscaled = rescale_slice(abs(vremain), old_prio, new_prio);
		if (unlikely(vremain < 0))
			vscaled = -vscaled;
		se->deadline = se->vruntime + vscaled;
	}
}

static inline bool task_is_bore_eligible(struct task_struct *p)
{
	return p && p->sched_class == &fair_sched_class && !p->exit_state;
}

#ifndef for_each_child_task
#define for_each_child_task(p, t) \
	list_for_each_entry_rcu(t, &(p)->children, sibling)
#endif

static inline u32 count_children_upto2(struct task_struct *p)
{
	struct list_head *head = &p->children;
	struct list_head *next = READ_ONCE(head->next);

	return (next != head) + (READ_ONCE(next->next) != head);
}

static inline bool burst_cache_expired(struct bore_bc *bc, u64 now)
{
	struct bore_bc bc_val = { .value = READ_ONCE(bc->value) };
	u64 timestamp = (u64)bc_val.timestamp << BORE_BC_TIMESTAMP_SHIFT;

	return now - timestamp > (u64)sched_burst_cache_lifetime;
}

static void update_burst_cache(struct bore_bc *bc,
		struct task_struct *p, u32 count, u32 total, u64 now)
{
	u32 average = (count == 1) ? total :
		(u32)(((u64)total * bore_reciprocal_lut[count]) >> 32);

	struct bore_bc new_bc = {
		.penalty = max(average, (u32)p->bore.penalty),
		.timestamp = now >> BORE_BC_TIMESTAMP_SHIFT
	};
	WRITE_ONCE(bc->value, new_bc.value);
}

static u32 inherit_none(struct task_struct *parent,
			u64 clone_flags, u64 now)
{
	return 0;
}

static u32 inherit_from_parent(struct task_struct *parent,
			       u64 clone_flags, u64 now)
{
	struct bore_bc bc_val;
	struct bore_bc *bc;

	if (clone_flags & CLONE_PARENT)
		parent = rcu_dereference(parent->real_parent);

	bc = &parent->bore.subtree;

	if (burst_cache_expired(bc, now)) {
		struct task_struct *child;
		u32 count = 0, total = 0, scan_count = 0;

		for_each_child_task(parent, child) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT)
				break;
			if (scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				break;

			if (!task_is_bore_eligible(child))
				continue;
			count++;
			total += child->bore.penalty;
		}

		update_burst_cache(bc, parent, count, total, now);
	}

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

static u32 inherit_from_ancestor_hub(struct task_struct *parent,
				     u64 clone_flags, u64 now)
{
	struct bore_bc bc_val;
	struct task_struct *ancestor = parent;
	struct task_struct *next;
	struct bore_bc *bc;
	u32 sole_child_count = 0;
	u32 depth = 0;

	if (clone_flags & CLONE_PARENT) {
		ancestor = rcu_dereference(ancestor->real_parent);
		sole_child_count = 1;
	}

	for (; depth < BURST_CACHE_DEPTH_LIMIT &&
	     (next = rcu_dereference(ancestor->real_parent)) != ancestor &&
	     count_children_upto2(ancestor) <= sole_child_count;
	     ancestor = next, sole_child_count = 1, depth++)
		;

	bc = &ancestor->bore.subtree;

	if (burst_cache_expired(bc, now)) {
		struct task_struct *direct_child;
		u32 count = 0, total = 0, scan_count = 0;

		for_each_child_task(ancestor, direct_child) {
			struct task_struct *descendant = direct_child;
			u32 desc_depth;

			if (count >= BURST_CACHE_SAMPLE_LIMIT)
				break;
			if (scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				break;

			for (desc_depth = 0;
			     desc_depth < BURST_CACHE_DEPTH_LIMIT &&
			     count_children_upto2(descendant) == 1;
			     desc_depth++) {
				struct list_head *first =
					READ_ONCE(descendant->children.next);

				if (unlikely(first == &descendant->children))
					break;
				descendant = list_entry(first,
							struct task_struct,
							sibling);
			}

			if (!task_is_bore_eligible(descendant))
				continue;
			count++;
			total += descendant->bore.penalty;
		}

		update_burst_cache(bc, ancestor, count, total, now);
	}

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

static u32 inherit_from_thread_group(struct task_struct *p, u64 now)
{
	struct bore_bc bc_val;
	struct task_struct *leader = p->group_leader;
	struct bore_bc *bc = &leader->bore.group;

	if (burst_cache_expired(bc, now)) {
		struct task_struct *sibling;
		u32 count = 0, total = 0;

		for_each_thread(leader, sibling) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT)
				break;

			if (!task_is_bore_eligible(sibling))
				continue;
			count++;
			total += sibling->bore.penalty;
		}

		update_burst_cache(bc, leader, count, total, now);
	}

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

void task_fork_bore(struct task_struct *p,
		    struct task_struct *parent, u64 clone_flags, u64 now)
{
	struct bore_ctx *ctx = &p->bore;
	u32 inherited_penalty;

	/* Never inherit stale parent burst caches or transient wait flags */
	ctx->subtree.value = 0;
	ctx->group.value   = 0;
	ctx->stop_update   = false;
	ctx->futex_waiting = false;

	if (!static_branch_likely(&sched_bore_key) ||
	    unlikely(p->flags & PF_KTHREAD) ||
	    !task_is_bore_eligible(p)) {
		ctx->burst_time   = 0;
		ctx->curr_penalty = 0;
		ctx->prev_penalty = 0;
		ctx->penalty      = 0;
		return;
	}

	if (uclamp_latency_sensitive(parent) || task_is_zygote(parent)) {
		inherited_penalty = 0;
	} else {
		rcu_read_lock();
		inherited_penalty = (clone_flags & CLONE_THREAD) ?
			inherit_from_thread_group(parent, now) :
			inherit_penalty_fn(parent, clone_flags, now);
		rcu_read_unlock();
	}

	if (ctx->prev_penalty < inherited_penalty)
		ctx->prev_penalty = inherited_penalty;
	ctx->curr_penalty  = 0;
	ctx->burst_time    = 0;
	update_penalty(p);
}

void reset_task_bore(struct task_struct *p)
{
	memset(&p->bore, 0, sizeof(struct bore_ctx));
}

static void update_inherit_type(void)
{
	switch (sched_burst_inherit_type) {
	case 1:
		inherit_penalty_fn = inherit_from_parent;
		break;
	case 2:
		inherit_penalty_fn = inherit_from_ancestor_hub;
		break;
	default:
		inherit_penalty_fn = inherit_none;
	}
}

void __init sched_init_bore(void)
{
	int i;

	printk(KERN_INFO "%s %s by %s (SM8250 tuned)\n",
		SCHED_BORE_PROGNAME, SCHED_BORE_VERSION, SCHED_BORE_AUTHOR);

	for (i = 1; i <= BURST_CACHE_SAMPLE_LIMIT; i++)
		bore_reciprocal_lut[i] = (u32)((0xffffffffULL + i) / i);

	reset_task_bore(&init_task);
	update_inherit_type();
}

static void readjust_all_task_weights(void)
{
	struct task_struct *g, *task;
	struct rq *rq;
	struct rq_flags rf;

	read_lock_irq(&tasklist_lock);
	for_each_process_thread(g, task) {
		if (!task_is_bore_eligible(task))
			continue;
		rq = task_rq_lock(task, &rf);
		update_rq_clock(rq);
		reweight_task_by_prio(task, effective_prio_bore(task));
		task_rq_unlock(rq, task, &rf);
	}
	read_unlock_irq(&tasklist_lock);
}

#ifdef CONFIG_SYSCTL
static int proc_dou8vec_minmax(struct ctl_table *table, int write,
		void *buffer, size_t *lenp, loff_t *ppos)
{
	struct ctl_table tmp;
	unsigned int val;
	int ret;

	if (!table->data || !table->maxlen || table->maxlen != sizeof(u8))
		return -EINVAL;

	val = *(u8 *)table->data;
	tmp = *table;
	tmp.data = &val;
	tmp.maxlen = sizeof(val);

	ret = proc_douintvec_minmax(&tmp, write, buffer, lenp, ppos);
	if (ret)
		return ret;

	if (write) {
		if (val > U8_MAX)
			return -ERANGE;
		*(u8 *)table->data = (u8)val;
	}

	return 0;
}

int sched_bore_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (sched_bore)
		static_branch_enable(&sched_bore_key);
	else
		static_branch_disable(&sched_bore_key);

	readjust_all_task_weights();

	return 0;
}

int sched_burst_inherit_type_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	update_inherit_type();

	return 0;
}

#ifdef CONFIG_SMP
static int sched_burst_cap_scale_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (sched_burst_capacity_scale)
		static_branch_enable(&sched_burst_cap_scale_key);
	else
		static_branch_disable(&sched_burst_cap_scale_key);

	return 0;
}
#endif

static int sched_min_base_slice_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_douintvec(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	sched_update_min_base_slice();

	return 0;
}

static struct ctl_table sched_bore_sysctls[] = {
	{
		.procname	= "sched_bore",
		.data		= &sched_bore,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_bore_update_handler,
		.extra1		= &bore_zero,
		.extra2		= &bore_one,
	},
	{
		.procname	= "sched_burst_inherit_type",
		.data		= &sched_burst_inherit_type,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_burst_inherit_type_update_handler,
		.extra1		= &bore_zero,
		.extra2		= &bore_two,
	},
	{
		.procname	= "sched_burst_smoothness",
		.data		= &sched_burst_smoothness,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= proc_dou8vec_minmax,
		.extra1		= &bore_zero,
		.extra2		= &bore_three,
	},
	{
		.procname	= "sched_burst_penalty_offset",
		.data		= &sched_burst_penalty_offset,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= proc_dou8vec_minmax,
		.extra1		= &bore_zero,
		.extra2		= &maxval_6_bits,
	},
	{
		.procname	= "sched_burst_penalty_scale",
		.data		= &sched_burst_penalty_scale,
		.maxlen		= sizeof(uint),
		.mode		= 0644,
		.proc_handler	= proc_douintvec_minmax,
		.extra1		= &bore_zero,
		.extra2		= &maxval_12_bits,
	},
	{
		.procname	= "sched_burst_cache_lifetime",
		.data		= &sched_burst_cache_lifetime,
		.maxlen		= sizeof(uint),
		.mode		= 0644,
		.proc_handler	= proc_douintvec,
	},
#ifdef CONFIG_SMP
	{
		.procname	= "sched_burst_capacity_scale",
		.data		= &sched_burst_capacity_scale,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_burst_cap_scale_update_handler,
		.extra1		= &bore_zero,
		.extra2		= &bore_one,
	},
#endif
	{
		.procname	= "sched_min_base_slice_ns",
		.data		= &sysctl_sched_min_base_slice,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_min_base_slice_update_handler,
	},
	{
		.procname	= "sched_base_slice_ns",
		.data		= &sysctl_sched_base_slice,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0444,
		.proc_handler	= proc_douintvec,
	},
	{ }
};

static int __init sched_bore_sysctl_init(void)
{
	register_sysctl_init("kernel", sched_bore_sysctls);
	return 0;
}
late_initcall(sched_bore_sysctl_init);

#endif /* CONFIG_SYSCTL */
#endif /* CONFIG_SCHED_BORE */
