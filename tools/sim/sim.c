// SPDX-License-Identifier: GPL-2.0
/* Simulated RK3588 DDR firmware, clock and supplies for rk3588_dmc.c. See run.sh. */
#include DRIVER

int params_dirty, verbose;

/* What the firmware does with a rate change. */
enum scenario {
	OK_DIRECT, OK_MCU, LATE_IRQ, REFUSED, ERROR_CLOCK_NEW, TIMEOUT_OLD,
	TIMEOUT_CLOCK_NEW, POST_ERROR, ODD_RATE, SILENT_OLD, PMU_BLOCK_FAILS, NR_SCENARIOS
};

static const char * const names[] = {
	[OK_DIRECT]		= "succeeds",
	[OK_MCU]		= "succeeds through the MCU",
	[LATE_IRQ]		= "interrupt races the timeout",
	[REFUSED]		= "refuses",
	[ERROR_CLOCK_NEW]	= "error, clock at new rate",
	[TIMEOUT_OLD]		= "timeout, clock at old rate",
	[TIMEOUT_CLOCK_NEW]	= "timeout, clock at new rate",
	[POST_ERROR]		= "post-set-rate error",
	[ODD_RATE]		= "lands on another rate",
	[SILENT_OLD]		= "reports success, no change",
	[PMU_BLOCK_FAILS]	= "power domains not blocked",
};

/* The Turing RK1's OPP table: rate, vdd_ddr (center), vdd_log (mem). */
#define MHZ 1000000UL
#define OPP(mhz, center, mem) \
	{ (mhz) * MHZ, { { center, center, 875000 }, { mem, mem, 750000 } }, 1 }
static struct dev_pm_opp opps[] = {
	OPP(528, 675000, 725000), OPP(1068, 725000, 737500),
	OPP(1560, 800000, 750000), OPP(2112, 875000, 750000),
};
#define NR_OPPS 4
#define TOP_RATE (2112 * MHZ)

/* The simulated hardware. */
static enum scenario scenario;
static u32 page[2048];			/* the shared parameter pages */
static unsigned long needs;		/* the rate whose voltages the memory needs */
static unsigned long clock_rate;	/* what the SCMI DDR clock reads */
static int volt[2];			/* center, mem */
static int no_firmware, no_clock, no_dfi;

/* What the driver holds, and what it got wrong. */
static int irq_enabled, pmu_blocked, cpus_locked, posts;
static int set_rate_calls, low_volts, low_after_return, double_posts, lock_order, no_barrier;

static struct platform_device pdev;
static struct devfreq devfreq;
static struct devfreq_event_dev dfi;
static struct device_node dfi_node = { 1 };
struct device_node vop;			/* the display controller: off by default */
static irqreturn_t (*irq_handler)(int, void *);
static void *irq_data;
static struct { void (*fn)(void *); void *data; } actions[16];
static int nr_actions;

static struct dev_pm_opp *find_opp(unsigned long rate)
{
	for (int i = 0; i < NR_OPPS; i++)
		if (opps[i].rate == rate)
			return &opps[i];
	return NULL;
}

static bool volts_too_low(void)
{
	struct dev_pm_opp *opp = find_opp(needs);

	return volt[0] < (int)opp->s[0].u_volt || volt[1] < (int)opp->s[1].u_volt;
}

/* The firmware changes the rate, as far as the scenario lets it. */
static void change_rate(void)
{
	unsigned long target = page[0], old = needs;

	switch (scenario) {
	case OK_DIRECT:
	case OK_MCU:
	case LATE_IRQ:
		needs = clock_rate = target;
		break;
	case ERROR_CLOCK_NEW:
	case TIMEOUT_CLOCK_NEW:
	case POST_ERROR:
		/* Not settled: assume the memory still needs the higher rate's voltages. */
		clock_rate = target;
		needs = max(old, target);
		break;
	case ODD_RATE:
		/* May overshoot the voltages at once, which no driver can prevent. */
		needs = clock_rate = target == 1560 * MHZ ? TOP_RATE : 1560 * MHZ;
		return;
	default:
		break;
	}
	low_volts += volts_too_low();
}

void arm_smccc_smc(unsigned long fn, unsigned long a1, unsigned long a2, unsigned long cmd,
		   unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		   struct arm_smccc_res *res)
{
	memset(res, 0, sizeof(*res));
	if (no_firmware) {
		res->a0 = -1UL;
		return;
	}
	if (fn == 0x82000009) {			/* SHARE_MEM */
		res->a1 = 0x100000;
		return;
	}

	switch (cmd) {
	case 0x00:				/* INIT */
		no_barrier += params_dirty;
		break;
	case 0x01:				/* SET_RATE */
		no_barrier += params_dirty;
		set_rate_calls++;
		posts = 0;
		if (scenario == REFUSED) {
			res->a0 = -1UL;
		} else if (scenario == ERROR_CLOCK_NEW) {
			change_rate();
			res->a0 = -1UL;
		} else if (scenario == OK_DIRECT || scenario == ODD_RATE ||
			   scenario == SILENT_OLD) {
			change_rate();
		} else {
			res->a1 = (unsigned long)-6L;	/* start the MCU and wait */
		}
		break;
	case 0x08:				/* GET_VERSION */
		res->a1 = 0x100;
		break;
	case 0x09:				/* POST_SET_RATE */
		double_posts += ++posts > 1;
		if (scenario == POST_ERROR)
			res->a0 = -1UL;
		break;
	case 0x0e:				/* GET_FREQ_INFO */
		page[11] = NR_OPPS;
		for (int i = 0; i < NR_OPPS; i++)
			page[12 + i] = opps[i].rate / MHZ;
		break;
	}
}

