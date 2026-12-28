// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, One4Lots. All rights reserved.
 *
 * CPU clock controller driver for the curtana platform.
 *
 * The CPU clusters and the L3 interconnect are driven by the OSM
 * (operating state management) hardware: each cluster exposes a
 * DCVS performance-state register per core, and the frequency /
 * voltage lookup tables live in the hardware itself. This driver
 * programs the OSM registers, registers the CPU and L3 clocks
 * with the clock framework, and provides the cpufreq driver used
 * by the two CPU policies.
 */

#define pr_fmt(fmt) "clk: %s: " fmt, __func__

#include <linux/clk-provider.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/qcom,cpucc-curtana.h>

#include "clk-debug.h"

/* OSM register offsets (per cluster register block) */
#define OSM_ENABLE_REG		0x0
#define OSM_FREQ_REG		0x110
#define OSM_VOLT_REG		0x114
#define OSM_CORE_DCVS_CTRL	0xbc
#define OSM_REG_STRIDE		0x20

#define DCVS_PERF_STATE_DESIRED_REG_0	0x920
#define DCVS_PERF_STATE_DESIRED_REG(n) \
	(DCVS_PERF_STATE_DESIRED_REG_0 + 4 * (n))

#define OSM_TABLE_SIZE		40
#define OSM_INIT_RATE		300000000UL
#define OSM_XO_RATE		19200000UL

struct osm_entry {
	unsigned long frequency;
	u32 volt_uv;
};

struct clk_osm {
	struct device *dev;
	struct clk_hw hw;
	void __iomem *vbase;
	spinlock_t lock;
	bool per_core_dcvs;

	/* Cluster clocks only: filled from the hardware LUT at probe. */
	struct osm_entry *table;
	unsigned int num_entries;
	unsigned long *rate_max;

	/* Per-CPU clocks only. */
	unsigned int core_num;
	unsigned long rate;
	struct clk_osm *cluster;
	cpumask_t related_cpus;
};

static struct clk_osm *osm_cpu_clks[NR_CPUS];

static inline struct clk_osm *to_clk_osm(struct clk_hw *hw)
{
	return container_of(hw, struct clk_osm, hw);
}

static inline void osm_write(struct clk_osm *c, u32 val, u32 offset)
{
	writel_relaxed(val, c->vbase + offset);
}

static inline u32 osm_read(struct clk_osm *c, u32 offset)
{
	return readl_relaxed(c->vbase + offset);
}

/* Make sure a register write has reached the OSM block. */
static inline void osm_barrier(struct clk_osm *c)
{
	readl_relaxed(c->vbase + OSM_ENABLE_REG);
}

static bool osm_is_better_rate(unsigned long req, unsigned long best,
			       unsigned long new)
{
	if (IS_ERR_VALUE(new))
		return false;

	return (req <= new && new < best) || (best < req && best < new);
}

static long osm_round_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long *parent_rate)
{
	struct clk_osm *c;
	unsigned long rrate = 0;
	int i;

	if (!hw)
		return -EINVAL;

	c = to_clk_osm(hw);

	/*
	 * If the rate passed in is 0, return the first frequency in the
	 * table.
	 */
	if (!rate)
		return c->rate_max[0];

	for (i = 0; i < c->num_entries; i++) {
		if (osm_is_better_rate(rate, rrate, c->rate_max[i])) {
			rrate = c->rate_max[i];
			if (rate == rrate)
				break;
		}
	}

	return rrate;
}

static int osm_search_table(struct osm_entry *table, unsigned int entries,
			    unsigned long rate)
{
	unsigned int i;

	for (i = 0; i < entries; i++) {
		if (rate == table[i].frequency)
			return i;
	}

	return -EINVAL;
}

/*
 * Program a hardware performance-state index into the DCVS desired
 * register of the given core (0 for cluster-wide control).
 */
static void osm_set_index(struct clk_osm *c, unsigned int index,
			  unsigned int core_num)
{
	osm_write(c, index, DCVS_PERF_STATE_DESIRED_REG(core_num));
	osm_barrier(c);
}

/* CPU cluster clocks: frequency is programmed by the cpufreq driver. */
static unsigned long osm_cluster_recalc_rate(struct clk_hw *hw,
					     unsigned long parent_rate)
{
	struct clk_osm *c = to_clk_osm(hw);
	unsigned int index;

	index = osm_read(c, DCVS_PERF_STATE_DESIRED_REG(0));
	if (index >= c->num_entries)
		return 0;

	return c->table[index].frequency;
}

