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
 * scan-line time from helpers in the vendor DRM driver, which mainline doesn't have. Don't use
 * this driver on a board that drives a display.
 */

#include <linux/arm-smccc.h>
#include <linux/clk.h>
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
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include <soc/rockchip/pm_domains.h>

/* Rockchip SIP interface, from the vendor include/linux/rockchip/rockchip_sip.h */
#define SIP_DRAM_CONFIG				0x82000008
#define SIP_SHARE_MEM				0x82000009
#define SHARE_PAGE_TYPE_DDR			2
#define SIP_RET_SET_RATE_TIMEOUT		-6

/* SIP_DRAM_CONFIG sub-commands, from the vendor include/soc/rockchip/rockchip_sip.h */
#define DRAM_CONFIG_INIT			0x00
#define DRAM_CONFIG_SET_RATE			0x01
#define DRAM_CONFIG_GET_VERSION			0x08
#define DRAM_CONFIG_POST_SET_RATE		0x09
#define DRAM_CONFIG_MCU_START			0x0c
#define DRAM_CONFIG_GET_FREQ_INFO		0x0e

#define MAX_FREQ_COUNT				6
#define SHARE_PAGES				2	/* 4 KiB interface + 4 KiB DT params */
#define WAIT_TIMEOUT_MS				(17 * 5)
#define POLLING_MS				50
#define SCREEN_NULL				0

/*
 * The shared parameter page, laid out exactly as the vendor driver's struct share_params.
 * The firmware reads and writes it, so the field order and sizes must not change.
 */
struct rk_share_params {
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
	u32 freq_info_mhz[MAX_FREQ_COUNT];
	u32 wait_mode;
	u32 vop_scan_line_time_ns;
};

#define SP(field)	offsetof(struct rk_share_params, field)

struct rk3588_dmc {
	struct device *dev;
	struct devfreq *devfreq;
	struct devfreq_dev_profile profile;
	struct devfreq_simple_ondemand_data ondemand;
	struct devfreq_event_dev *edev;
	struct clk *dmc_clk;		/* optional: SCMI DDR clock, used to verify a change */
	struct regulator *center;	/* vdd_ddr_s0 on the Turing RK1 */
	struct regulator *mem;		/* vdd_log_s0 on the Turing RK1 */
	void __iomem *params;
	bool params_vmapped;
	struct pm_qos_request pm_qos;
	struct mutex lock;
	unsigned long rate;
	unsigned long max_rate;

	int complt_irq;
	wait_queue_head_t wait_wq;
	int wait_flag;
};

static bool verify_rate = true;
module_param(verify_rate, bool, 0644);
MODULE_PARM_DESC(verify_rate, "Check the SCMI DDR clock after each change (default: on)");

static struct arm_smccc_res rk_sip(unsigned long fid, unsigned long a0,
				   unsigned long a1, unsigned long a2)
{
	struct arm_smccc_res res;

	arm_smccc_smc(fid, a0, a1, a2, 0, 0, 0, 0, &res);
	return res;
}

static struct arm_smccc_res rk_dram(unsigned long a0, unsigned long a1, unsigned long cmd)
{
	return rk_sip(SIP_DRAM_CONFIG, a0, a1, cmd);
}

static u32 sp_read(struct rk3588_dmc *dmc, size_t off)
{
	return readl(dmc->params + off);
}

