/* SPDX-License-Identifier: GPL-2.0 */
/* Just enough of the kernel API to compile rk3588_dmc.c in userspace. Used by sim.c. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#undef EPROBE_DEFER
#define EPROBE_DEFER 517
typedef uint32_t u32;
typedef uint64_t phys_addr_t;
typedef int irqreturn_t;
#define __iomem
#define __force
#define PAGE_SIZE 4096UL
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define SZ_4K 4096
#define GFP_KERNEL 0
#define VM_MAP 0
#define PAGE_KERNEL 0
#define pgprot_noncached(x) 0
#define offset_in_page(x) ((unsigned long)(x) & (PAGE_SIZE - 1))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define __phys_to_pfn(x) ((x) >> 12)
#define IRQ_HANDLED 1
#define IRQF_NO_AUTOEN 0
#define ARRAY_SIZE(a) (sizeof(a) / sizeof(a[0]))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define PTR_ERR(p) ((int)(long)(p))
#define ERR_PTR(e) ((void *)(long)(e))
#define WRITE_ONCE(a, b) ((a) = (b))
#define READ_ONCE(a) (a)
#define wmb() (params_dirty = 0)
#define msecs_to_jiffies(x) (x)
#define PM_QOS_DEFAULT_VALUE -1
#define DEVFREQ_GOV_SIMPLE_ONDEMAND "simple_ondemand"
#define MODULE_DEVICE_TABLE(a, b) struct mdt_##b
#define MODULE_DESCRIPTION(a) struct md
#define MODULE_LICENSE(a) struct ml
#define module_param(a, b, c) struct mp
#define MODULE_PARM_DESC(a, b) struct mpd
#define pm_sleep_ptr(x) (x)
#define ROCKCHIP_SIP_DRAM_FREQ 0x82000008
#define ROCKCHIP_SIP_CONFIG_DRAM_INIT 0
#define ROCKCHIP_SIP_CONFIG_DRAM_SET_RATE 1
/* Set by a write to the shared page, cleared by wmb(). */
extern int params_dirty;
extern int verbose;
#define LOG(...)                                                                                   \
	do {                                                                                       \
		if (verbose)                                                                       \
			printf("      driver: " __VA_ARGS__);                                      \
	} while (0)
#define dev_err(d, ...) LOG(__VA_ARGS__)
#define dev_err_ratelimited(d, ...) LOG(__VA_ARGS__)
#define dev_warn(d, ...) LOG(__VA_ARGS__)
#define dev_info(d, ...)                                                                           \
	do {                                                                                       \
	} while (0)
#define dev_err_probe(d, e, ...)                                                                   \
	({                                                                                         \
		LOG(__VA_ARGS__);                                                                  \
		(e);                                                                               \
	})
struct device_node {
	int avail;
};
struct device {
	struct device_node *of_node;
	void *drv;
};
struct platform_device {
	struct device dev;
};
struct of_device_id {
	const char *compatible;
};
struct dev_pm_ops {
	int (*suspend)(struct device *);
	int (*resume)(struct device *);
};
#define DEFINE_SIMPLE_DEV_PM_OPS(n, s, r) const struct dev_pm_ops n = {s, r}
struct platform_driver {
	int (*probe)(struct platform_device *);
	struct {
		const char *name;
		const struct of_device_id *of_match_table;
		const struct dev_pm_ops *pm;
	} driver;
};
#define module_platform_driver(x) struct platform_driver *the_driver = &x
struct mutex {
	int l;
};
struct clk {
	int x;
};
struct regulator {
	int id;
};
struct page;
typedef struct {
	int x;
} wait_queue_head_t;
struct completion {
	int done;
};
struct pm_qos_request {
	int v;
};
struct arm_smccc_res {
	unsigned long a0, a1, a2, a3;
};
struct dev_pm_opp_supply {
	unsigned long u_volt, u_volt_min, u_volt_max, u_amp, u_watt;
};
struct dev_pm_opp {
	unsigned long rate;
	struct dev_pm_opp_supply s[2];
	int en;
};
struct devfreq_event_dev {
	int x;
};
struct devfreq_event_data {
	unsigned long load_count, total_count;
};
struct devfreq_dev_status {
	unsigned long total_time, busy_time, current_frequency;
};
struct devfreq_dev_profile {
	unsigned long initial_freq;
	unsigned int polling_ms;
	int (*target)(struct device *, unsigned long *, u32);
	int (*get_dev_status)(struct device *, struct devfreq_dev_status *);
	int (*get_cur_freq)(struct device *, unsigned long *);
};
struct devfreq_simple_ondemand_data {
	unsigned int upthreshold, downdifferential;
};
struct devfreq {
	struct devfreq_dev_profile *p;
	unsigned long suspend_freq;
};
static inline void mutex_init(struct mutex *m)
{
}
#define mutex_lock(m)                                                                              \
	do {                                                                                       \
		if ((m)->l++) {                                                                    \
			puts("DOUBLE LOCK");                                                       \
			abort();                                                                   \
		}                                                                                  \
	} while (0)
#define mutex_unlock(m) ((m)->l--)
#define init_waitqueue_head(x)                                                                     \
	do {                                                                                       \
	} while (0)
#define wake_up(x)                                                                                 \
	do {                                                                                       \
	} while (0)
