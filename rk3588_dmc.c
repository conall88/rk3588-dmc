// SPDX-License-Identifier: GPL-2.0
/*
 * rk3588_dmc: memory clock (DDR frequency) scaling for the RK3588 on mainline kernels.
 *
 * Rockchip's trusted firmware (the rkbin BL31 in the board's U-Boot) changes the DDR rate.
 * The kernel asks for a rate through Rockchip SIP calls and a shared parameter page, then
 * waits for the memory controller's MCU to signal completion. This is the RK3588 path of
 * Rockchip's vendor driver (drivers/devfreq/rockchip_dmc.c, rk3588_dmc_init and
 * rockchip_ddr_set_rate in the rk-6.1 BSP), without the vendor-only parts: display
 * synchronisation (it reports no display), the system-status levels, the CPU frequency floor
 * and the vendor OPP selection. Load comes from mainline's rockchip-dfi devfreq-event, and
 * mainline's simple_ondemand governor picks the rate.
 *
 * Display synchronisation is left out because the vendor driver gets the connector type and
 * scan-line time from helpers in the vendor DRM driver, which mainline doesn't have. So the
 * driver refuses to probe where the display controller is enabled.
 */

#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/devfreq.h>
#include <linux/devfreq-event.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/regulator/consumer.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include <soc/rockchip/pm_domains.h>
#include <soc/rockchip/rockchip_sip.h>

/* Not in mainline's rockchip_sip.h. Armbian's kernel patches add it there. */
#ifndef ROCKCHIP_SIP_SHARE_MEM
#define ROCKCHIP_SIP_SHARE_MEM		0x82000009
#endif

/* ROCKCHIP_SIP_DRAM_FREQ sub-commands, from the vendor include/soc/rockchip/rockchip_sip.h */
#define DDR_INIT			ROCKCHIP_SIP_CONFIG_DRAM_INIT
#define DDR_SET_RATE			ROCKCHIP_SIP_CONFIG_DRAM_SET_RATE
#define DDR_VERSION			0x08
#define DDR_POST_SET_RATE		0x09
#define DDR_MCU_START			0x0c
#define DDR_FREQ_INFO			0x0e

#define DDR_PAGE_TYPE			2
#define DDR_SHARED_PAGES		2	/* 4 KiB interface + 4 KiB DT params */
#define DDR_SHARED_SIZE			(DDR_SHARED_PAGES * SZ_4K)
#define DDR_MAX_FREQS			6
#define DDR_RET_TIMEOUT			-6
#define DDR_SCREEN_NULL			0
#define DDR_WAIT_TIMEOUT_MS		(17 * 5)
#define DDR_POLLING_MS			50

/*
 * The shared parameter page, laid out exactly as the vendor driver's struct share_params.
 * The firmware reads and writes it, so the field order and sizes must not change.
 */
struct rk3588_ddr_params {
	u32 hz;
	u32 lcdc_type;
	u32 vop;
	u32 vop_dclk_mode;
	u32 sr_idle_en;
	u32 addr_mcu_el3;
	u32 wait_flag1;
	u32 wait_flag0;
	u32 complt_hwirq;
	u32 update_drv_odt_cfg;
	u32 update_deskew_cfg;
	u32 freq_count;
	u32 freq_info_mhz[DDR_MAX_FREQS];
	u32 wait_mode;
	u32 vop_scan_line_time_ns;
};

struct rk3588_dmc {
	struct device *dev;
	struct clk *clk;		/* SCMI DDR clock: only read, to check each change */
	struct regulator *center;	/* vdd_ddr_s0 on the Turing RK1 */
	struct regulator *mem;		/* vdd_log_s0 on the Turing RK1 */
	struct devfreq_event_dev *event;
	struct devfreq *devfreq;
	struct devfreq_dev_profile profile;
	struct devfreq_simple_ondemand_data governor;
	struct rk3588_ddr_params __iomem *params;
	bool params_vmapped;
	struct completion complete;
	struct pm_qos_request latency;
	struct mutex lock;		/* serialises rate changes; protects rate and failed */
	unsigned long rate;
	unsigned long max_rate;
	int irq;
	int irq_error;
	bool failed;			/* the real rate is uncertain: no more changes */
};

static struct arm_smccc_res rk3588_ddr_call(unsigned long arg, unsigned int cmd)
{
	struct arm_smccc_res res;

	arm_smccc_smc(ROCKCHIP_SIP_DRAM_FREQ, arg, 0, cmd, 0, 0, 0, 0, &res);
	return res;
}