/* The driver waits for the completion interrupt. */
void sim_wait(void)
{
	if (scenario == OK_MCU || scenario == POST_ERROR) {
		change_rate();
		if (irq_enabled)
			irq_handler(1, irq_data);
	} else if (scenario == TIMEOUT_CLOCK_NEW) {
		change_rate();
	}
}

void enable_irq(int irq)
{
	irq_enabled++;
}

void disable_irq(int irq)
{
	/* Waits for a handler that started just as the driver's wait timed out. */
	if (scenario == LATE_IRQ) {
		change_rate();
		irq_handler(1, irq_data);
	}
	irq_enabled--;
}

int rockchip_pmu_block(void)
{
	if (scenario == PMU_BLOCK_FAILS)
		return -EIO;
	pmu_blocked++;
	return 0;
}

void rockchip_pmu_unblock(void) { pmu_blocked--; }
void cpus_read_lock(void) { cpus_locked++; }
void cpus_read_unlock(void) { cpus_locked--; }

/* Clock and regulator calls can deadlock while power domains are blocked. */
unsigned long clk_get_rate(struct clk *clk)
{
	lock_order += pmu_blocked;
	return clock_rate;
}

int regulator_set_voltage_triplet(struct regulator *reg, int min, int target, int max_uv)
{
	bool was_low = volts_too_low();

	lock_order += pmu_blocked;
	volt[reg->id] = target;
	/* While recovering from an overshoot, the first of the two writes is still low. */
	low_volts += !was_low && volts_too_low();
	return 0;
}

/* The rest of the kernel. */
void *ioremap(phys_addr_t start, size_t size) { return page; }
int platform_get_irq_byname(struct platform_device *p, const char *name) { return 1; }

int devm_request_irq(struct device *dev, int irq, irqreturn_t (*handler)(int, void *), int flags,
		     const char *name, void *data)
{
	irq_handler = handler;
	irq_data = data;
	return 0;
}

int devm_add_action(struct device *dev, void (*fn)(void *), void *data)
{
	actions[nr_actions].fn = fn;
	actions[nr_actions++].data = data;
	return 0;
}

struct regulator *devm_regulator_get(struct device *dev, const char *name)
{
	static struct regulator regs[] = { { 0 }, { 1 } };

	return &regs[!strcmp(name, "mem")];
}

static struct clk ddr_clk;

struct clk *devm_clk_get(struct device *dev, const char *name)
{
	return no_clock ? ERR_PTR(-ENOENT) : &ddr_clk;
}

struct clk *devm_clk_get_optional(struct device *dev, const char *name)
{
	return no_clock ? NULL : &ddr_clk;
}

struct device_node *of_parse_phandle(struct device_node *np, const char *name, int index)
{
	return &dfi_node;
}

struct devfreq_event_dev *devfreq_event_get_edev_by_phandle(struct device *dev, const char *name,
							    int index)
{
	return no_dfi ? ERR_PTR(-ENODEV) : &dfi;
}

struct devfreq *devm_devfreq_add_device(struct device *dev, struct devfreq_dev_profile *profile,
					const char *governor, void *data)
{
	devfreq.p = profile;
	return &devfreq;
}

int devfreq_suspend_device(struct devfreq *df) { return 0; }
int devfreq_resume_device(struct devfreq *df) { return 0; }

struct dev_pm_opp *dev_pm_opp_find_freq_exact(struct device *dev, unsigned long rate, bool avail)
{
	return find_opp(rate) ?: ERR_PTR(-ERANGE);
}

struct dev_pm_opp *dev_pm_opp_find_freq_ceil(struct device *dev, unsigned long *rate)
{
	for (int i = 0; i < NR_OPPS; i++) {
		if (opps[i].rate >= *rate) {
			*rate = opps[i].rate;
			return &opps[i];
		}
	}
	return ERR_PTR(-ERANGE);
}

struct dev_pm_opp *devfreq_recommended_opp(struct device *dev, unsigned long *rate, u32 flags)
{
	struct dev_pm_opp *opp = dev_pm_opp_find_freq_ceil(dev, rate);

	return IS_ERR(opp) ? &opps[NR_OPPS - 1] : opp;
}

int dev_pm_opp_disable(struct device *dev, unsigned long rate) { return 0; }

/* The tests. */
static int probe(void)
{
	static struct device_node node = { 1 };

	memset(page, 0, sizeof(page));
	memset(&pdev, 0, sizeof(pdev));
	memset(&devfreq, 0, sizeof(devfreq));
	pdev.dev.of_node = &node;
	scenario = OK_DIRECT;
	needs = clock_rate = TOP_RATE;
	volt[0] = 875000;
	volt[1] = 750000;
	irq_enabled = pmu_blocked = cpus_locked = posts = nr_actions = dfi.x = 0;
	return the_driver->probe(&pdev);
}