static const struct clk_ops clk_ops_osm_cluster = {
	.recalc_rate = osm_cluster_recalc_rate,
	.round_rate = osm_round_rate,
	.debug_init = clk_debug_measure_add,
};

/* L3 clock: programmed through the L3 voter clocks below. */
static int osm_l3_set_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long parent_rate)
{
	struct clk_osm *c = to_clk_osm(hw);
	unsigned long rrate;
	int index;

	rrate = osm_round_rate(hw, rate, NULL);
	if (rate != rrate) {
		dev_err(c->dev, "invalid L3 rate %lu\n", rate);
		return -EINVAL;
	}

	index = osm_search_table(c->table, c->num_entries, rrate);
	if (index < 0) {
		dev_err(c->dev, "cannot set L3 to %lu Hz\n", rate);
		return -EINVAL;
	}

	osm_set_index(c, index, 0);

	return 0;
}

static unsigned long osm_l3_recalc_rate(struct clk_hw *hw,
					unsigned long parent_rate)
{
	struct clk_osm *c = to_clk_osm(hw);
	unsigned int index;

	index = osm_read(c, DCVS_PERF_STATE_DESIRED_REG(0));
	if (index >= c->num_entries)
		return 0;

	return c->table[index].frequency;
}

static const struct clk_ops clk_ops_osm_l3 = {
	.set_rate = osm_l3_set_rate,
	.recalc_rate = osm_l3_recalc_rate,
	.round_rate = osm_round_rate,
	.debug_init = clk_debug_measure_add,
};

/*
 * Per-CPU accounting clocks. Frequency selection for a cluster is
 * done by the cpufreq driver writing the OSM registers directly;
 * these clocks only remember the last requested rate so that
 * clk_get_rate() reports the policy frequency.
 */
static int osm_core_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct clk_osm *c = to_clk_osm(hw);

	c->rate = rate;

	return 0;
}

static unsigned long osm_core_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	struct clk_osm *c = to_clk_osm(hw);

	return c->rate;
}

static long osm_core_round_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long *parent_rate)
{
	return rate;
}

static const struct clk_ops clk_ops_osm_core = {
	.set_rate = osm_core_set_rate,
	.recalc_rate = osm_core_recalc_rate,
	.round_rate = osm_core_round_rate,
};

/*
 * L3 voter clocks. Several clients (the CPU clusters, the GPU and
 * board devices) vote on the L3 frequency; the hardware is always
 * programmed to the highest enabled vote.
 */
struct clk_l3_voter {
	struct clk_hw hw;
	struct clk_init_data init;
	struct list_head entry;
	struct clk_osm *parent;
	unsigned long rate;
	bool enabled;
};

static LIST_HEAD(l3_voter_list);
static DEFINE_MUTEX(l3_voter_lock);

static inline struct clk_l3_voter *to_l3_voter(struct clk_hw *hw)
{
	return container_of(hw, struct clk_l3_voter, hw);
}

static unsigned long l3_voter_aggregate_locked(void)
{
	struct clk_l3_voter *v;
	unsigned long rate = 0;

	list_for_each_entry(v, &l3_voter_list, entry) {
		if (v->enabled && v->rate > rate)
			rate = v->rate;
	}

	return rate;
}

static int l3_voter_apply_locked(struct clk_l3_voter *v)
{
	struct clk_osm *l3 = v->parent;
	unsigned long rate = l3_voter_aggregate_locked();
	int index;

	if (!rate)
		return 0;

	index = osm_search_table(l3->table, l3->num_entries,
				 osm_round_rate(&l3->hw, rate, NULL));
	if (index < 0)
		return -EINVAL;

	osm_set_index(l3, index, 0);

	return 0;
}

static int l3_voter_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct clk_l3_voter *v = to_l3_voter(hw);
	int ret = 0;

	mutex_lock(&l3_voter_lock);
	v->rate = rate;
	if (v->enabled)
		ret = l3_voter_apply_locked(v);
	mutex_unlock(&l3_voter_lock);

	return ret;
}

static int l3_voter_prepare(struct clk_hw *hw)
{
	struct clk_l3_voter *v = to_l3_voter(hw);
	int ret;

	mutex_lock(&l3_voter_lock);
	v->enabled = true;
	ret = l3_voter_apply_locked(v);
	mutex_unlock(&l3_voter_lock);

	return ret;
}

