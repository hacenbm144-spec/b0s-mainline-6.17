/* SPDX-License-Identifier: MIT */
/* Samsung sgpu uAPI additions, values and layouts from Samsung's amdgpu_drm.h */
#ifndef __AMDGPU_XCLIPSE_COMPAT_H__
#define __AMDGPU_XCLIPSE_COMPAT_H__
#include <drm/drm_ioctl.h>

#define DRM_SGPU_INSTANCE_DATA		0x5d
#define DRM_AMDGPU_WGP_GATING		0x5e
#define DRM_SGPU_MEM_PROFILE_ADD	0x5f

#define AMDGPU_WGP_GATING_WGP_CLOCK_ON	1
#define AMDGPU_WGP_GATING_WGP_AON	2
#define AMDGPU_WGP_GATING_WGP_STATUS	3
#define SGPU_INSTANCE_DATA_OP_CREATE	1
#define SGPU_INSTANCE_DATA_OP_DESTROY	2

struct drm_amdgpu_wgp_gating_in {
	__u32 op;
	__u32 flags;
	__u32 value;
};
union drm_amdgpu_wgp_gating_out {
	struct { __u32 number; } wgp_clock_on;
	struct { __u32 number; __u32 bitmap[4][4]; } wgp_aon;
	struct { __u32 bitmap[4][4]; } wgp_status;
};
union drm_amdgpu_wgp_gating {
	struct drm_amdgpu_wgp_gating_in in;
	union drm_amdgpu_wgp_gating_out out;
};
struct drm_sgpu_mem_profile_add {
	__u64 buffer;
	__u32 len;
	__u32 instance_data_handle;
};
union drm_sgpu_instance_data {
	struct { __u32 op; __u32 handle; } in;
	struct { __u32 handle; } out;
};

#define DRM_IOCTL_SGPU_INSTANCE_DATA	DRM_IOWR(DRM_COMMAND_BASE + DRM_SGPU_INSTANCE_DATA, union drm_sgpu_instance_data)
#define DRM_IOCTL_AMDGPU_WGP_GATING	DRM_IOWR(DRM_COMMAND_BASE + DRM_AMDGPU_WGP_GATING, union drm_amdgpu_wgp_gating)
#define DRM_IOCTL_SGPU_MEM_PROFILE_ADD	DRM_IOWR(DRM_COMMAND_BASE + DRM_SGPU_MEM_PROFILE_ADD, struct drm_sgpu_mem_profile_add)

int xclipse_instance_data_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
int xclipse_wgp_gating_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
int xclipse_mem_profile_add_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
#endif