static void unbind(void)
{
	while (nr_actions--)
		actions[nr_actions].fn(actions[nr_actions].data);
}

static int set_rate(unsigned long rate)
{
	int ret = devfreq.p->target(&pdev.dev, &rate, 0);

	low_after_return += volts_too_low();
	return ret;
}

/*
 * Go to rate a, then have the change to rate b go wrong, then ask for c and d: every combination,
 * with those two going wrong as well in half of them.
 */
static int test_rate_changes(enum scenario sc)
{
	int runs = 0, low = 0, doubles = 0, retried = 0, wrong = 0, order = 0;
	int unbalanced = 0, barriers = 0;
	bool failed;

	for (int i = 0; i < 256; i++) {
		unsigned long a = opps[i >> 6].rate, b = opps[i >> 4 & 3].rate;
		unsigned long c = opps[i >> 2 & 3].rate, d = opps[i & 3].rate;
		bool uncertain;
		int ret, calls;

		if (a == b)
			continue;
		runs++;
		low_volts = low_after_return = double_posts = lock_order = no_barrier = 0;
		if (probe()) {
			puts("probe failed");
			return 1;
		}
		set_rate(a);

		scenario = sc;
		ret = set_rate(b);
		if (sc <= LATE_IRQ)
			wrong += ret || clock_rate != b;
		else
			wrong += !ret;		/* a failure must be reported */
		/* The clock is at neither the old rate, nor the new one with a clean result. */
		uncertain = sc == ERROR_CLOCK_NEW || sc == TIMEOUT_CLOCK_NEW || sc == POST_ERROR ||
			    (sc == ODD_RATE && clock_rate != a);
		if (sc == ODD_RATE && clock_rate == b)
			uncertain = false;

		calls = set_rate_calls;
		scenario = i & 4 ? sc : OK_DIRECT;
		set_rate(c);
		set_rate(d);
		retried += uncertain && set_rate_calls != calls;

		scenario = OK_DIRECT;
		unbind();
		low += low_volts || low_after_return;
		doubles += !!double_posts;
		order += !!lock_order;
		barriers += !!no_barrier;
		unbalanced += irq_enabled || pmu_blocked || cpus_locked || dfi.x;
	}

	failed = low || doubles || retried || wrong || order || unbalanced || barriers;
	printf("%-28s %4d %8d %7d %7d %8d %7d %6d %8d   %s\n", names[sc], runs, low,
	       doubles, retried, wrong, order, unbalanced, barriers, failed ? "FAIL" : "ok");
	return failed;
}

static int check(const char *what, bool ok)
{
	printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
	return !ok;
}

static int test_probe(void)
{
	int failed = 0;

	no_dfi = 1;
	failed |= check("probe defers until the DFI driver is there", probe() == -EPROBE_DEFER);
	no_dfi = 0;
	vop.avail = 1;
	failed |= check("probe refuses an enabled display controller", probe() < 0);
	vop.avail = 0;
	no_clock = 1;
	failed |= check("probe refuses a missing DDR clock", probe() < 0);
	no_clock = 0;
	no_firmware = 1;
	failed |= check("probe refuses firmware without the DRAM service", probe() < 0);
	no_firmware = 0;
	return failed;
}

static int test_suspend(void)
{
	const struct dev_pm_ops *pm = the_driver->driver.pm;
	unsigned long rate;
	int failed = 0;

	if (!pm)
		return check("system suspend is supported", false);

	probe();
	set_rate(528 * MHZ);
	low_volts = low_after_return = 0;
	failed |= check("suspend rate is the highest", devfreq.suspend_freq == TOP_RATE);
	if (failed)
		return failed;
	set_rate(devfreq.suspend_freq);		/* the devfreq core does this first */
	failed |= check("suspend stops the DFI", !pm->suspend(&pdev.dev) && !dfi.x);
	needs = clock_rate = 1560 * MHZ;	/* the firmware wakes at another rate */
	failed |= check("resume restarts the DFI", !pm->resume(&pdev.dev) && dfi.x == 1);
	devfreq.p->get_cur_freq(&pdev.dev, &rate);
	failed |= check("resume finds the real rate", rate == 1560 * MHZ);
	failed |= check("voltages stay high enough", !low_volts && !low_after_return);
	return failed;
}

int main(void)
{
	int failed = 0;

	verbose = !!getenv("VERBOSE");
	puts("Sequences with a problem, by what the firmware does:");
	printf("%-28s %4s %8s %7s %7s %8s %7s %6s %8s\n", "", "runs", "low-volt", "2x-post",
	       "retried", "bad-ret", "locking", "leaks", "barriers");
	for (int sc = 0; sc < NR_SCENARIOS; sc++)
		failed |= test_rate_changes(sc);
	puts("");
	failed |= test_probe();
	failed |= test_suspend();
	puts(failed ? "\nFAILED" : "\nPASSED");
	return failed;
}