static void l3_voter_unprepare(struct clk_hw *hw)
{
	struct clk_l3_voter *v = to_l3_voter(hw);

	mutex_lock(&l3_voter_lock);
	v->enabled = false;
	l3_voter_apply_locked(v);
	mutex_unlock(&l3_voter_lock);
}

static int l3_voter_is_enabled(struct clk_hw *hw)
{
	return to_l3_voter(hw)->enabled;
}

static long l3_voter_round_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long *parent_rate)
{
	struct clk_hw *parent_hw = clk_hw_get_parent(hw);

	if (!parent_hw)
		return -EINVAL;

	return clk_hw_round_rate(parent_hw, rate);
}

static unsigned long l3_voter_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	return to_l3_voter(hw)->rate;
}

static const struct clk_ops clk_ops_l3_voter = {
	.set_rate = l3_voter_set_rate,
	.prepare = l3_voter_prepare,
	.unprepare = l3_voter_unprepare,
	.is_enabled = l3_voter_is_enabled,
	.round_rate = l3_voter_round_rate,
	.recalc_rate = l3_voter_recalc_rate,
};

#define DEFINE_L3_VOTER(_name) \
	struct clk_l3_voter _name = { \
		.init = { \
			.name = #_name, \
			.ops = &clk_ops_l3_voter, \
			.parent_names = (const char *[]){ "l3_clk" }, \
			.num_parents = 1, \
			.flags = CLK_IGNORE_UNUSED, \
		}, \
	}

static DEFINE_L3_VOTER(l3_cluster0_vote_clk);
static DEFINE_L3_VOTER(l3_cluster1_vote_clk);
static DEFINE_L3_VOTER(l3_misc_vote_clk);
static DEFINE_L3_VOTER(l3_gpu_vote_clk);

static struct clk_osm l3_clk = {
	.hw.init = &(struct clk_init_data){
		.name = "l3_clk",
		.parent_names = (const char *[]){ "bi_tcxo_ao" },
		.num_parents = 1,
		.ops = &clk_ops_osm_l3,
	},
};

static struct clk_osm pwrcl_clk = {
	.hw.init = &(struct clk_init_data){
		.name = "pwrcl_clk",
		.parent_names = (const char *[]){ "bi_tcxo_ao" },
		.num_parents = 1,
		.ops = &clk_ops_osm_cluster,
	},
};

static struct clk_osm perfcl_clk = {
	.hw.init = &(struct clk_init_data){
		.name = "perfcl_clk",
		.parent_names = (const char *[]){ "bi_tcxo_ao" },
		.num_parents = 1,
		.ops = &clk_ops_osm_cluster,
	},
};