void sim_wait(void);
#define wait_event_timeout(wq, cond, t)                                                            \
	({                                                                                         \
		sim_wait();                                                                        \
		(cond) ? 1 : 0;                                                                    \
	})
static inline void init_completion(struct completion *c)
{
	c->done = 0;
}
static inline void reinit_completion(struct completion *c)
{
	c->done = 0;
}
static inline void complete(struct completion *c)
{
	c->done++;
}
static inline bool completion_done(struct completion *c)
{
	return c->done;
}
static inline int wait_for_completion_timeout(struct completion *c, long t)
{
	sim_wait();
	if (c->done) {
		c->done--;
		return 1;
	}
	return 0;
}
void arm_smccc_smc(unsigned long, unsigned long, unsigned long, unsigned long, unsigned long,
		   unsigned long, unsigned long, unsigned long, struct arm_smccc_res *);
void enable_irq(int);
void disable_irq(int);
void cpus_read_lock(void);
void cpus_read_unlock(void);
int rockchip_pmu_block(void);
void rockchip_pmu_unblock(void);
unsigned long clk_get_rate(struct clk *);
int regulator_set_voltage_triplet(struct regulator *, int, int, int);
static inline void cpu_latency_qos_add_request(struct pm_qos_request *q, int v)
{
	q->v = v;
}
static inline void cpu_latency_qos_update_request(struct pm_qos_request *q, int v)
{
	q->v = v;
}
static inline void cpu_latency_qos_remove_request(struct pm_qos_request *q)
{
}
static inline u32 readl(const void *p)
{
	return *(const volatile u32 *)p;
}
static inline void writel(u32 v, void *p)
{
	*(volatile u32 *)p = v;
	params_dirty = 1;
}
static inline void memset_io(void *p, int c, size_t n)
{
	memset(p, c, n);
	params_dirty = 1;
}
static inline int pfn_valid(unsigned long p)
{
	return 0;
}
void *ioremap(phys_addr_t, size_t);
static inline void iounmap(void *p)
{
}
static inline void *vmap(struct page **p, int c, int f, int g)
{
	return 0;
}
static inline void vunmap(void *p)
{
}
static inline struct page *phys_to_page(phys_addr_t p)
{
	return 0;
}
static inline void *kmalloc_array(size_t a, size_t b, int c)
{
	return calloc(a, b);
}
static inline void kfree(void *p)
{
	free(p);
}
static inline void *devm_kzalloc(struct device *d, size_t n, int f)
{
	return calloc(1, n);
}
static inline void *dev_get_drvdata(struct device *d)
{
	return d->drv;
}
static inline void platform_set_drvdata(struct platform_device *p, void *v)
{
	p->dev.drv = v;
}
int platform_get_irq_byname(struct platform_device *, const char *);
int devm_request_irq(struct device *, int, irqreturn_t (*)(int, void *), int, const char *, void *);
static inline const char *dev_name(struct device *d)
{
	return "dmc";
}
int devm_add_action(struct device *, void (*)(void *), void *);
#define devm_add_action_or_reset devm_add_action
struct regulator *devm_regulator_get(struct device *, const char *);
struct clk *devm_clk_get(struct device *, const char *);
struct clk *devm_clk_get_optional(struct device *, const char *);
static inline int of_property_read_u32(struct device_node *n, const char *p, u32 *v)
{
	return -EINVAL;
}
struct device_node *of_parse_phandle(struct device_node *, const char *, int);
static inline void of_node_put(struct device_node *n)
{
}
static inline bool of_device_is_available(struct device_node *n)
{
	return n && n->avail;
}
extern struct device_node vop;
#define for_each_compatible_node(np, a, b) for (np = &vop; np; np = NULL)
struct devfreq_event_dev *devfreq_event_get_edev_by_phandle(struct device *, const char *, int);
static inline int devfreq_event_enable_edev(struct devfreq_event_dev *e)
{
	e->x++;
	return 0;
}
static inline int devfreq_event_disable_edev(struct devfreq_event_dev *e)
{
	e->x--;
	return 0;
}
static inline int devfreq_event_get_event(struct devfreq_event_dev *e, struct devfreq_event_data *d)
{
	return 0;
}
int devfreq_suspend_device(struct devfreq *);
int devfreq_resume_device(struct devfreq *);
struct devfreq *devm_devfreq_add_device(struct device *, struct devfreq_dev_profile *, const char *,
					void *);
static inline int devm_pm_opp_set_regulators(struct device *d, const char *const *n)
{
	return 0;
}
static inline int devm_pm_opp_of_add_table(struct device *d)
{
	return 0;
}
struct dev_pm_opp *devfreq_recommended_opp(struct device *, unsigned long *, u32);
struct dev_pm_opp *dev_pm_opp_find_freq_exact(struct device *, unsigned long, bool);
struct dev_pm_opp *dev_pm_opp_find_freq_ceil(struct device *, unsigned long *);
int dev_pm_opp_disable(struct device *, unsigned long);
static inline unsigned long dev_pm_opp_get_freq(struct dev_pm_opp *o)
{
	return o->rate;
}
static inline int dev_pm_opp_get_supplies(struct dev_pm_opp *o, struct dev_pm_opp_supply *s)
{
	memcpy(s, o->s, sizeof o->s);
	return 0;
}
static inline void dev_pm_opp_put(struct dev_pm_opp *o)
{
}
