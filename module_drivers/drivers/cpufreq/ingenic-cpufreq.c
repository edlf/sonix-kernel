#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pm_opp.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/regulator/consumer.h>

#define PARENT_APLL     1
#define PARENT_MPLL     2
#define BIU_FREQ_THRESHOLD  750000000

struct ingenic_cpufreq_soc {
	unsigned long biu_threshold;
	/*
	 * Only steps that divide APLL: the CPU never leaves the source the
	 * bootloader gave it. On the X1600 (HiBy R1, 2026-12-14) switching
	 * the CPU between APLL and MPLL from here hung the SoC at random
	 * (watchdog reset, no oops), even 552 <-> 700 MHz, while APLL-only
	 * divider changes ran clean.
	 */
	bool apll_only;
};

static const struct ingenic_cpufreq_soc x2000_soc = {
	.biu_threshold = BIU_FREQ_THRESHOLD,
};

/* X1600: L2 always at CPU/2, as the bootloader sets it */
static const struct ingenic_cpufreq_soc x1600_soc = {
	.biu_threshold = 0,
	.apll_only = true,
};

struct ingenic_cpufreq {
	struct device *dev;
	unsigned int latency;
	struct cpufreq_frequency_table *freq_table_dt;
	struct cpufreq_frequency_table *freq_table;
	unsigned int freq_count;
	struct mutex mutex;

	struct clk *mux;
	struct clk *mclk;
	struct clk *sclka;
	struct clk *clk_cpu_l2c_x1;
	struct clk *clk_cpu_l2c_x2;
	unsigned int arate;
	unsigned int mrate;

	struct regulator *regulator;
	unsigned long biu_threshold;
	bool apll_only;
};

static struct ingenic_cpufreq *ingenic_cpufreq;

#ifdef CONFIG_SMP
static unsigned long lpj_ref;
static int ingenic_cpu_freq_notifier(struct notifier_block *nb, unsigned long val, void *data)
{
	struct cpufreq_freqs *freqs =  data;
	static unsigned int lpj_ref_freq;

	if (val == CPUFREQ_PRECHANGE) {
		lpj_ref = loops_per_jiffy;
	}

	if (val == CPUFREQ_POSTCHANGE) {
		lpj_ref_freq = freqs->old;
		loops_per_jiffy = cpufreq_scale(lpj_ref, lpj_ref_freq, freqs->new);
	}

	return NOTIFY_OK;
}

static struct notifier_block ingenic_cpufreq_notifier_block = {
	.notifier_call = ingenic_cpu_freq_notifier,
};
#endif

