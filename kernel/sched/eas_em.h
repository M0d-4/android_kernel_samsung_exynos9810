/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mainline-style Energy Aware Scheduling wake-up placement, backported to
 * 4.9 from android-mainline (kernel/sched/fair.c: find_energy_efficient_cpu(),
 * compute_energy(), cpu_util_next()) and adapted to the Exynos EHMP tree.
 *
 * #included from fair.c (after task_util_est() and before
 * select_task_rq_fair()) because it uses fair.c-static helpers.
 *
 *  - performance domains live on the root domain (rd->pd, built in
 *    core.c:build_perf_domains() from the Energy Model);
 *  - the tipping point is rd->overutilized, the flag EHMP already keeps;
 *  - energy is estimated from schedutil's view of utilization
 *    (schedutil_cpu_util(): ENERGY_UTIL for the work done, FREQUENCY_UTIL for
 *    the frequency the domain would run at);
 *  - the Energy Model is filled from the device tree sched-energy-costs
 *    tables (sge_array): core-level busy cost + the cluster-level busy cost
 *    spread over the CPUs of the cluster. Frequencies are derived from the
 *    capacity states (freq = fmax * cap / cap_max), which is what the EM
 *    needs to map utilization to an operating point.
 *
 * Runtime switch: /proc/sys/kernel/sched_eas_em (default 1). EHMP keeps
 * handling everything EAS declines (-1): over-utilized, no EM/schedutil, etc.
 */
#ifdef CONFIG_SCHED_EAS_EM

#include <linux/cpufreq.h>
#include <linux/sched_energy.h>

unsigned int sysctl_sched_eas_em = 1;

/* schedtune_cpu_margin() is static to fair.c; schedutil_cpu_util() needs it */
long sched_eas_cpu_margin(unsigned long util, int cpu)
{
	return schedtune_cpu_margin(util, cpu);
}

/*
 * Capacity state @idx of @cpu: capacity and power (core cost plus the
 * cluster cost amortized over the CPUs of the cluster).
 */
static bool eas_em_state(int cpu, int idx, unsigned long *cap,
			 unsigned long *power)
{
	struct sched_group_energy *core = sge_array[cpu][SD_LEVEL0];
	struct sched_group_energy *cluster = sge_array[cpu][SD_LEVEL1];

	if (!core || idx >= core->nr_cap_states)
		return false;

	*cap = core->cap_states[idx].cap;
	*power = core->cap_states[idx].power;

	if (cluster && cluster->nr_cap_states == core->nr_cap_states)
		*power += cluster->cap_states[idx].power /
			  max(1U, cpumask_weight(cpu_coregroup_mask(cpu)));

	if (!*power)
		*power = 1;

	return true;
}

static int eas_em_active_power(unsigned long *power, unsigned long *freq,
			       int cpu)
{
	struct sched_group_energy *core = sge_array[cpu][SD_LEVEL0];
	struct cpufreq_policy *policy;
	unsigned long cap, pwr, cap_max, fmax;
	int i, nr;

	if (!core || !core->nr_cap_states)
		return -EINVAL;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -EINVAL;
	fmax = policy->cpuinfo.max_freq;
	cpufreq_cpu_put(policy);

	nr = core->nr_cap_states;
	cap_max = core->cap_states[nr - 1].cap;
	if (!fmax || !cap_max)
		return -EINVAL;

	/* lowest state whose derived frequency is >= *freq */
	for (i = 0; i < nr; i++) {
		unsigned long f;

		if (!eas_em_state(cpu, i, &cap, &pwr))
			return -EINVAL;
		f = DIV_ROUND_UP(fmax * cap, cap_max);
		if (f >= *freq) {
			*freq = f;
			*power = pwr;
			return 0;
		}
	}

	return -EINVAL;
}

/* Register the Energy Model of every cpufreq policy that has none yet. */
static void eas_em_register_all(void)
{
	struct em_data_callback cb = EM_DATA_CB(eas_em_active_power);
	int cpu;

	for_each_possible_cpu(cpu) {
		struct sched_group_energy *core = sge_array[cpu][SD_LEVEL0];
		struct cpufreq_policy *policy;
		cpumask_var_t span;
		int ret;

		if (em_cpu_get(cpu) || !core)
			continue;

		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;

		if (!zalloc_cpumask_var(&span, GFP_KERNEL)) {
			cpufreq_cpu_put(policy);
			return;
		}
		cpumask_copy(span, policy->related_cpus);
		cpufreq_cpu_put(policy);

		ret = em_register_perf_domain(span, core->nr_cap_states, &cb);
		if (ret && ret != -EEXIST)
			pr_warn("sched-eas-em: EM registration of %*pbl failed (%d)\n",
				cpumask_pr_args(span), ret);
		free_cpumask_var(span);
	}
}

/*
 * Perf domains are rebuilt from process context: they need the hotplug and
 * sched-domain locks, and callers (governor start) may not take them.
 */
static void eas_em_rebuild_workfn(struct work_struct *work)
{
	eas_em_register_all();
	rebuild_sched_domains_energy();
}
static DECLARE_WORK(eas_em_rebuild_work, eas_em_rebuild_workfn);

void sched_eas_em_rebuild(void)
{
	schedule_work(&eas_em_rebuild_work);
}

/* A task fits when it uses less than ~80% of the CPU capacity. */
#define eas_em_fits_capacity(util, cap)	((cap) * 1024 > (util) * 1280)