static void sp_write(struct rk3588_dmc *dmc, size_t off, u32 val)
{
	writel(val, dmc->params + off);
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

static irqreturn_t rk_complete_irq(int irq, void *data)
{
	struct rk3588_dmc *dmc = data;
	struct arm_smccc_res res;

	res = rk_dram(SHARE_PAGE_TYPE_DDR, 0, DRAM_CONFIG_POST_SET_RATE);
	if (res.a0)
		dev_err_ratelimited(dmc->dev, "post-set-rate failed: %lx\n", res.a0);

	WRITE_ONCE(dmc->wait_flag, 0);
	wake_up(&dmc->wait_wq);
	return IRQ_HANDLED;
}

/* Start the memory controller's MCU and wait for its completion interrupt. */
static int rk_wait_complete(struct rk3588_dmc *dmc)
{
	struct arm_smccc_res res;
	int ret = 0;

	WRITE_ONCE(dmc->wait_flag, -1);
	enable_irq(dmc->complt_irq);
	/* Keep CPUs out of deep idle so the interrupt is serviced promptly. */
	cpu_latency_qos_update_request(&dmc->pm_qos, 0);

	res = rk_dram(0, 0, DRAM_CONFIG_MCU_START);
	if (res.a0) {
		dev_err(dmc->dev, "MCU start failed: %lx\n", res.a0);
		ret = -EIO;
		goto out;
	}

	if (!wait_event_timeout(dmc->wait_wq, READ_ONCE(dmc->wait_flag) == 0,
				msecs_to_jiffies(WAIT_TIMEOUT_MS))) {
		dev_err_ratelimited(dmc->dev, "timed out waiting for the completion interrupt\n");
		res = rk_dram(SHARE_PAGE_TYPE_DDR, 0, DRAM_CONFIG_POST_SET_RATE);
		if (res.a0)
			dev_err(dmc->dev, "post-set-rate after timeout failed: %lx\n", res.a0);
		ret = -ETIMEDOUT;
	}
out:
	cpu_latency_qos_update_request(&dmc->pm_qos, PM_QOS_DEFAULT_VALUE);
	disable_irq(dmc->complt_irq);
	return ret;
}

static int rk_ddr_set_rate(struct rk3588_dmc *dmc, unsigned long rate)
{
	struct arm_smccc_res res;

	sp_write(dmc, SP(hz), rate);
	sp_write(dmc, SP(lcdc_type), SCREEN_NULL);
	sp_write(dmc, SP(vop_scan_line_time_ns), 0);
	sp_write(dmc, SP(wait_flag1), 1);
	sp_write(dmc, SP(wait_flag0), 1);

	res = rk_dram(SHARE_PAGE_TYPE_DDR, 0, DRAM_CONFIG_SET_RATE);
	if ((int)res.a1 == SIP_RET_SET_RATE_TIMEOUT) {
		int ret = rk_wait_complete(dmc);

		if (ret)
			return ret;
	}
	return res.a0 ? -EIO : 0;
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

static int rk3588_dmc_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	struct dev_pm_opp_supply new_s[2], old_s[2];
	struct dev_pm_opp *opp;
	unsigned long new_rate, old_rate, cur = 0;
	bool known;
	int ret, set_ret;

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
	if (new_rate == old_rate)
		goto out;

	opp = dev_pm_opp_find_freq_exact(dev, old_rate, true);
	if (IS_ERR(opp)) {
		ret = PTR_ERR(opp);
		goto out;
	}
	ret = dev_pm_opp_get_supplies(opp, old_s);
	dev_pm_opp_put(opp);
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
	set_ret = rk_ddr_set_rate(dmc, new_rate);
	rockchip_pmu_unblock();
	cpus_read_unlock();

	/*
	 * Work out where the memory actually is before touching any voltage. Until then the
	 * rails are at max(old, new): raised for a scale-up, not yet lowered for a scale-down,
	 * which is safe for either rate.
	 */
	known = false;
	if (verify_rate && dmc->dmc_clk) {
		cur = clk_get_rate(dmc->dmc_clk);
		known = same_mhz(cur, new_rate) || same_mhz(cur, old_rate);
	} else if (!set_ret) {
		cur = new_rate;		/* the firmware said yes, and nothing to check against */
		known = true;
	}

	if (known && same_mhz(cur, new_rate)) {
		if (set_ret)
			dev_warn(dev, "firmware reported %d, but the DDR is at %lu Hz\n", set_ret, cur);
		dmc->rate = new_rate;
		ret = 0;
		/* Scaling down: lower voltages after the frequency. */
		if (new_rate < old_rate)
			rk_lower_supplies(dmc, new_s);	/* a failure leaves the higher, safe voltage */
	} else if (known) {
		/* Still at the old rate: put the old voltages back. */
		dev_err(dev, "DDR rate change %lu -> %lu Hz failed (%d); still at %lu Hz\n",
			old_rate, new_rate, set_ret, cur);
		dmc->rate = old_rate;
		ret = set_ret ?: -EIO;
		if (new_rate > old_rate)
			rk_lower_supplies(dmc, old_s);
	} else {
		/*
		 * Unknown rate: leave the rails at max(old, new), and record the higher rate, so the
		 * next change down lowers the voltages only after the frequency.
		 */
		dev_err(dev, "DDR rate unknown after %lu -> %lu Hz (%d, clock reads %lu Hz)\n",
			old_rate, new_rate, set_ret, cur);
		dmc->rate = max(old_rate, new_rate);
		ret = set_ret ?: -EIO;
	}

out:
	*freq = dmc->rate;
	mutex_unlock(&dmc->lock);
	return ret;
}

static int rk3588_dmc_get_dev_status(struct device *dev, struct devfreq_dev_status *stat)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);
	struct devfreq_event_data edata;
	int ret;

	ret = devfreq_event_get_event(dmc->edev, &edata);
	if (ret < 0)
		return ret;

	stat->current_frequency = dmc->rate;
	stat->busy_time = edata.load_count;
	stat->total_time = edata.total_count;
	return 0;
}