/* Map the firmware's shared pages uncached, as the vendor sip_map() does. */
static void __iomem *rk_map_share(phys_addr_t start, size_t size, bool *vmapped)
{
	unsigned int i, count = DIV_ROUND_UP(size + offset_in_page(start), PAGE_SIZE);
	phys_addr_t page_start = start - offset_in_page(start);
	struct page **pages;
	void *vaddr;

	if (!pfn_valid(__phys_to_pfn(start))) {
		*vmapped = false;
		return ioremap(start, size);
	}

	pages = kmalloc_array(count, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < count; i++)
		pages[i] = phys_to_page(page_start + i * PAGE_SIZE);
	vaddr = vmap(pages, count, VM_MAP, pgprot_noncached(PAGE_KERNEL));
	kfree(pages);
	if (!vaddr)
		return NULL;

	*vmapped = true;
	return (void __iomem *)(vaddr + offset_in_page(start));
}

static void rk_unmap_share(void *data)
{
	struct rk3588_dmc *dmc = data;
	void *addr = (void __force *)dmc->params;

	if (dmc->params_vmapped)
		vunmap((void *)((unsigned long)addr & PAGE_MASK));
	else
		iounmap(dmc->params);
}

static irqreturn_t rk3588_dmc_irq(int irq, void *data)
{
	struct rk3588_dmc *dmc = data;
	struct arm_smccc_res res;

	res = rk3588_ddr_call(DDR_PAGE_TYPE, DDR_POST_SET_RATE);
	dmc->irq_error = res.a0 ? -EIO : 0;
	complete(&dmc->complete);
	return IRQ_HANDLED;
}

/* Start the memory controller's MCU and wait for its completion interrupt. */
static int rk3588_dmc_wait_complete(struct rk3588_dmc *dmc)
{
	struct arm_smccc_res res;
	int ret = 0;

	reinit_completion(&dmc->complete);
	dmc->irq_error = 0;
	/* Keep CPUs out of deep idle so the interrupt is serviced promptly. */
	cpu_latency_qos_update_request(&dmc->latency, 0);
	enable_irq(dmc->irq);

	res = rk3588_ddr_call(0, DDR_MCU_START);
	if (res.a0) {
		dev_err(dmc->dev, "MCU start failed: %lx\n", res.a0);
		ret = -EIO;
	} else if (!wait_for_completion_timeout(&dmc->complete,
						msecs_to_jiffies(DDR_WAIT_TIMEOUT_MS))) {
		ret = -ETIMEDOUT;
	}

	/*
	 * This also waits for a running handler, so an interrupt that raced with the timeout
	 * has either completed the change by now, or never will.
	 */
	disable_irq(dmc->irq);
	if (ret == -ETIMEDOUT && completion_done(&dmc->complete))
		ret = 0;

	if (ret == -ETIMEDOUT) {
		/* Clear the interrupt and stop the MCU, as the vendor driver does. */
		dev_err(dmc->dev, "timed out waiting for the completion interrupt\n");
		res = rk3588_ddr_call(DDR_PAGE_TYPE, DDR_POST_SET_RATE);
		if (res.a0)
			dev_err(dmc->dev, "post-set-rate after timeout failed: %lx\n", res.a0);
	} else if (!ret) {
		ret = dmc->irq_error;
		if (ret)
			dev_err(dmc->dev, "post-set-rate failed\n");
	}

	cpu_latency_qos_update_request(&dmc->latency, PM_QOS_DEFAULT_VALUE);
	return ret;
}

static int rk3588_dmc_set_rate(struct rk3588_dmc *dmc, unsigned long rate)
{
	struct arm_smccc_res res;
	int ret = 0;

	writel(rate, &dmc->params->hz);
	writel(DDR_SCREEN_NULL, &dmc->params->lcdc_type);
	writel(0, &dmc->params->vop_scan_line_time_ns);
	writel(1, &dmc->params->wait_flag1);
	writel(1, &dmc->params->wait_flag0);
	/* Publish the parameters before entering the firmware. */
	wmb();

	res = rk3588_ddr_call(DDR_PAGE_TYPE, DDR_SET_RATE);
	/* As the vendor driver does, finish the handshake even if a0 also reports an error. */
	if ((int)res.a1 == DDR_RET_TIMEOUT)
		ret = rk3588_dmc_wait_complete(dmc);
	if (!ret && res.a0)
		ret = -EIO;
	return ret;
}