/*
 * Utilization of @cpu if @p were (or stayed) enqueued on @dst_cpu.
 */
static unsigned long eas_em_cpu_util_next(int cpu, struct task_struct *p,
					   int dst_cpu)
{
	unsigned long util = cpu_util(cpu);

	if (task_cpu(p) == cpu && dst_cpu != cpu)
		util -= min(util, task_util(p));
	else if (task_cpu(p) != cpu && dst_cpu == cpu)
		util += task_util(p);

	return min(util, capacity_orig_of(cpu));
}

/*
 * Estimate the energy of perf domain @pd if @p ran on @dst_cpu
 * (@dst_cpu == -1: energy without @p).
 *
 * The domain frequency is set by its most utilized CPU, as schedutil would
 * (FREQUENCY_UTIL); the energy then scales with the actual work of each CPU
 * (ENERGY_UTIL).
 */
static unsigned long eas_em_compute_energy(struct task_struct *p, int dst_cpu,
					   struct perf_domain *pd)
{
	const struct cpumask *pd_mask = perf_domain_span(pd);
	unsigned long cpu_cap = capacity_orig_of(cpumask_first(pd_mask));
	unsigned long max_util = 0, sum_util = 0;
	int cpu;

	for_each_cpu_and(cpu, pd_mask, cpu_online_mask) {
		unsigned long util_cfs = eas_em_cpu_util_next(cpu, p, dst_cpu);

		sum_util += schedutil_cpu_util(cpu, util_cfs, cpu_cap,
					       ENERGY_UTIL);
		max_util = max(max_util, schedutil_cpu_util(cpu, util_cfs,
					       cpu_cap, FREQUENCY_UTIL));
	}

	return em_pd_energy(pd->em_pd, max_util, sum_util, cpu_cap);
}

/*
 * find_energy_efficient_cpu(): wake-up placement. Returns the most energy
 * efficient CPU for @p, @prev_cpu if no CPU saves a meaningful (>6%) amount
 * of energy, or -1 if EAS can't be used right now (no perf domains, system
 * over-utilized) and the caller must fall back to the regular path.
 */
static int find_energy_efficient_cpu(struct task_struct *p, int prev_cpu)
{
	unsigned long prev_delta = ULONG_MAX, best_delta = ULONG_MAX;
	struct root_domain *rd = cpu_rq(prev_cpu)->rd;
	unsigned long base_energy = 0;
	int cpu, best_energy_cpu = prev_cpu;
	struct perf_domain *pd;

	rcu_read_lock();
	pd = rcu_dereference(rd->pd);
	if (!pd || READ_ONCE(rd->overutilized))
		goto fail;

	if (!task_util_est(p))
		goto unlock;

	for (; pd; pd = pd->next) {
		unsigned long cur_delta, spare_cap, max_spare_cap = 0;
		unsigned long base_energy_pd;
		int max_spare_cap_cpu = -1;

		/* Compute the 'base' energy of the pd, without @p */
		base_energy_pd = eas_em_compute_energy(p, -1, pd);
		base_energy += base_energy_pd;

		for_each_cpu_and(cpu, perf_domain_span(pd), rd->span) {
			unsigned long util, cpu_cap;

			if (!cpumask_test_cpu(cpu, tsk_cpus_allowed(p)) ||
			    !cpu_active(cpu))
				continue;

			util = eas_em_cpu_util_next(cpu, p, cpu);
			cpu_cap = capacity_of(cpu);
			spare_cap = cpu_cap - min(cpu_cap, util);

			/* Skip CPUs that would become over-utilized. */
			if (!eas_em_fits_capacity(util, cpu_cap))
				continue;

			/* Always use prev_cpu as a candidate. */
			if (cpu == prev_cpu) {
				prev_delta = eas_em_compute_energy(p, prev_cpu, pd);
				prev_delta -= base_energy_pd;
				best_delta = min(best_delta, prev_delta);
			}

			/*
			 * Highest spare capacity in the domain: placing @p
			 * there minimizes the frequency increase.
			 */
			if (spare_cap > max_spare_cap) {
				max_spare_cap = spare_cap;
				max_spare_cap_cpu = cpu;
			}
		}

		/* Evaluate the energy impact of using this CPU. */
		if (max_spare_cap_cpu >= 0 && max_spare_cap_cpu != prev_cpu) {
			cur_delta = eas_em_compute_energy(p, max_spare_cap_cpu, pd);
			cur_delta -= base_energy_pd;
			if (cur_delta < best_delta) {
				best_delta = cur_delta;
				best_energy_cpu = max_spare_cap_cpu;
			}
		}
	}
unlock:
	rcu_read_unlock();

	/*
	 * Pick the best CPU if prev_cpu cannot be used, or if it saves at
	 * least 6% of the total energy used by the system.
	 */
	if (prev_delta == ULONG_MAX)
		return best_energy_cpu;

	if ((prev_delta - best_delta) > ((prev_delta + base_energy) >> 4))
		return best_energy_cpu;

	return prev_cpu;

fail:
	rcu_read_unlock();
	return -1;
}

#else /* !CONFIG_SCHED_EAS_EM */
static inline int find_energy_efficient_cpu(struct task_struct *p, int prev_cpu)
{
	return -1;
}
#endif /* CONFIG_SCHED_EAS_EM */
