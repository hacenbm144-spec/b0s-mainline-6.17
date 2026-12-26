// SPDX-License-Identifier: GPL-2.0
// kxsenpop: create platform devices for /is_sensorN nodes that of_platform_populate skipped,
// and strip sink pinctrl phandles from sensor-module nodes so pinctrl_bind_pins stops deferring them.
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/device.h>

static char *nodes = "/is_sensor0@17030000,/is_sensor1@17040000,/is_sensor2@17050000,/is_sensor3@17060000,/is_sensor4@17070000";
module_param(nodes, charp, 0444);
static char *strip = "/is_sensor_gh1@10,/is_sensor_hm3@10,/is_sensor_imx563@10,/is_sensor_imx754@1A,/is_sensor_imx754_mirrorflip@1A";
module_param(strip, charp, 0444);

static const char * const pprops[] = { "pinctrl-names", "pinctrl-0", "pinctrl-1", "pinctrl-2", "pinctrl-3", "pinctrl-4", "pinctrl-5" };

static void do_nodes(void)
{
	char *buf = kstrdup(nodes, GFP_KERNEL), *p = buf, *tok;
	if (!buf)
		return;
	while ((tok = strsep(&p, ",")) != NULL) {
		struct device_node *np = of_find_node_by_path(tok);
		struct platform_device *pd;
		if (!np || !*tok)
			continue;
		if (!of_device_is_available(np)) {
			of_node_put(np);
			continue;
		}
		pd = of_find_device_by_node(np);
		if (pd) {
			put_device(&pd->dev);
			of_node_put(np);
			continue;
		}
		of_node_clear_flag(np, OF_POPULATED);
		pd = of_platform_device_create(np, NULL, NULL);
		pr_info("kxsenpop: %s -> %s\n", tok, pd ? dev_name(&pd->dev) : "FAILED");
		of_node_put(np);
	}
	kfree(buf);
}

static u32 kx_next_ph = 0x7f000000;

/* map a sink gpio-bank node to the live "<name>-gpio-bank" node; return its phandle (assigning one if needed) */
static u32 live_bank_phandle(struct device_node *sink)
{
	char nm[48];
	struct device_node *live;
	u32 ph;
	snprintf(nm, sizeof(nm), "%s-gpio-bank", sink->name);
	live = of_find_node_by_name(NULL, nm);
	if (!live)
		return 0;
	if (!live->phandle)
		live->phandle = kx_next_ph++;
	ph = live->phandle;
	of_node_put(live);
	return ph;
}

static int is_gpio_prop(const char *n)
{
	size_t l = strlen(n);
	if (!strcmp(n, "gpio") || !strcmp(n, "gpios") || !strcmp(n, "gpio_mclk"))
		return 1;
	if (l > 5 && (!strcmp(n + l - 5, "-gpio") || !strcmp(n + l - 5, "_gpio")))
		return 1;
	if (l > 6 && (!strcmp(n + l - 6, "-gpios") || !strcmp(n + l - 6, "_gpios")))
		return 1;
	return 0;
}

static int remap_node(struct device_node *np)
{
	struct property *pp, *np2;
	struct device_node *child;
	int n = 0;

	struct property *pnext;
	for (pp = np->properties; pp; pp = pnext) {
		__be32 *v;
		pnext = pp->next;
		int i, cells, changed = 0;
		if (!is_gpio_prop(pp->name) || pp->length < 12 || pp->length % 12)
			continue;
		cells = pp->length / 4;
		v = kmemdup(pp->value, pp->length, GFP_KERNEL);
		if (!v)
			continue;
		for (i = 0; i + 2 < cells; i += 3) {
			struct device_node *tgt = of_find_node_by_phandle(be32_to_cpu(v[i]));
			if (!tgt)
				continue;
			if (tgt->parent && of_node_name_eq(tgt->parent, "kx-dtbo-sink")) {
				u32 ph = live_bank_phandle(tgt);
				if (ph) {
					v[i] = cpu_to_be32(ph);
					changed = 1;
				} else {
					pr_info("kxsenpop: %pOF/%s: no live bank for %s\n", np, pp->name, tgt->name);
				}
			}
			of_node_put(tgt);
		}
		if (!changed) {
			kfree(v);
			continue;
		}
		np2 = kzalloc(sizeof(*np2), GFP_KERNEL);
		np2->name = kstrdup(pp->name, GFP_KERNEL);
		np2->length = pp->length;
		np2->value = v;
		if (!of_remove_property(np, pp) && !of_add_property(np, np2))
			n++;
		/* property list changed: restart walk is unnecessary since of_update_property swaps in place */
	}
	for_each_child_of_node(np, child)
		n += remap_node(child);
	return n;
}

static void do_strip(void)
{
	char *buf = kstrdup(strip, GFP_KERNEL), *p = buf, *tok;
	int i, n;
	if (!buf)
		return;
	while ((tok = strsep(&p, ",")) != NULL) {
		struct device_node *np = of_find_node_by_path(tok);
		struct platform_device *pd;
		if (!np || !*tok)
			continue;
		for (i = 0, n = 0; i < ARRAY_SIZE(pprops); i++) {
			struct property *pp = of_find_property(np, pprops[i], NULL);
			if (pp && !of_remove_property(np, pp))
				n++;
		}
		pr_info("kxsenpop: %s: remapped %d gpio props\n", tok, remap_node(np));
		pd = of_find_device_by_node(np);
		if (pd) {
			int r = 0;
			if (!pd->dev.driver)
				r = device_reprobe(&pd->dev);
			pr_info("kxsenpop: strip %s: %d props, reprobe %d, bound=%d\n", tok, n, r, pd->dev.driver != NULL);
			put_device(&pd->dev);
		} else {
			pr_info("kxsenpop: strip %s: %d props, no device\n", tok, n);
		}
		of_node_put(np);
	}
	kfree(buf);
}

static int __init kxsenpop_init(void)
{
	do_nodes();
	do_strip();
	return 0;
}

static void __exit kxsenpop_exit(void) { }
module_init(kxsenpop_init);
module_exit(kxsenpop_exit);
MODULE_LICENSE("GPL");