static int rk_set_supply(struct rk3588_dmc *dmc, struct regulator *reg,
			 const struct dev_pm_opp_supply *s, const char *name)
{
	int ret = regulator_set_voltage_triplet(reg, s->u_volt_min, s->u_volt, INT_MAX);

	if (ret)
		dev_err(dmc->dev, "failed to set %s to %lu uV: %d\n", name, s->u_volt, ret);
	return ret;
}

/*
 * The vendor driver's order: on the way up, "mem" (vdd_log) then "center" (vdd_ddr); on the
 * way down, "center" then "mem".
 */
static int rk_raise_supplies(struct rk3588_dmc *dmc, const struct dev_pm_opp_supply *s)
{
	int ret = rk_set_supply(dmc, dmc->mem, &s[1], "mem");

	if (ret)
		return ret;
	return rk_set_supply(dmc, dmc->center, &s[0], "center");
}

static int rk_lower_supplies(struct rk3588_dmc *dmc, const struct dev_pm_opp_supply *s)
{
	int ret = rk_set_supply(dmc, dmc->center, &s[0], "center");

	if (ret)
		return ret;
	return rk_set_supply(dmc, dmc->mem, &s[1], "mem");
}

static bool same_mhz(unsigned long a, unsigned long b)
{
	return a / 1000000 == b / 1000000;
}

static int rk_get_supplies(struct rk3588_dmc *dmc, unsigned long rate,
			   struct dev_pm_opp_supply *s)
{
	struct dev_pm_opp *opp = dev_pm_opp_find_freq_exact(dmc->dev, rate, true);
	int ret;

	if (IS_ERR(opp))
		return PTR_ERR(opp);
	ret = dev_pm_opp_get_supplies(opp, s);
	dev_pm_opp_put(opp);
	return ret;
}

/*
 * The memory may be at any rate, so give it the voltages of the highest one, and make no more
 * changes: another firmware call on top of an uncertain one is not safe.
 */
static void rk3588_dmc_give_up(struct rk3588_dmc *dmc)
{
	struct dev_pm_opp_supply top_s[2];

	dmc->failed = true;
	if (rk_get_supplies(dmc, dmc->max_rate, top_s) || rk_raise_supplies(dmc, top_s))
		dev_err(dmc->dev, "cannot raise the supplies to their highest voltages\n");
	dev_err(dmc->dev, "DDR frequency scaling stopped; reboot to recover\n");
}

static int rk3588_dmc_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	struct dev_pm_opp_supply new_s[2], old_s[2];
	unsigned long new_rate, old_rate, cur;
	struct dev_pm_opp *opp;
	int ret;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	new_rate = dev_pm_opp_get_freq(opp);
	ret = dev_pm_opp_get_supplies(opp, new_s);
	dev_pm_opp_put(opp);
	if (ret)
		return ret;

	mutex_lock(&dmc->lock);
	old_rate = dmc->rate;
	if (dmc->failed || new_rate == old_rate)
		goto out;

	ret = rk_get_supplies(dmc, old_rate, old_s);
	if (ret)
		goto out;

	/* Scaling up: raise voltages before the frequency. The rate hasn't moved yet. */
	if (new_rate > old_rate) {
		ret = rk_raise_supplies(dmc, new_s);
		if (ret) {
			rk_lower_supplies(dmc, old_s);
			goto out;
		}
	}

	/*
	 * No CPU hotplug (as in the vendor driver) and no power-domain transitions while the
	 * firmware changes the rate. Hold the power-domain lock for the firmware call only:
	 * regulator and clock calls can take the clk prepare lock, whose holders may themselves
	 * be waiting for a power domain.
	 */
	cpus_read_lock();
	ret = rockchip_pmu_block();
	if (ret) {
		cpus_read_unlock();
		dev_err(dev, "cannot block power-domain transitions: %d\n", ret);
		/* The firmware wasn't called, so the memory is still at the old rate. */
		if (new_rate > old_rate)
			rk_lower_supplies(dmc, old_s);
		goto out;
	}
	ret = rk3588_dmc_set_rate(dmc, new_rate);
	rockchip_pmu_unblock();
	cpus_read_unlock();

	/*
	 * Lower a voltage only when the firmware reported success and the clock agrees. After
	 * any failure the rails stay at least at max(old, new).
	 */
	cur = clk_get_rate(dmc->clk);
	if (!ret && same_mhz(cur, new_rate)) {
		dmc->rate = new_rate;
		if (new_rate < old_rate)
			rk_lower_supplies(dmc, new_s);	/* on failure they stay higher: safe */
		goto out;
	}

	dev_err(dev, "DDR rate change %lu -> %lu Hz failed (%d); the clock reads %lu Hz\n",
		old_rate, new_rate, ret, cur);
	if (!ret)
		ret = -EIO;
	if (!same_mhz(cur, old_rate)) {
		dmc->rate = max(old_rate, new_rate);
		rk3588_dmc_give_up(dmc);
	}

