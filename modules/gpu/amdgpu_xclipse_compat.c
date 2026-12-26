// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung sgpu ioctls for vulkan.samsung.so on mainline amdgpu (Xclipse 920), bookkeeping only.
 * uAPI: Samsung include/uapi/drm/amdgpu_drm.h. Idea and proof: JeyKul/s22u-mainline patch 0034.
 *
 * INSTANCE_DATA    hands out handles (sgpu uses them only to group debugfs memory reports)
 * WGP_GATING       sgpu really gates WGPs; here all stay on and that is what we report
 * MEM_PROFILE_ADD  debugfs memory report in sgpu; accepted and ignored
 */
#include <linux/module.h>
#include <drm/drm_file.h>
#include "amdgpu.h"
#include "amdgpu_xclipse_compat.h"

static bool xclipse_sgpu_ioctls = true;
module_param(xclipse_sgpu_ioctls, bool, 0644);
MODULE_PARM_DESC(xclipse_sgpu_ioctls, "Xclipse 920: answer Samsung's three extra ioctls (default 1)");

static uint xclipse_sgpu_calls[3];
module_param_array(xclipse_sgpu_calls, uint, NULL, 0444);
MODULE_PARM_DESC(xclipse_sgpu_calls, "calls seen: instance_data,wgp_gating,mem_profile");

static atomic_t xclipse_instance_id = ATOMIC_INIT(0);

static bool ok(struct amdgpu_device *adev, int n)
{
	if (!amdgpu_is_xclipse(adev) || !READ_ONCE(xclipse_sgpu_ioctls))
		return false;
	xclipse_sgpu_calls[n]++;
	return true;
}

int xclipse_instance_data_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	union drm_sgpu_instance_data *args = data;

	if (!ok(drm_to_adev(dev), 0))
		return -EINVAL;
	switch (args->in.op) {
	case SGPU_INSTANCE_DATA_OP_CREATE:
		args->out.handle = atomic_inc_return(&xclipse_instance_id);
		return 0;
	case SGPU_INSTANCE_DATA_OP_DESTROY:
		return 0;
	}
	return -EINVAL;
}

int xclipse_wgp_gating_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct amdgpu_device *adev = drm_to_adev(dev);
	union drm_amdgpu_wgp_gating *wgp = data;
	u32 n = adev->gfx.config.max_cu_per_sh / 2, op = wgp->in.op;

	if (!ok(adev, 1) || !n)
		return -EINVAL;
	memset(&wgp->out, 0, sizeof(wgp->out));
	switch (op) {
	case AMDGPU_WGP_GATING_WGP_CLOCK_ON:
		wgp->out.wgp_clock_on.number = n;
		return 0;
	case AMDGPU_WGP_GATING_WGP_AON:
		wgp->out.wgp_aon.number = n;
		wgp->out.wgp_aon.bitmap[0][0] = GENMASK(n - 1, 0);
		return 0;
	case AMDGPU_WGP_GATING_WGP_STATUS:
		wgp->out.wgp_status.bitmap[0][0] = GENMASK(n - 1, 0);
		return 0;
	}
	return -EINVAL;
}

int xclipse_mem_profile_add_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	return ok(drm_to_adev(dev), 2) ? 0 : -EINVAL;
}