static void ingenic_cpufreq_get_freq_table(void)
{
	unsigned int a_rate = ingenic_cpufreq->arate;
	unsigned int m_rate = ingenic_cpufreq->mrate;
	unsigned int div[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	unsigned int count = 0, dt_freq;
	int i, j;

	for (i = 0; i < ingenic_cpufreq->freq_count; i++) {
		unsigned int parent = 0;

		dt_freq = ingenic_cpufreq->freq_table_dt[i].frequency * 1000;
		/*
		 * The bootloader's APLL is the ceiling: an MPLL step is only
		 * used below it (MPLL/1 would otherwise overclock a stock
		 * APLL), and APLL is preferred when both divide.
		 */
		if (dt_freq > a_rate)
			continue;
		for (j = 0; j < 16 && !parent; j++)
			if (dt_freq == a_rate / div[j])
				parent = PARENT_APLL;
		for (j = 0; j < 16 && !parent && !ingenic_cpufreq->apll_only; j++)
			if (dt_freq == m_rate / div[j])
				parent = PARENT_MPLL;
		if (!parent)
			continue;

		ingenic_cpufreq->freq_table[count].frequency = ingenic_cpufreq->freq_table_dt[i].frequency;
		ingenic_cpufreq->freq_table[count].driver_data = parent;
		ingenic_cpufreq->freq_table[count].flags = ingenic_cpufreq->freq_table_dt[i].flags;
		count++;
	}
	ingenic_cpufreq->freq_count = count;

	ingenic_cpufreq->freq_table[count].driver_data = count;
	ingenic_cpufreq->freq_table[count].frequency = CPUFREQ_TABLE_END;

}

/*
 * CPU and L2 share one bus divider pair: above the BIU threshold L2 runs at
 * CPU/2 (div_cpu_l2c_x2), below it at CPU rate (div_cpu_l2c_x1).
 */
static struct clk *ingenic_cpufreq_div(unsigned long rate)
{
	if (rate > ingenic_cpufreq->biu_threshold)
		return ingenic_cpufreq->clk_cpu_l2c_x2;
	return ingenic_cpufreq->clk_cpu_l2c_x1;
}

static int ingenic_cpufreq_set_voltage(unsigned long freq)
{
	struct dev_pm_opp *opp;
	unsigned long v;
	int ret;

	if (!ingenic_cpufreq->regulator)
		return 0;

	opp = dev_pm_opp_find_freq_exact(ingenic_cpufreq->dev, freq, true);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	v = dev_pm_opp_get_voltage(opp);
	dev_pm_opp_put(opp);

	ret = regulator_set_voltage(ingenic_cpufreq->regulator, v, v);
	if (ret)
		dev_err(ingenic_cpufreq->dev, "cannot set %lu uV for %lu kHz: %d\n",
			v, freq / 1000, ret);
	return ret;
}

static int ingenic_cpufreq_init(struct cpufreq_policy *policy)
{
	ingenic_cpufreq->mclk = clk_get(NULL, "mpll");
	ingenic_cpufreq->sclka = clk_get(NULL, "sclka");
	ingenic_cpufreq->mux = clk_get(NULL, "mux_cpu_l2c");
	ingenic_cpufreq->clk_cpu_l2c_x1 = clk_get(NULL, "div_cpu_l2c_x1");
	ingenic_cpufreq->clk_cpu_l2c_x2 = clk_get(NULL, "div_cpu_l2c_x2");

	if (IS_ERR(ingenic_cpufreq->mclk) || IS_ERR(ingenic_cpufreq->sclka) ||
	    IS_ERR(ingenic_cpufreq->mux) ||
	    IS_ERR(ingenic_cpufreq->clk_cpu_l2c_x1) ||
	    IS_ERR(ingenic_cpufreq->clk_cpu_l2c_x2)) {
		dev_err(ingenic_cpufreq->dev, "missing CPU clocks\n");
		return -ENODEV;
	}

	/*
	 * The DT table may list steps for several APLL rates (the bootloader
	 * decides APLL); only those that divide the running APLL or MPLL are
	 * kept.
	 */
	ingenic_cpufreq->arate = clk_get_rate(ingenic_cpufreq->sclka);
	ingenic_cpufreq->mrate = clk_get_rate(ingenic_cpufreq->mclk);
	ingenic_cpufreq_get_freq_table();
	dev_info(ingenic_cpufreq->dev, "APLL %u MHz, MPLL %u MHz: %u of the DT steps usable\n",
		 ingenic_cpufreq->arate / 1000000, ingenic_cpufreq->mrate / 1000000,
		 ingenic_cpufreq->freq_count);
	if (!ingenic_cpufreq->freq_count)
		return -ENODEV;

	policy->clk = ingenic_cpufreq_div(ingenic_cpufreq->arate);
	policy->freq_table = ingenic_cpufreq->freq_table;
	policy->cpuinfo.transition_latency = ingenic_cpufreq->latency;
	cpumask_setall(policy->cpus);
	return 0;
}

static int ingenic_cpufreq_target(struct cpufreq_policy *policy, unsigned int index)
{
	struct cpufreq_frequency_table *freq_table = ingenic_cpufreq->freq_table;
	unsigned long freq_new, freq_old, freq_now;
	struct clk *clk_cpu_l2c, *parent;
	int ret = 0;

	mutex_lock(&ingenic_cpufreq->mutex);
	freq_new = freq_table[index].frequency * 1000UL;
	freq_old = clk_get_rate(policy->clk);
	if (freq_old == freq_new)
		goto out;

	parent = freq_table[index].driver_data == PARENT_MPLL ?
		 ingenic_cpufreq->mclk : ingenic_cpufreq->sclka;
	clk_cpu_l2c = ingenic_cpufreq_div(freq_new);

	if (freq_new > freq_old) {
		ret = ingenic_cpufreq_set_voltage(freq_new);
		if (ret)
			goto out;
	}

	/*
	 * Pick the divider under the old parent first (it rounds down), then
	 * switch the mux, then set the final divider: the CPU never runs
	 * far above the target while the parent changes.
	 */
	clk_set_rate(clk_cpu_l2c, freq_new);
	if (!clk_is_match(clk_get_parent(ingenic_cpufreq->mux), parent))
		clk_set_parent(ingenic_cpufreq->mux, parent);
	clk_set_rate(clk_cpu_l2c, freq_new);

	if (freq_new < freq_old)
		ingenic_cpufreq_set_voltage(freq_new);

	policy->clk = clk_cpu_l2c;

	freq_now = clk_get_rate(clk_cpu_l2c);
	if (freq_now != freq_new)
		dev_warn(ingenic_cpufreq->dev, "%lu -> %lu kHz gave %lu kHz\n",
			 freq_old / 1000, freq_new / 1000, freq_now / 1000);
out:
	mutex_unlock(&ingenic_cpufreq->mutex);
	return ret;
}

static int ingenic_cpufreq_suspend(struct cpufreq_policy *policy)
{
	return 0;
}

static int ingenic_cpufreq_resume(struct cpufreq_policy *policy)
{
	return 0;
}

static struct cpufreq_driver ingenic_cpufreq_driver = {
	.name       = "ingenic-cpufreq",
	.flags      = CPUFREQ_NEED_INITIAL_FREQ_CHECK,
	.init       = ingenic_cpufreq_init,
	.verify     = cpufreq_generic_frequency_table_verify,
	.target_index   = ingenic_cpufreq_target,
	.get        = cpufreq_generic_get,
	.suspend    = ingenic_cpufreq_suspend,
	.resume     = ingenic_cpufreq_resume,
};

static const struct of_device_id ingenic_cpufreq_match[] = {
	{.compatible = "ingenic,x1600-cpufreq", .data = &x1600_soc,},
	{.compatible = "ingenic,x2000-cpufreq", .data = &x2000_soc,},
	{.compatible = "ingenic,m300-cpufreq", .data = &x2000_soc,},
	{.compatible = "ingenic,x2500-cpufreq", .data = &x2000_soc,},
	{},
};

MODULE_DEVICE_TABLE(of, ingenic_cpufreq_match);

static int ingenic_cpufreq_probe(struct platform_device *pdev)
{
	int ret;
	struct device_node *np;
	const struct ingenic_cpufreq_soc *soc;

	np = pdev->dev.of_node;
	if (!np) {
		return -ENODEV;
	}

	ingenic_cpufreq = devm_kzalloc(&pdev->dev, sizeof(struct ingenic_cpufreq), GFP_KERNEL);
	if (!ingenic_cpufreq) {
		ret = -ENOMEM;
		goto err_put_node;
	}

	ingenic_cpufreq->dev = &pdev->dev;
	soc = of_device_get_match_data(&pdev->dev);
	ingenic_cpufreq->biu_threshold = soc->biu_threshold;
	ingenic_cpufreq->apll_only = soc->apll_only;
	ingenic_cpufreq->latency = 4000;

	ret = dev_pm_opp_of_add_table(ingenic_cpufreq->dev);
	if (ret) {
		dev_err(ingenic_cpufreq->dev, "failed to init OPP table : %d\n", ret);
		goto err_put_node;
	}

	ret = dev_pm_opp_init_cpufreq_table(ingenic_cpufreq->dev, &ingenic_cpufreq->freq_table_dt);
	if (ret) {
		dev_err(ingenic_cpufreq->dev, "failed to init cpufreq table : %d\n", ret);
		goto err_free_opp;
	}

	ingenic_cpufreq->freq_count = dev_pm_opp_get_opp_count(ingenic_cpufreq->dev);

	ingenic_cpufreq->freq_table = devm_kcalloc(ingenic_cpufreq->dev, ingenic_cpufreq->freq_count + 1,
						   sizeof(struct cpufreq_frequency_table), GFP_KERNEL);
	if (!ingenic_cpufreq->freq_table) {
		ret = -ENOMEM;
		goto err_free_table;
	}

	/* optional: without cpu-core-supply the OPP voltages are only informative */
	ingenic_cpufreq->regulator = devm_regulator_get_optional(ingenic_cpufreq->dev, "cpu-core");
	if (IS_ERR(ingenic_cpufreq->regulator)) {
		ret = PTR_ERR(ingenic_cpufreq->regulator);
		if (ret == -EPROBE_DEFER)
			goto err_free_table;
		ingenic_cpufreq->regulator = NULL;
	}

	mutex_init(&ingenic_cpufreq->mutex);

#ifdef CONFIG_SMP
	/* the cpufreq core scales loops_per_jiffy itself on UP */
	cpufreq_register_notifier(&ingenic_cpufreq_notifier_block, CPUFREQ_TRANSITION_NOTIFIER);
#endif

	ret = cpufreq_register_driver(&ingenic_cpufreq_driver);
	if (ret) {
		dev_err(ingenic_cpufreq->dev, "%s : failed to register cpufreq driver\n", __func__);
		goto err_free_table;
	}

	of_node_put(np);

	printk("cpufreq register succeed\n");

	return 0;

err_free_table:
	dev_pm_opp_free_cpufreq_table(ingenic_cpufreq->dev, &ingenic_cpufreq->freq_table_dt);

err_free_opp:
	dev_pm_opp_of_remove_table(ingenic_cpufreq->dev);

err_put_node:
	of_node_put(np);
	dev_err(&pdev->dev, "%s : failed initialization\n", __func__);

	return ret;
}

static void ingenic_cpufreq_remove(struct platform_device *pdev)
{
	cpufreq_unregister_driver(&ingenic_cpufreq_driver);
#ifdef CONFIG_SMP
	cpufreq_unregister_notifier(&ingenic_cpufreq_notifier_block, CPUFREQ_TRANSITION_NOTIFIER);
#endif
}

static struct platform_driver ingenic_cpufreq_platdrv = {
	.driver = {
		.name = "ingenic-cpufreq",
		.of_match_table = ingenic_cpufreq_match,
	},
	.probe  = ingenic_cpufreq_probe,
	.remove = ingenic_cpufreq_remove,
};
module_platform_driver(ingenic_cpufreq_platdrv);

MODULE_AUTHOR("Liu Si Hui <sihui.liu@ingenic.com>");
MODULE_DESCRIPTION("ingenic x2000-v12 cpufreq driver");
MODULE_LICENSE("GPL");