out:
	*freq = dmc->rate;
	mutex_unlock(&dmc->lock);
	return ret;
}

static int rk3588_dmc_status(struct device *dev, struct devfreq_dev_status *stat)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	struct devfreq_event_data edata;
	int ret;

	ret = devfreq_event_get_event(dmc->event, &edata);
	if (ret < 0)
		return ret;

	stat->current_frequency = dmc->rate;
	stat->busy_time = edata.load_count;
	stat->total_time = edata.total_count;
	return 0;
}

static int rk3588_dmc_current(struct device *dev, unsigned long *freq)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);

	*freq = dmc->rate;
	return 0;
}

/* Keep only the OPPs the firmware reports for the fitted memory. */
static int rk_filter_opps(struct rk3588_dmc *dmc)
{
	struct device *dev = dmc->dev;
	unsigned long fw_rate[DDR_MAX_FREQS], rate;
	struct arm_smccc_res res;
	struct dev_pm_opp *opp;
	u32 count, i;
	int kept = 0;

	res = rk3588_ddr_call(DDR_PAGE_TYPE, DDR_FREQ_INFO);
	if (res.a0) {
		dev_err(dev, "firmware has no frequency info: %lx\n", res.a0);
		return -EIO;
	}
	count = readl(&dmc->params->freq_count);
	if (!count || count > DDR_MAX_FREQS) {
		dev_err(dev, "firmware reports %u frequencies\n", count);
		return -EINVAL;
	}
	for (i = 0; i < count; i++) {
		fw_rate[i] = readl(&dmc->params->freq_info_mhz[i]) * 1000000UL;
		dev_info(dev, "firmware frequency %u: %lu MHz\n", i, fw_rate[i] / 1000000);
	}

	for (rate = 0; ; rate++) {
		bool found = false;

		opp = dev_pm_opp_find_freq_ceil(dev, &rate);
		if (IS_ERR(opp))
			break;
		dev_pm_opp_put(opp);
		for (i = 0; i < count; i++)
			found |= fw_rate[i] == rate;
		if (found) {
			kept++;
			dmc->max_rate = max(dmc->max_rate, rate);
		} else {
			int ret = dev_pm_opp_disable(dev, rate);

			dev_info(dev, "disabling %lu MHz: not offered by the firmware\n", rate / 1000000);
			if (ret) {
				dev_err(dev, "cannot disable %lu MHz: %d\n", rate / 1000000, ret);
				return ret;
			}
		}
	}
	for (i = 0; i < count; i++) {
		opp = dev_pm_opp_find_freq_exact(dev, fw_rate[i], true);
		if (IS_ERR(opp))
			dev_warn(dev, "firmware offers %lu MHz, which has no OPP; not used\n",
				 fw_rate[i] / 1000000);
		else
			dev_pm_opp_put(opp);
	}

	return kept ? 0 : -ENODEV;
}

/* On unbind, leave the memory at its highest rate, as it would be without this driver. */
static void rk3588_dmc_restore_max(void *data)
{
	struct rk3588_dmc *dmc = data;
	unsigned long freq = dmc->max_rate;

	if (dmc->rate != dmc->max_rate)
		rk3588_dmc_target(dmc->dev, &freq, 0);
}

static void rk3588_dmc_disable_event(void *data)
{
	devfreq_event_disable_edev(data);
}

static void rk3588_dmc_remove_qos(void *data)
{
	cpu_latency_qos_remove_request(data);
}

/* Without display synchronisation, a rate change can disturb an active display. */
static bool rk_display_enabled(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, "rockchip,rk3588-vop") {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return true;
		}
	}
	return false;
}

static struct devfreq_event_dev *rk_get_dfi(struct device *dev)
{
	struct devfreq_event_dev *edev;
	struct device_node *np;
	bool available;

	np = of_parse_phandle(dev->of_node, "devfreq-events", 0);
	available = of_device_is_available(np);
	of_node_put(np);
	if (!available)
		return ERR_PTR(-ENODEV);

