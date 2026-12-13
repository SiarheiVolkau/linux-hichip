#ifndef __HICHIP_DRM_H__
#define __HICHIP_DRM_H__

#include <drm/drm.h>
#include <linux/types.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Submit flags */
#define DRM_HCGE_SUBMIT_WAIT         (1U << 0) /* block until the job finishes */
#define DRM_HCGE_JOB_USES_MATRIX     (1U << 1) /* this job uses matrix op, HW need to be prepared */

/* Allocate a GEM CMA buffer for a surface */
struct drm_hcge_gem_create {
	__u32 width;       /* in */
	__u32 height;      /* in */
	__u32 bpp;         /* in: 1, 2, 3 or 4 are allowed */
	__u32 pitch;       /* in/out: 0 -> driver chooses aligned pitch; returns actual pitch */

	__u32 handle;      /* out: GEM handle for the calling drm_file */
	__u32 pad;
	__u64 size;        /* out: allocated buffer size in bytes */
};

struct drm_hcge_gem_mmap {
	__u32 handle;  /* Input: GEM handle from GEM_CREATE */
	__u32 pad;     /* Padding for 64-bit alignment */
	__u64 offset;  /* Output: Fake offset to pass to libc mmap() */
};

/* Submit a job */
struct drm_hcge_job_desc {
	__u32 job_id;       /* out: job ID for DRM_IOCTL_HCGE_WAIT if called without DRM_HCGE_SUBMIT_WAIT */
	__u32 job_flags;    /*  in: DRM_HCGE_SUBMIT_WAIT | DRM_HCGE_JOB_USES_MATRIX */

	/* in: destination GEM handle */
	__u32 dst_handle;
	__u32 dst_words[3];

        /* in: source GEM handle */
	__u32 src_handle;
	__u32 src_words[2];

	/* in: ptn GEM handle */
	__u32 ptn_handle;
	__u32 ptn_words[3];

	/* in: mask GEM handle */
	__u32 mask_handle;
	__u32 mask_words[3];

	/* in: describes the job operation */
	__u32 control_word;
	__u32 function_word;
	__u32 clut_words[2];
	__u32 clip_words[2];
	__u32 rop_word;
	__u32 colorkey_words[2];
	__u32 color_words[3];
	__u32 dither_words[2];
	__u32 paint_type_word;
	__u32 dfb_gcolor_word;
	__u32 matrix_words[7];

#if 0
	/* TODO in: flt words for completeness */
	__u32 flt_words[128];
#endif
};

/* Wait for job completion */
struct drm_hcge_wait {
	__s64 timeout_ns;  /* in: < 0 for infinite wait, 0 for non-blocking poll, > 0 for timeout in ns */
	__u32 job_id;      /* in */
	__u32 flags;       /* in: reserved, must be 0 */
	__u32 pad;
};

#define DRM_HCGE_GEM_CREATE  0x00
#define DRM_HCGE_GEM_MMAP    0x01
#define DRM_HCGE_ADD_JOB     0x02
#define DRM_HCGE_WAIT        0x03

#define DRM_IOCTL_HCGE_GEM_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HCGE_GEM_CREATE, struct drm_hcge_gem_create)

#define DRM_IOCTL_HCGE_GEM_MMAP   \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HCGE_GEM_MMAP, struct drm_hcge_gem_mmap)

#define DRM_IOCTL_HCGE_ADD_JOB \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HCGE_ADD_JOB, struct drm_hcge_job_desc)

#define DRM_IOCTL_HCGE_WAIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HCGE_WAIT, struct drm_hcge_wait)

#if defined(__cplusplus)
}
#endif

#endif /* __HICHIP_DRM_H__ */