#define DEFINE_CPU_CLK(_name, _parent, _core) \
	struct clk_osm _name = { \
		.core_num = _core, \
		.cluster = &_parent, \
		.hw.init = &(struct clk_init_data){ \
			.name = #_name, \
			.parent_names = (const char *[]){ #_parent }, \
			.num_parents = 1, \
			.ops = &clk_ops_osm_core, \
		}, \
	}

static DEFINE_CPU_CLK(cpu0_pwrcl_clk, pwrcl_clk, 0);
static DEFINE_CPU_CLK(cpu1_pwrcl_clk, pwrcl_clk, 1);
static DEFINE_CPU_CLK(cpu2_pwrcl_clk, pwrcl_clk, 2);
static DEFINE_CPU_CLK(cpu3_pwrcl_clk, pwrcl_clk, 3);
static DEFINE_CPU_CLK(cpu4_pwrcl_clk, pwrcl_clk, 4);
static DEFINE_CPU_CLK(cpu5_pwrcl_clk, pwrcl_clk, 5);
static DEFINE_CPU_CLK(cpu6_perfcl_clk, perfcl_clk, 0);
static DEFINE_CPU_CLK(cpu7_perfcl_clk, perfcl_clk, 1);

static struct clk_osm *osm_cpu_map[NR_CPUS] = {
	[0] = &cpu0_pwrcl_clk,
	[1] = &cpu1_pwrcl_clk,
	[2] = &cpu2_pwrcl_clk,
	[3] = &cpu3_pwrcl_clk,
	[4] = &cpu4_pwrcl_clk,
	[5] = &cpu5_pwrcl_clk,
	[6] = &cpu6_perfcl_clk,
	[7] = &cpu7_perfcl_clk,
};

/*
 * Map a logical CPU to its per-CPU OSM clock using the hardware ID
 * from the CPU node "reg" property (MPIDR affinity level 1).
 */
static struct clk_osm *osm_cpu_to_clk(int cpu)
{
	struct device_node *cpu_node;
	const u32 *cell;
	u64 hwid;

	if (osm_cpu_clks[cpu])
		return osm_cpu_clks[cpu];

	cpu_node = of_get_cpu_node(cpu, NULL);
	if (!cpu_node)
		return NULL;

	cell = of_get_property(cpu_node, "reg", NULL);
	if (!cell) {
		pr_err("%s: missing reg property\n", cpu_node->full_name);
		of_node_put(cpu_node);
		return NULL;
	}

	hwid = of_read_number(cell, of_n_addr_cells(cpu_node));
	of_node_put(cpu_node);

	hwid = (hwid >> 8) & 0xff;
	if (hwid >= ARRAY_SIZE(osm_cpu_map)) {
		pr_err("unsupported hardware CPU id %llu\n", hwid);
		return NULL;
	}

	osm_cpu_clks[cpu] = osm_cpu_map[hwid];

	return osm_cpu_clks[cpu];
}

/*
 * Configure the policy for a CPU: pick the per-CPU clock for the
 * policy CPU and the first clock of the cluster (core 0) for
 * cluster-wide DCVS, or the single CPU clock for per-core DCVS.
 * Fills in related_cpus on the returned clock.
 */
static struct clk_osm *osm_configure_policy(struct cpufreq_policy *policy)
{
	struct clk_osm *c, *n;
	int cpu;

	c = osm_cpu_to_clk(policy->cpu);
	if (!c)
		return NULL;

	/* Per-core DCVS: each CPU forms its own policy. */
	if (c->cluster->per_core_dcvs) {
		cpumask_clear(&c->related_cpus);
		cpumask_set_cpu(policy->cpu, &c->related_cpus);
		return c;
	}

	{
		struct clk_osm *first = c;
		cpumask_t related;

		cpumask_clear(&related);
		for_each_possible_cpu(cpu) {
			n = osm_cpu_to_clk(cpu);
			if (!n)
				continue;
			if (n->cluster != c->cluster)
				continue;

			cpumask_set_cpu(cpu, &related);
			if (n->core_num == 0)
				first = n;
		}

		cpumask_copy(&first->related_cpus, &related);
		c = first;
	}

	return c;
}

static int osm_cpufreq_target_index(struct cpufreq_policy *policy,
				    unsigned int index)
{
	struct clk_osm *c = policy->driver_data;

	osm_set_index(c->cluster, index, c->core_num);

	return 0;
}

static unsigned int osm_cpufreq_fast_switch(struct cpufreq_policy *policy,
					    unsigned int target_freq)
{
	int index = policy->cached_resolved_idx;

	if (index < 0)
		return 0;

	osm_cpufreq_target_index(policy, index);

	return policy->freq_table[index].frequency;
}

static unsigned int osm_cpufreq_get(unsigned int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	struct clk_osm *c;
	u32 index;

	if (!policy)
		return 0;

	c = policy->driver_data;
	index = osm_read(c->cluster,
			 DCVS_PERF_STATE_DESIRED_REG(c->core_num));
	if (index >= c->cluster->num_entries)
		return 0;

	return policy->freq_table[index].frequency;
}

static bool osm_dt_find_freq(const u32 *of_table, int of_len, long frequency)
{
	int i;

	if (!of_table)
		return true;

	for (i = 0; i < of_len; i++) {
		if (frequency == of_table[i])
			return true;
	}

	return false;
}

#ifdef CONFIG_ENERGY_MODEL
struct em_freq_power {
	unsigned int freq_khz;
	unsigned long power_mw;
};

/* Per-core power in mW, measured on this platform. */
static const struct em_freq_power em_little[] = {
	{ 576000, 51 },
	{ 768000, 63 },
	{ 1017600, 79 },
	{ 1248000, 95 },
	{ 1324800, 100 },
	{ 1516800, 112 },
	{ 1612800, 122 },
	{ 1708800, 132 },
	{ 1804800, 153 },
};

static const struct em_freq_power em_big[] = {
	{ 652800, 110 },
	{ 825600, 128 },
	{ 979200, 156 },
	{ 1113600, 184 },
	{ 1267200, 213 },
	{ 1555200, 292 },
	{ 1708800, 345 },
	{ 1843200, 388 },
	{ 1900800, 406 },
	{ 1996800, 446 },
	{ 2112000, 530 },
	{ 2208000, 549 },
	{ 2323200, 599 },
};

static const struct em_freq_power *osm_em_get_table(int cpu,
						    unsigned int *size)
{
	if (cpu <= 5) {
		*size = ARRAY_SIZE(em_little);
		return em_little;
	}

	*size = ARRAY_SIZE(em_big);
	return em_big;
}

static int osm_em_active_power(unsigned long *power, unsigned long *freq,
			       struct device *dev)
{
	const struct em_freq_power *table;
	unsigned int size, i;
	int cpu;
	unsigned long freq_khz = *freq / 1000;

	for_each_possible_cpu(cpu) {
		if (get_cpu_device(cpu) == dev)
			break;
	}

	table = osm_em_get_table(cpu, &size);

	for (i = 0; i < size; i++) {
		if (table[i].freq_khz > freq_khz) {
			*freq = (unsigned long)table[i].freq_khz * 1000;
			*power = table[i].power_mw;
			return 0;
		}
	}

	/* Frequency above the table maximum: clamp to the last entry. */
	*freq = (unsigned long)table[size - 1].freq_khz * 1000;
	*power = table[size - 1].power_mw;

	return 0;
}

static struct em_data_callback osm_em_cb = EM_DATA_CB(osm_em_active_power);

static void osm_register_em(struct cpufreq_policy *policy)
{
	unsigned int size;
	struct device *cpu_dev;

	osm_em_get_table(policy->cpu, &size);

	cpu_dev = get_cpu_device(policy->cpu);
	if (!cpu_dev)
		return;

	em_dev_register_perf_domain(cpu_dev, size, &osm_em_cb,
				    policy->cpus, true);
}

#else
static inline void osm_register_em(struct cpufreq_policy *policy) {}
#endif /* CONFIG_ENERGY_MODEL */

/*
 * On CPU hotplug the online CPU is restored to the maximum
 * performance state of its cluster; the governor brings it back
 * down immediately afterwards.
 */
struct osm_cpufreq_boost {
	struct clk_osm *clk;
	unsigned int max_index;
};

static DEFINE_PER_CPU(struct osm_cpufreq_boost, osm_boost_pcpu);

static int osm_cpufreq_cpu_init(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *table;
	struct clk_osm *c;
	struct clk_osm *cluster;
	int ret, of_len = 0;
	unsigned int i;
	u32 *of_table = NULL;
	char tbl_name[] = "qcom,cpufreq-table-##";

	c = osm_configure_policy(policy);
	if (!c) {
		pr_err("no clock for CPU%d\n", policy->cpu);
		return -ENODEV;
	}
	cluster = c->cluster;

	snprintf(tbl_name, sizeof(tbl_name), "qcom,cpufreq-table-%d",
		 policy->cpu);
	if (of_find_property(cluster->dev->of_node, tbl_name, &of_len) &&
	    of_len > 0) {
		of_len /= sizeof(*of_table);

		of_table = kcalloc(of_len, sizeof(*of_table), GFP_KERNEL);
		if (!of_table)
			return -ENOMEM;

		ret = of_property_read_u32_array(cluster->dev->of_node,
						 tbl_name, of_table, of_len);
		if (ret) {
			pr_err("failed to read DT frequency table for CPU%d, err=%d\n",
			       policy->cpu, ret);
			kfree(of_table);
			return ret;
		}
	}

	/*
	 * Build the policy table from the hardware LUT so that table
	 * indices match the OSM performance-state indices programmed
	 * into the DCVS registers. Entries that are missing from the
	 * DT table (or single-core only) are marked invalid.
	 */
	table = kcalloc(cluster->num_entries + 1,
			sizeof(*table), GFP_KERNEL);
	if (!table) {
		kfree(of_table);
		return -ENOMEM;
	}

	for (i = 0; i < cluster->num_entries; i++) {
		u32 data = osm_read(c->cluster,
				    OSM_FREQ_REG + i * OSM_REG_STRIDE);
		u32 core_count = (data & GENMASK(18, 16)) >> 16;
		long frequency = cluster->table[i].frequency;

		table[i].frequency = frequency / 1000;
		table[i].driver_data = table[i].frequency;

		if (!osm_dt_find_freq(of_table, of_len, table[i].frequency))
			table[i].frequency = CPUFREQ_ENTRY_INVALID;

		if (core_count == 1)
			table[i].frequency = CPUFREQ_ENTRY_INVALID;

		/* Two identical frequencies in a row end the table. */
		if (i > 0 && table[i - 1].driver_data == table[i].driver_data) {
			struct cpufreq_frequency_table *prev = &table[i - 1];

			if (prev->frequency == CPUFREQ_ENTRY_INVALID) {
				prev->flags = CPUFREQ_BOOST_FREQ;
				prev->frequency = prev->driver_data;
			}
			break;
		}
	}
	table[i].frequency = CPUFREQ_TABLE_END;

	policy->freq_table = table;

	policy->dvfs_possible_from_any_cpu = true;
	policy->fast_switch_possible = true;
	policy->driver_data = c;

	{
		unsigned int cpu, max_idx = 0;
		struct cpufreq_frequency_table *pos;

		cpufreq_for_each_valid_entry(pos, policy->freq_table)
			max_idx = pos - policy->freq_table;

		for_each_cpu(cpu, policy->cpus) {
			struct osm_cpufreq_boost *b =
				&per_cpu(osm_boost_pcpu, cpu);

			b->clk = c;
			b->max_index = max_idx;
		}
	}

	cpumask_copy(policy->cpus, &c->related_cpus);

	kfree(of_table);
	osm_register_em(policy);

	return 0;
}

static int osm_cpufreq_cpu_exit(struct cpufreq_policy *policy)
{
	kfree(policy->freq_table);
	policy->freq_table = NULL;

	return 0;
}

static struct freq_attr *osm_cpufreq_attr[] = {
	&cpufreq_freq_attr_scaling_available_freqs,
	&cpufreq_freq_attr_scaling_boost_freqs,
	NULL
};

static int osm_cpuhp_online(unsigned int cpu)
{
	struct osm_cpufreq_boost *b = &per_cpu(osm_boost_pcpu, cpu);

	if (!b->clk)
		return 0;

	osm_set_index(b->clk->cluster, b->max_index, b->clk->core_num);

	return 0;
}

static struct cpufreq_driver osm_cpufreq_driver = {
	.flags = CPUFREQ_STICKY | CPUFREQ_NEED_INITIAL_FREQ_CHECK |
		 CPUFREQ_HAVE_GOVERNOR_PER_POLICY,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = osm_cpufreq_target_index,
	.get = osm_cpufreq_get,
	.init = osm_cpufreq_cpu_init,
	.exit = osm_cpufreq_cpu_exit,
	.fast_switch = osm_cpufreq_fast_switch,
	.name = "curtana-cpufreq",
	.attr = osm_cpufreq_attr,
	.boost_enabled = true,
};

/* Read one cluster's hardware frequency/voltage LUT. */
static int osm_read_lut(struct platform_device *pdev, struct clk_osm *c)
{
	unsigned int i, entries = OSM_TABLE_SIZE;

	c->dev = &pdev->dev;
	c->table = devm_kcalloc(&pdev->dev, OSM_TABLE_SIZE,
				sizeof(*c->table), GFP_KERNEL);
	if (!c->table)
		return -ENOMEM;

	for (i = 0; i < OSM_TABLE_SIZE; i++) {
		u32 data, src, lval;

		data = osm_read(c, OSM_FREQ_REG + i * OSM_REG_STRIDE);
		src = (data & GENMASK(31, 30)) >> 30;
		lval = data & GENMASK(7, 0);

		if (!src)
			c->table[i].frequency = OSM_INIT_RATE;
		else
			c->table[i].frequency = OSM_XO_RATE * lval;

		data = osm_read(c, OSM_VOLT_REG + i * OSM_REG_STRIDE);
		c->table[i].volt_uv = (data & GENMASK(11, 0)) * 1000;

		/* Repeated frequency entries mark the end of the LUT. */
		if (i > 0 && entries == OSM_TABLE_SIZE &&
		    c->table[i].frequency == c->table[i - 1].frequency)
			entries = i;
	}

	c->rate_max = devm_kcalloc(&pdev->dev, entries,
					    sizeof(unsigned long), GFP_KERNEL);
	if (!c->rate_max)
		return -ENOMEM;

	for (i = 0; i < entries; i++)
		c->rate_max[i] = c->table[i].frequency;

	c->num_entries = entries;

	return 0;
}

static int osm_add_opps(struct clk_osm *c, struct device **devs, int count)
{
	unsigned int i;
	int j, ret;

	for (i = 0; i < c->num_entries; i++) {
		unsigned long rate = c->table[i].frequency;
		u32 uv = c->table[i].volt_uv;

		if (!uv) {
			dev_warn(c->dev, "no voltage for %lu Hz\n", rate);
			return -EINVAL;
		}

		for (j = 0; j < count; j++) {
			ret = dev_pm_opp_add(devs[j], rate, uv);
			if (ret && ret != -EEXIST) {
				dev_warn(c->dev,
					 "failed to add OPP for %lu Hz: %d\n",
					 rate, ret);
				return ret;
			}
		}
	}

	return 0;
}

static int osm_populate_opps(struct platform_device *pdev)
{
	struct device **l3_devs;
	struct device_node *np = pdev->dev.of_node;
	struct device_node *dev_node;
	struct platform_device *l3_pdev;
	int cpu, count, i, ret;

	for_each_possible_cpu(cpu) {
		struct clk_osm *c = osm_cpu_to_clk(cpu);
		struct device *cpu_dev;

		if (!c) {
			dev_err(&pdev->dev, "no clock for CPU%d\n", cpu);
			return -ENODEV;
		}

		cpu_dev = get_cpu_device(cpu);
		if (cpu_dev && osm_add_opps(c->cluster, &cpu_dev, 1))
			dev_warn(&pdev->dev, "failed to add OPPs for CPU%d\n",
				 cpu);
	}

	count = of_count_phandle_with_args(np, "l3-devs", NULL);
	if (count <= 0)
		return 0;

	l3_devs = kcalloc(count, sizeof(*l3_devs), GFP_KERNEL);
	if (!l3_devs)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		dev_node = of_parse_phandle(np, "l3-devs", i);
		if (!dev_node) {
			ret = -ENODEV;
			goto out_free;
		}

		l3_pdev = of_find_device_by_node(dev_node);
		of_node_put(dev_node);
		if (!l3_pdev) {
			ret = -ENODEV;
			goto out_free;
		}

		l3_devs[i] = &l3_pdev->dev;
	}

	if (osm_add_opps(&l3_clk, l3_devs, count))
		dev_warn(&pdev->dev, "failed to add L3 OPPs\n");

	ret = 0;
out_free:
	kfree(l3_devs);

	return ret;
}