	/* The node is there and enabled, so -ENODEV only means its driver hasn't probed yet. */
	edev = devfreq_event_get_edev_by_phandle(dev, "devfreq-events", 0);
	if (edev == ERR_PTR(-ENODEV))
		return ERR_PTR(-EPROBE_DEFER);
	return edev;
}

static int rk3588_dmc_probe(struct platform_device *pdev)
{
	static const char * const supplies[] = { "center", "mem", NULL };
	struct device *dev = &pdev->dev;
	struct arm_smccc_res res;
	struct rk3588_dmc *dmc;
	struct dev_pm_opp *opp;
	unsigned long rate;
	u32 val;
	int ret;

	dmc = devm_kzalloc(dev, sizeof(*dmc), GFP_KERNEL);
	if (!dmc)
		return -ENOMEM;
	dmc->dev = dev;
	mutex_init(&dmc->lock);
	init_completion(&dmc->complete);
	platform_set_drvdata(pdev, dmc);

	if (rk_display_enabled())
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "the display controller is enabled, which is not supported\n");

	res = rk3588_ddr_call(0, DDR_VERSION);
	if (res.a0)
		return dev_err_probe(dev, -ENODEV,
				     "trusted firmware has no DRAM frequency service (%lx)\n", res.a0);

	dmc->event = rk_get_dfi(dev);
	if (IS_ERR(dmc->event))
		return dev_err_probe(dev, PTR_ERR(dmc->event), "no DFI devfreq-event\n");
	dev_info(dev, "trusted firmware DRAM interface version 0x%lx\n", res.a1);

	dmc->center = devm_regulator_get(dev, "center");
	if (IS_ERR(dmc->center))
		return dev_err_probe(dev, PTR_ERR(dmc->center), "no center-supply\n");
	dmc->mem = devm_regulator_get(dev, "mem");
	if (IS_ERR(dmc->mem))
		return dev_err_probe(dev, PTR_ERR(dmc->mem), "no mem-supply\n");

	dmc->clk = devm_clk_get(dev, "dmc_clk");
	if (IS_ERR(dmc->clk))
		return dev_err_probe(dev, PTR_ERR(dmc->clk), "no dmc_clk\n");

	dmc->irq = platform_get_irq_byname(pdev, "complete");
	if (dmc->irq < 0)
		return dmc->irq;
	ret = devm_request_irq(dev, dmc->irq, rk3588_dmc_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), dmc);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request the completion interrupt\n");

	cpu_latency_qos_add_request(&dmc->latency, PM_QOS_DEFAULT_VALUE);
	ret = devm_add_action_or_reset(dev, rk3588_dmc_remove_qos, &dmc->latency);
	if (ret)
		return ret;

	/* Shared parameter pages: first 4 KiB the interface, then DT parameters. */
	arm_smccc_smc(ROCKCHIP_SIP_SHARE_MEM, DDR_SHARED_PAGES, DDR_PAGE_TYPE, 0, 0, 0, 0, 0, &res);
	if (res.a0 || !res.a1)
		return dev_err_probe(dev, -ENOMEM, "firmware gave no shared memory (%lx)\n", res.a0);
	dmc->params = rk_map_share(res.a1, DDR_SHARED_SIZE, &dmc->params_vmapped);
	if (!dmc->params)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, rk_unmap_share, dmc);
	if (ret)
		return ret;
	memset_io(dmc->params, 0, DDR_SHARED_SIZE);
	if (!of_property_read_u32(dev->of_node, "wait-mode", &val))
		writel(val, &dmc->params->wait_mode);
	/* Publish the cleared pages before the firmware reads them. */
	wmb();

	res = rk3588_ddr_call(DDR_PAGE_TYPE, DDR_INIT);
	if (res.a0)
		return dev_err_probe(dev, -EIO, "DRAM init call failed (%lx)\n", res.a0);

	ret = devm_pm_opp_set_regulators(dev, supplies);
	if (ret)
		return dev_err_probe(dev, ret, "cannot attach OPP regulators\n");
	ret = devm_pm_opp_of_add_table(dev);
	if (ret)
		return dev_err_probe(dev, ret, "no OPP table\n");
	ret = rk_filter_opps(dmc);
	if (ret)
		return dev_err_probe(dev, ret, "no usable OPPs\n");

	/* Start from the rate the bootloader left, rounded to an OPP. */
	rate = clk_get_rate(dmc->clk);
	if (!rate)
		return dev_err_probe(dev, -EIO, "cannot read the DDR clock\n");
	opp = devfreq_recommended_opp(dev, &rate, 0);
	if (IS_ERR(opp))
		return dev_err_probe(dev, PTR_ERR(opp), "no OPP for the boot rate\n");
	dmc->rate = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);
	dev_info(dev, "boot DDR rate %lu MHz, highest %lu MHz\n",
		 dmc->rate / 1000000, dmc->max_rate / 1000000);

	ret = devfreq_event_enable_edev(dmc->event);
	if (ret)
		return dev_err_probe(dev, ret, "cannot enable the DFI\n");
	ret = devm_add_action_or_reset(dev, rk3588_dmc_disable_event, dmc->event);
	if (ret)
		return ret;

	/* Registered before the devfreq device, so it runs after the devfreq is gone. */
	ret = devm_add_action(dev, rk3588_dmc_restore_max, dmc);
	if (ret)
		return ret;

	/* The vendor device tree's tuning. */
	dmc->governor.upthreshold = 25;
	dmc->governor.downdifferential = 20;

	dmc->profile.initial_freq = dmc->rate;
	dmc->profile.polling_ms = DDR_POLLING_MS;
	dmc->profile.target = rk3588_dmc_target;
	dmc->profile.get_dev_status = rk3588_dmc_status;
	dmc->profile.get_cur_freq = rk3588_dmc_current;
	dmc->devfreq = devm_devfreq_add_device(dev, &dmc->profile,
					       DEVFREQ_GOV_SIMPLE_ONDEMAND, &dmc->governor);
	if (IS_ERR(dmc->devfreq))
		return dev_err_probe(dev, PTR_ERR(dmc->devfreq), "cannot add devfreq\n");

	/*
	 * Sleep at the highest rate, so with the highest rail voltages: the vendor driver also
	 * raises the rails to the top OPP's voltages before suspend. The devfreq core applies this
	 * before any device suspends, while the PMIC is still reachable.
	 */
	dmc->devfreq->suspend_freq = dmc->max_rate;

	return 0;
}

