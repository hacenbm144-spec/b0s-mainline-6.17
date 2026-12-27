#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Patch a copy of Samsung's GPL gnssif driver (5.10) so it builds as one module on 6.17.

    python3 prepare.py /path/to/drivers/soc/samsung/gnssif /path/to/empty-build-dir

The vendor source is not part of this repository.
"""
import glob, os, re, shutil, sys

here = os.path.dirname(os.path.abspath(__file__))
src, out = sys.argv[1], os.path.abspath(sys.argv[2])
os.makedirs(out, exist_ok=True)
shutil.copytree(os.path.join(src, "include"), os.path.join(out, "include"), dirs_exist_ok=True)
for f in glob.glob(os.path.join(src, "*.[ch]")) + [os.path.join(here, n) for n in ("kx_gnss_shim.c", "kx_gnss.h", "Kbuild")]:
    shutil.copy(f, out)
os.chdir(out)
def rd(f): return open(f).read()
def wr(f,s): open(f,'w').write(s)
def r(f,a,b,c=1):
    s=rd(f); assert s.count(a)==c,(f,a[:70],s.count(a)); wr(f,s.replace(a,b))
for f in glob.glob('*.[ch]')+glob.glob('include/*.h'):
    if f.startswith('kx_'): continue
    s=rd(f)
    s=re.sub(r'#include <(soc/samsung/[^>]*|linux/soc/samsung/exynos-soc.h|linux/of_gpio.h)>\n','',s)
    s=s.replace('#include "../cal-if/acpm_dvfs.h"\n','')
    wr(f,s)
# one module: only the shim has module_init
r('gnss_main.c','module_platform_driver(gnss_driver);','struct platform_driver *kx_gnss_if = &gnss_driver;')
r('gnss_mbox.c','module_platform_driver(gnss_mbox_driver);','struct platform_driver *kx_gnss_mb = &gnss_mbox_driver;')
for f in('gnss_main.c','gnss_mbox.c'):
    s=rd(f); s=re.sub(r'MODULE_(DESCRIPTION|LICENSE)\([^;]*;\n','',s); s=re.sub(r'MODULE_DEVICE_TABLE\([^;]*;\n','',s); wr(f,s)
r('gnss_mbox.c','static int gnss_mbox_remove(struct platform_device *pdev)\n{\n	return 0;\n}','static void gnss_mbox_remove(struct platform_device *pdev)\n{\n}')
s=rd('gnss_mbox.c'); s=re.sub(r'EXPORT_SYMBOL\([^;]*;\n','',s); wr('gnss_mbox.c',s)
# no-map region: map it write-combined instead of vmap over its struct pages
s=rd('gnss_link_device_shmem.c'); i=s.index('static void __iomem *get_nc_region'); j=s.index('struct link_device *create_link_device_shmem')
s=s[:i]+'static void __iomem *get_nc_region(phys_addr_t base, size_t size)\n{\n	/* kx617: gnss_rmem is no-map here */\n	return base ? ioremap_wc(base, size) : NULL;\n}\n\n'+s[j:]
wr('gnss_link_device_shmem.c',s)
# kx617 (27 Dec 2026): the hypervisor step of 5.10 (firmware check + memory access for the GPS chip). OFF unless the module is loaded with stage2=1
r('gnss_io_device.c','		gif_err("Unable to load firmware\\n");\n		return -EFAULT;\n	}\n','		gif_err("Unable to load firmware\\n");\n		return -EFAULT;\n	}\n	err = kx_s2(iod->gc->pdata->shmem_base + iod->gc->pdata->code_offset, firmware_arg.firmware_size, iod->gc->pdata->code_allowed_size);\n	if (err)\n		return err;\n')
# kx617 (27 Dec): memory-region points at our empty kx-dtbo-sink node; take the real region from /reserved-memory by its name
r('gnss_main.c','	rmem = of_reserved_mem_lookup(np);\n	if (!rmem) {','	rmem = of_reserved_mem_lookup(np);\n	if (!rmem) {\n		struct device_node *rn = of_find_node_by_path("/reserved-memory/gnss_rmem@8a1600000");\n		struct resource res;\n\n		if (rn && !of_address_to_resource(rn, 0, &res) && resource_size(&res) == 0x600000) {\n			pdata->shmem_base = res.start;\n			pdata->shmem_size = resource_size(&res);\n			gif_info("rmem by name 0x%llX 0x%08X\\n", (u64)pdata->shmem_base, (u32)pdata->shmem_size);\n			of_node_put(rn);\n			return 0;\n		}')