static int rk3588_dmc_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct rk3588_dmc *dmc = dev_get_drvdata(dev);

	*freq = dmc->rate;
	return 0;
}

/* Keep only the OPPs the firmware reports for the fitted memory. */
static int rk_filter_opps(struct rk3588_dmc *dmc)
{
	struct device *dev = dmc->dev;
	unsigned long fw_rate[MAX_FREQ_COUNT], rate;
	struct arm_smccc_res res;
	struct dev_pm_opp *opp;
	u32 count, i;
	int kept = 0;

	res = rk_dram(SHARE_PAGE_TYPE_DDR, 0, DRAM_CONFIG_GET_FREQ_INFO);
	if (res.a0) {
		dev_err(dev, "firmware has no frequency info: %lx\n", res.a0);
		return -EIO;
	}
	count = sp_read(dmc, SP(freq_count));
	if (!count || count > MAX_FREQ_COUNT) {
		dev_err(dev, "firmware reports %u frequencies\n", count);
		return -EINVAL;
	}
	for (i = 0; i < count; i++) {
		fw_rate[i] = (unsigned long)sp_read(dmc, SP(freq_info_mhz) + i * sizeof(u32)) * 1000000;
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
static void rk_restore_max(void *data)
{
	struct rk3588_dmc *dmc = data;
	unsigned long freq = dmc->max_rate;

	if (dmc->rate != dmc->max_rate)
		rk3588_dmc_target(dmc->dev, &freq, 0);
}

static void rk_disable_edev(void *data)
{
	devfreq_event_disable_edev(data);
}

static void rk_remove_qos(void *data)
{
	cpu_latency_qos_remove_request(data);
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
	init_waitqueue_head(&dmc->wait_wq);
	platform_set_drvdata(pdev, dmc);

	res = rk_dram(0, 0, DRAM_CONFIG_GET_VERSION);
	if (res.a0)
		return dev_err_probe(dev, -ENODEV,
				     "trusted firmware has no DRAM frequency service (%lx)\n", res.a0);

	dmc->edev = rk_get_dfi(dev);
	if (IS_ERR(dmc->edev))
		return dev_err_probe(dev, PTR_ERR(dmc->edev), "no DFI devfreq-event\n");
	dev_info(dev, "trusted firmware DRAM interface version 0x%lx\n", res.a1);

	dmc->center = devm_regulator_get(dev, "center");
	if (IS_ERR(dmc->center))
		return dev_err_probe(dev, PTR_ERR(dmc->center), "no center-supply\n");
	dmc->mem = devm_regulator_get(dev, "mem");
	if (IS_ERR(dmc->mem))
		return dev_err_probe(dev, PTR_ERR(dmc->mem), "no mem-supply\n");

	dmc->dmc_clk = devm_clk_get_optional(dev, "dmc_clk");
	if (IS_ERR(dmc->dmc_clk))
		return dev_err_probe(dev, PTR_ERR(dmc->dmc_clk), "bad dmc_clk\n");

	dmc->complt_irq = platform_get_irq_byname(pdev, "complete");
	if (dmc->complt_irq < 0)
		return dmc->complt_irq;
	ret = devm_request_irq(dev, dmc->complt_irq, rk_complete_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), dmc);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request the completion interrupt\n");

	cpu_latency_qos_add_request(&dmc->pm_qos, PM_QOS_DEFAULT_VALUE);
	ret = devm_add_action_or_reset(dev, rk_remove_qos, &dmc->pm_qos);
	if (ret)
		return ret;

	/* Shared parameter pages: first 4 KiB the interface, then DT parameters. */
	res = rk_sip(SIP_SHARE_MEM, SHARE_PAGES, SHARE_PAGE_TYPE_DDR, 0);
	if (res.a0)
		return dev_err_probe(dev, -ENOMEM, "firmware gave no shared memory (%lx)\n", res.a0);
	dmc->params = rk_map_share(res.a1, SHARE_PAGES * PAGE_SIZE, &dmc->params_vmapped);
	if (!dmc->params)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, rk_unmap_share, dmc);
	if (ret)
		return ret;
	memset_io(dmc->params, 0, SHARE_PAGES * PAGE_SIZE);
	if (!of_property_read_u32(dev->of_node, "wait-mode", &val))
		sp_write(dmc, SP(wait_mode), val);

	res = rk_dram(SHARE_PAGE_TYPE_DDR, 0, DRAM_CONFIG_INIT);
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
	rate = dmc->dmc_clk ? clk_get_rate(dmc->dmc_clk) : 0;
	if (!rate)
		rate = dmc->max_rate;
	opp = devfreq_recommended_opp(dev, &rate, 0);
	if (IS_ERR(opp))
		return dev_err_probe(dev, PTR_ERR(opp), "no OPP for the boot rate\n");
	dmc->rate = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);
	dev_info(dev, "boot DDR rate %lu MHz, highest %lu MHz\n",
		 dmc->rate / 1000000, dmc->max_rate / 1000000);

	ret = devfreq_event_enable_edev(dmc->edev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot enable the DFI\n");
	ret = devm_add_action_or_reset(dev, rk_disable_edev, dmc->edev);
	if (ret)
		return ret;

	/* Registered before the devfreq device, so it runs after the devfreq is gone. */
	ret = devm_add_action(dev, rk_restore_max, dmc);
	if (ret)
		return ret;

	dmc->ondemand.upthreshold = 25;
	dmc->ondemand.downdifferential = 20;
	of_property_read_u32(dev->of_node, "upthreshold", &dmc->ondemand.upthreshold);
	of_property_read_u32(dev->of_node, "downdifferential", &dmc->ondemand.downdifferential);

	dmc->profile.initial_freq = dmc->rate;
	dmc->profile.polling_ms = POLLING_MS;
	dmc->profile.target = rk3588_dmc_target;
	dmc->profile.get_dev_status = rk3588_dmc_get_dev_status;
	dmc->profile.get_cur_freq = rk3588_dmc_get_cur_freq;
	dmc->devfreq = devm_devfreq_add_device(dev, &dmc->profile,
					       DEVFREQ_GOV_SIMPLE_ONDEMAND, &dmc->ondemand);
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
	ret = devfreq_event_disable_edev(dmc->edev);
	if (ret)
		devfreq_resume_device(dmc->devfreq);
	return ret;
}

