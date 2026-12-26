/* SPDX-License-Identifier: GPL-2.0 */
/* kx617_compat.h - force-included into every ABOX object: 5.10 -> 6.17 API bridges */
#ifndef KX617_COMPAT_H
#define KX617_COMPAT_H
#include <linux/version.h>
#include <linux/timer.h>
#include <linux/string.h>
#define from_timer(var, cb, field) timer_container_of(var, cb, field)
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)
#define strlcpy(d, s, n) ((size_t)strscpy(d, s, n))
#include <linux/vmalloc.h>
#include <linux/proc_fs.h>
#define PDE_DATA(i) pde_data(i)
#define no_llseek noop_llseek
/* ASoC 5.10 -> 6.x */
#define asoc_rtd_to_cpu(r, n) snd_soc_rtd_to_cpu(r, n)
#define asoc_rtd_to_codec(r, n) snd_soc_rtd_to_codec(r, n)
#define asoc_substream_to_rtd(s) snd_soc_substream_to_rtd(s)
/*
 * kx617: ABOX DAIs are always the CPU end of a link. 5.10 handed legacy CPU DAIs the link format
 * unflipped (codec perspective); 6.17 always flips the clock-provider bits for the CPU end. The vendor
 * set_fmt() code tests the old codec-perspective names, so map them onto the flipped values it now gets.
 */
#define SND_SOC_DAIFMT_CBM_CFM SND_SOC_DAIFMT_CBC_CFC
#define SND_SOC_DAIFMT_CBS_CFS SND_SOC_DAIFMT_CBP_CFP
#define SND_SOC_DAIFMT_CBM_CFS SND_SOC_DAIFMT_CBC_CFP
#define SND_SOC_DAIFMT_CBS_CFM SND_SOC_DAIFMT_CBP_CFC
#include <linux/uio.h>
#include <sound/soc.h>
#include <sound/pcm.h>
/* Samsung GKI additions missing in mainline */
#define snd_soc_dapm_weak_routes(dapm, routes, num) (0) /* kx617: weak routes not in 6.x */
static inline unsigned int snd_pcm_rate_range_to_bits(unsigned int rmin, unsigned int rmax)
{
	static const unsigned int r[] = { 5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000,
		64000, 88200, 96000, 176400, 192000, 352800, 384000 };
	unsigned int i, bits = 0;

	for (i = 0; i < ARRAY_SIZE(r); i++)
		if (r[i] >= rmin && r[i] <= rmax)
			bits |= snd_pcm_rate_to_rate_bit(r[i]);
	return bits;
}
#include <linux/panic_notifier.h>
#include <linux/pinctrl/consumer.h>
#include <linux/iommu.h>
/* 6.x removed per-device IOMMU fault handlers; ABOX runs on its own SysMMU code on b0s 6.17 */
#define iommu_register_device_fault_handler(dev, h, d) (0)
#define iommu_unregister_device_fault_handler(dev) (0)
/* ABOX SysMMU (v8) private page table - kx_abox_smmu.c */
struct scatterlist;
int kx_smmu_map(unsigned long iova, phys_addr_t pa, size_t size);
size_t kx_smmu_unmap(unsigned long iova, size_t size);
phys_addr_t kx_smmu_iova_to_phys(unsigned long iova);
ssize_t kx_smmu_map_sg(unsigned long iova, struct scatterlist *sg, unsigned int nents);
struct iommu_domain *kx_smmu_domain(struct device *dev);
void kx_smmu_resume(void);
#define iommu_get_domain_for_dev(dev) kx_smmu_domain(dev)
#define iommu_map(d, iova, pa, size, prot, gfp) kx_smmu_map(iova, pa, size)
#define iommu_unmap(d, iova, size) kx_smmu_unmap(iova, size)
#define iommu_iova_to_phys(d, iova) kx_smmu_iova_to_phys(iova)
#define iommu_map_sg(d, iova, sg, n, prot, gfp) kx_smmu_map_sg(iova, sg, n)
#endif