static struct clk_hw *osm_clk_hws[] = {
	[L3_CLUSTER0_VOTE_CLK] = &l3_cluster0_vote_clk.hw,
	[L3_CLUSTER1_VOTE_CLK] = &l3_cluster1_vote_clk.hw,
	[L3_MISC_VOTE_CLK] = &l3_misc_vote_clk.hw,
	[L3_GPU_VOTE_CLK] = &l3_gpu_vote_clk.hw,
	[L3_CLK] = &l3_clk.hw,
	[CPU0_PWRCL_CLK] = &cpu0_pwrcl_clk.hw,
	[CPU1_PWRCL_CLK] = &cpu1_pwrcl_clk.hw,
	[CPU2_PWRCL_CLK] = &cpu2_pwrcl_clk.hw,
	[CPU3_PWRCL_CLK] = &cpu3_pwrcl_clk.hw,
	[CPU4_PWRCL_CLK] = &cpu4_pwrcl_clk.hw,
	[CPU5_PWRCL_CLK] = &cpu5_pwrcl_clk.hw,
	[PWRCL_CLK] = &pwrcl_clk.hw,
	[CPU6_PERFCL_CLK] = &cpu6_perfcl_clk.hw,
	[CPU7_PERFCL_CLK] = &cpu7_perfcl_clk.hw,
	[PERFCL_CLK] = &perfcl_clk.hw,
};

