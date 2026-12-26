// SPDX-License-Identifier: GPL-2.0
/*
 * kxov - apply a DT overlay blob (.dtbo) from a file at runtime; rmmod removes it again.
 *   insmod kxov.ko path=/data/kx617/audio/amp-i2c.dtbo
 * Several overlays: load copies renamed kxov2.ko etc. (module name must differ), or rmmod first.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/fs.h>
#include <linux/kernel_read_file.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>

static char *path = "/data/kx617/audio/amp-i2c.dtbo";
module_param(path, charp, 0444);
static int ovcs = -1;

static int __init kxov_init(void)
{
	void *buf = NULL;
	size_t sz = 0;
	ssize_t r;
	int ret;

	r = kernel_read_file_from_path(path, 0, &buf, INT_MAX, &sz, READING_UNKNOWN);
	if (r < 0) {
		pr_err("kxovhap: read %s failed %zd\n", path, r);
		return r;
	}
	ret = of_overlay_fdt_apply(buf, r, &ovcs, NULL);
	vfree(buf);
	pr_info("kxovhap: %s (%zd bytes) apply=%d ovcs=%d\n", path, r, ret, ovcs);
	if (ret) {
		if (ovcs >= 0)
			of_overlay_remove(&ovcs);
		return ret;
	}
	return 0;
}

static void __exit kxov_exit(void)
{
	if (ovcs >= 0)
		pr_info("kxovhap: remove ovcs %d = %d\n", ovcs, of_overlay_remove(&ovcs));
}
module_init(kxov_init);
module_exit(kxov_exit);
MODULE_LICENSE("GPL");