static int rk3588_dmc_suspend(struct device *dev)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	int ret;

	ret = devfreq_suspend_device(dmc->devfreq);
	if (ret)
		return ret;
	ret = devfreq_event_disable_edev(dmc->event);
	if (ret)
		devfreq_resume_device(dmc->devfreq);
	return ret;
}

/* The firmware may have brought the memory back at another rate: record where it really is. */
static void rk_sync_rate(struct rk3588_dmc *dmc)
{
	struct dev_pm_opp *opp;
	unsigned long cur;

	mutex_lock(&dmc->lock);
	cur = clk_get_rate(dmc->clk);
	if (!dmc->failed && !same_mhz(cur, dmc->rate)) {
		opp = dev_pm_opp_find_freq_exact(dmc->dev, cur / 1000000 * 1000000, true);
		if (IS_ERR(opp)) {
			/* Keep the recorded rate: it's the highest, which matches the rails. */
			dev_warn(dmc->dev, "DDR resumed at %lu Hz, which has no OPP\n", cur);
		} else {
			dmc->rate = dev_pm_opp_get_freq(opp);
			dev_pm_opp_put(opp);
		}
	}
	mutex_unlock(&dmc->lock);
}

static int rk3588_dmc_resume(struct device *dev)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	int ret;

	rk_sync_rate(dmc);

	ret = devfreq_event_enable_edev(dmc->event);
	if (ret)
		return ret;
	ret = devfreq_resume_device(dmc->devfreq);
	if (ret)
		devfreq_event_disable_edev(dmc->event);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk3588_dmc_pm_ops, rk3588_dmc_suspend, rk3588_dmc_resume);

static const struct of_device_id rk3588_dmc_match[] = {
	{ .compatible = "rockchip,rk3588-dmc" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk3588_dmc_match);

static struct platform_driver rk3588_dmc_driver = {
	.probe	= rk3588_dmc_probe,
	.driver	= {
		.name		= "rk3588-dmc",
		.of_match_table	= rk3588_dmc_match,
		.pm		= pm_sleep_ptr(&rk3588_dmc_pm_ops),
	},
};
module_platform_driver(rk3588_dmc_driver);

MODULE_DESCRIPTION("RK3588 DDR frequency scaling through Rockchip trusted firmware");
MODULE_LICENSE("GPL");
