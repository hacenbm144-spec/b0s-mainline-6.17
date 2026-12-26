/* SPDX-License-Identifier: GPL-2.0 */
/* kx617_compat.h - force-included into every cpif object: 5.10 -> 6.17 API bridges */
#ifndef KX617_COMPAT_H
#define KX617_COMPAT_H
#include <linux/version.h>
#include <linux/panic_notifier.h>

#include <linux/timer.h>
#include <linux/hrtimer.h>
#include <linux/string.h>
#define from_timer(var, cb, field) timer_container_of(var, cb, field)
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)
#define strlcpy(d, s, n) ((size_t)strscpy(d, s, n))
static inline enum hrtimer_restart kx_hrtimer_nop(struct hrtimer *t) { return HRTIMER_NORESTART; }
#define hrtimer_init(t, c, m) hrtimer_setup(t, kx_hrtimer_nop, c, m)

/* kx617: b0s 6.17 DT marks cp_rmem/cp_rmem1 no-map (stock does not), so the CP windows are not in the linear map.
 * cpif's phys_to_virt/virt_to_phys/dma_sync on them are redirected to a write-combine mapping (kx_cp_shim.c). */
#include <linux/types.h>
struct device;
void *kx_p2v(phys_addr_t pa);
phys_addr_t kx_v2p(const volatile void *va);
void kx_dma_sync_for_cpu(struct device *dev, dma_addr_t a, size_t sz, int dir);
void kx_dma_sync_for_device(struct device *dev, dma_addr_t a, size_t sz, int dir);
#endif