/* The firmware may have brought the memory back at another rate: record where it really is. */
static void rk_sync_rate(struct rk3588_dmc *dmc)
{
	struct dev_pm_opp *opp;
	unsigned long cur;

	if (!dmc->dmc_clk)
		return;

	mutex_lock(&dmc->lock);
	cur = clk_get_rate(dmc->dmc_clk);
	if (!same_mhz(cur, dmc->rate)) {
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

	ret = devfreq_event_enable_edev(dmc->edev);
	if (ret)
		return ret;
	ret = devfreq_resume_device(dmc->devfreq);
	if (ret)
		devfreq_event_disable_edev(dmc->edev);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk3588_dmc_pm_ops, rk3588_dmc_suspend, rk3588_dmc_resume);

static const struct of_device_id rk3588_dmc_of_match[] = {
	{ .compatible = "rockchip,rk3588-dmc" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk3588_dmc_of_match);

static struct platform_driver rk3588_dmc_driver = {
	.probe	= rk3588_dmc_probe,
	.driver	= {
		.name		= "rk3588-dmc",
		.of_match_table	= rk3588_dmc_of_match,
		.pm		= pm_sleep_ptr(&rk3588_dmc_pm_ops),
	},
};
module_platform_driver(rk3588_dmc_driver);

MODULE_DESCRIPTION("RK3588 DDR frequency scaling through Rockchip trusted firmware");
MODULE_LICENSE("GPL");