static int osm_map_resource(struct platform_device *pdev,
			    struct clk_osm *c, const char *name)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res) {
		dev_err(&pdev->dev, "missing %s resource\n", name);
		return -ENODEV;
	}

	c->vbase = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(c->vbase))
		return PTR_ERR(c->vbase);

	return 0;
}

static int cpucc_curtana_probe(struct platform_device *pdev)
{
	struct clk_onecell_data *clk_data;
	struct clk *clk;
	struct clk_l3_voter *voters[] = {
		&l3_cluster0_vote_clk,
		&l3_cluster1_vote_clk,
		&l3_misc_vote_clk,
		&l3_gpu_vote_clk,
	};
	u32 val;
	int ret, i;

	clk_data = devm_kzalloc(&pdev->dev, sizeof(*clk_data), GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	clk_data->clks = devm_kcalloc(&pdev->dev, ARRAY_SIZE(osm_clk_hws),
				      sizeof(struct clk *), GFP_KERNEL);
	if (!clk_data->clks)
		return -ENOMEM;
	clk_data->clk_num = ARRAY_SIZE(osm_clk_hws);

	ret = osm_map_resource(pdev, &l3_clk, "osm_l3_base");
	if (ret)
		return ret;
	ret = osm_map_resource(pdev, &pwrcl_clk, "osm_pwrcl_base");
	if (ret)
		return ret;
	ret = osm_map_resource(pdev, &perfcl_clk, "osm_perfcl_base");
	if (ret)
		return ret;

	l3_clk.dev = &pdev->dev;
	pwrcl_clk.dev = &pdev->dev;
	perfcl_clk.dev = &pdev->dev;
	pwrcl_clk.cluster = &pwrcl_clk;
	perfcl_clk.cluster = &perfcl_clk;
	l3_clk.cluster = &l3_clk;

	for (i = 0; i < ARRAY_SIZE(voters); i++)
		voters[i]->parent = &l3_clk;

	spin_lock_init(&l3_clk.lock);
	spin_lock_init(&pwrcl_clk.lock);
	spin_lock_init(&perfcl_clk.lock);

	val = osm_read(&pwrcl_clk, OSM_CORE_DCVS_CTRL);
	if (val & BIT(0))
		pwrcl_clk.per_core_dcvs = true;
	val = osm_read(&perfcl_clk, OSM_CORE_DCVS_CTRL);
	if (val & BIT(0))
		perfcl_clk.per_core_dcvs = true;

	for (i = 0; i < ARRAY_SIZE(osm_cpu_map); i++) {
		struct clk_osm *cpu_clk = osm_cpu_map[i];

		cpu_clk->dev = &pdev->dev;
		cpu_clk->vbase = cpu_clk->cluster->vbase;
	}

	ret = osm_read_lut(pdev, &l3_clk);
	if (ret)
		return ret;
	ret = osm_read_lut(pdev, &pwrcl_clk);
	if (ret)
		return ret;
	ret = osm_read_lut(pdev, &perfcl_clk);
	if (ret)
		return ret;

	/* Register all clocks in onecell index order. */
	for (i = 0; i < ARRAY_SIZE(osm_clk_hws); i++) {
		if (!osm_clk_hws[i])
			continue;

		clk = devm_clk_register(&pdev->dev, osm_clk_hws[i]);
		if (IS_ERR(clk)) {
			dev_err(&pdev->dev,
				"unable to register clock at index %d\n", i);
			return PTR_ERR(clk);
		}
		clk_data->clks[i] = clk;
	}

	ret = of_clk_add_provider(pdev->dev.of_node, of_clk_src_onecell_get,
				  clk_data);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(voters); i++)
		list_add_tail(&voters[i]->entry, &l3_voter_list);

	clk_prepare_enable(clk_data->clks[L3_CLUSTER0_VOTE_CLK]);
	clk_prepare_enable(clk_data->clks[L3_CLUSTER1_VOTE_CLK]);
	clk_prepare_enable(clk_data->clks[L3_MISC_VOTE_CLK]);
	clk_prepare_enable(clk_data->clks[L3_GPU_VOTE_CLK]);

	ret = osm_populate_opps(pdev);
	if (ret)
		dev_warn(&pdev->dev, "failed to populate OPP tables: %d\n",
			 ret);

	ret = cpufreq_register_driver(&osm_cpufreq_driver);
	if (ret)
		return ret;

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE, "curtana-cpufreq:online",
					osm_cpuhp_online, NULL);
	if (ret)
		dev_warn(&pdev->dev, "CPUHP callback setup failed: %d\n", ret);

	dev_info(&pdev->dev, "Registered OSM clocks and cpufreq driver\n");

	return 0;
}

static const struct of_device_id cpucc_curtana_match_table[] = {
	{ .compatible = "qcom,curtana-cpu-osm" },
	{ .compatible = "qcom,clk-cpu-osm-atoll" },
	{ }
};
MODULE_DEVICE_TABLE(of, cpucc_curtana_match_table);

static struct platform_driver cpucc_curtana_driver = {
	.probe = cpucc_curtana_probe,
	.driver = {
		.name = "curtana-cpucc",
		.owner = THIS_MODULE,
		.of_match_table = cpucc_curtana_match_table,
	},
};

static int __init cpucc_curtana_init(void)
{
	return platform_driver_register(&cpucc_curtana_driver);
}
subsys_initcall(cpucc_curtana_init);

static void __exit cpucc_curtana_exit(void)
{
	platform_driver_unregister(&cpucc_curtana_driver);
}
module_exit(cpucc_curtana_exit);

MODULE_DESCRIPTION("QTI CPUCC curtana Driver");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:curtana-cpucc");
