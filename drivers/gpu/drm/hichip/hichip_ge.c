// SPDX-License-Identifier: GPL-2.0
#include <linux/clk.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/wait.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_prime.h>

#include <drm/hichip_drm.h>

#define HCGE_DRIVER_NAME "hcge"
#define HCGE_DRIVER_DESC "HCGE 2D Fixed-Pipeline DRM Render Driver"
#define HCGE_DRIVER_MAJOR 1
#define HCGE_DRIVER_MINOR 0
#define HCGE_DRIVER_PATCH 0

#define HCGE_REG_CTRL      0x0000
#define  HCGE_CTRL_IRQEN   BIT(17) /* always set */
#define  HCGE_CTRL_MEMEN   BIT(31) /* SW memory access, always set */
#define HCGE_REG_START     0x0004 /* write 0b10 into two LSB bits, rest is reserved */
#define  HCGE_START_MASK   0x0003
#define  HCGE_START_CMD    0x0002
#define HCGE_REG_STATUS    0x0008
#define  HCGE_STATUS_BUSY  BIT(31)
#define HCGE_REG_FIRST_PTR 0x0010
#define HCGE_REG_LAST_PTR  0x0014
#define HCGE_REG_ID        0x00ac /* version like */
#define HCGE_REG_F0        0x00f0 /* set to 0 on reset */

#define HCGE_IRQ_DONE      BIT(0)

struct hcge_priv;

struct hcge_job {
	struct kref refcount;
	struct hcge_priv *priv;
	int id;
	struct drm_hcge_job_desc req;
	struct drm_gem_object *dst_gem;
	struct drm_gem_object *src_gem;
	struct drm_gem_object *ptn_gem;
	struct drm_gem_object *mask_gem;
	bool done;
};

struct hcge_priv {
	struct drm_device drm;
	struct device *dev;
	void __iomem *base;
	int irq;

	struct clk *clk;
	struct reset_control *rst;

	/* Single descriptor page for initial 1-job-at-a-time execution */
	u32 *desc_vaddr;
	u32 *header_vaddr;
	dma_addr_t desc_dma_addr;
	dma_addr_t header_dma_addr;

	/* Single-active-job serialization across multiple clients */
	struct mutex hw_lock;
	struct workqueue_struct *job_wq;
	struct work_struct worker;

	spinlock_t queue_lock;
	struct list_head pending_jobs;
	bool prev_job_uses_matrix;
	struct hcge_job *active_job;
	struct hcge_job *completed_job;
	wait_queue_head_t done_wq;

	spinlock_t jobs_idr_lock;
	struct idr jobs_idr;
};

struct hcge_job_entry {
	struct list_head node;
	struct hcge_job *job;
};

static inline struct hcge_priv *to_hcge_priv(struct drm_device *dev)
{
	return container_of(dev, struct hcge_priv, drm);
}

static void hcge_job_release(struct kref *ref)
{
	struct hcge_job *job = container_of(ref, struct hcge_job, refcount);

	if (job->mask_gem)
		drm_gem_object_put(job->mask_gem);
	if (job->ptn_gem)
		drm_gem_object_put(job->ptn_gem);
	if (job->src_gem && job->src_gem != job->dst_gem)
		drm_gem_object_put(job->src_gem);
	if (job->dst_gem)
		drm_gem_object_put(job->dst_gem);

	kfree(job);
}

static inline void hcge_job_get(struct hcge_job *job)
{
	kref_get(&job->refcount);
}

static inline void hcge_job_put(struct hcge_job *job)
{
	if (job)
		kref_put(&job->refcount, hcge_job_release);
}

static struct hcge_job *hcge_job_get_by_id(struct hcge_priv *priv, u64 job_id)
{
	struct hcge_job *job;
	unsigned long flags;

	spin_lock_irqsave(&priv->jobs_idr_lock, flags);
	job = idr_find(&priv->jobs_idr, job_id);
	if (job && !kref_get_unless_zero(&job->refcount))
		job = NULL;
	spin_unlock_irqrestore(&priv->jobs_idr_lock, flags);

	return job;
}

static int hcge_hw_power_on(struct hcge_priv *priv)
{
	int ret;
	u32 ctl;
	u32 *hdr = priv->header_vaddr;

	ret = clk_prepare_enable(priv->clk);
	if (ret)
		return ret;

	ret = reset_control_deassert(priv->rst);
	if (ret)
		goto err_clk;

	priv->prev_job_uses_matrix = false;

	writel(0, priv->base + HCGE_REG_F0);
	ctl = readl(priv->base + HCGE_REG_CTRL);
	ctl |= HCGE_CTRL_MEMEN | HCGE_CTRL_IRQEN;
	writel(ctl, priv->base + HCGE_REG_CTRL);

	hdr[0] = priv->header_dma_addr;
	hdr[1] = priv->header_dma_addr + PAGE_SIZE;
	hdr[2] = 0;
	hdr[3] = 0;
	hdr[4] = 1;
	hdr[6] = priv->header_dma_addr & ~1u;
	wmb();

	writel(priv->header_dma_addr, priv->base + HCGE_REG_FIRST_PTR);
	writel(priv->header_dma_addr, priv->base + HCGE_REG_LAST_PTR);
	return 0;

err_clk:
	clk_disable_unprepare(priv->clk);
	return ret;
}

static void hcge_hw_power_off(struct hcge_priv *priv)
{
	reset_control_assert(priv->rst);
	clk_disable_unprepare(priv->clk);
}

static void hcge_gem_sync_for_device(struct hcge_priv *priv,
				     struct drm_gem_object *gem)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(gem);

	/* Ensure CPU writes (e.g. via mmap) are flushed/visible to 2D DMA */
	if (!dma_obj->sgt)
		dma_sync_single_for_device(priv->dev, dma_obj->dma_addr,
					   gem->size, DMA_BIDIRECTIONAL);
}

static void hcge_gem_sync_for_cpu(struct hcge_priv *priv,
				  struct drm_gem_object *gem)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(gem);

	/* Ensure 2D DMA writes are visible before CPU reads via mmap */
	if (!dma_obj->sgt)
		dma_sync_single_for_cpu(priv->dev, dma_obj->dma_addr,
					gem->size, DMA_BIDIRECTIONAL);
}

static struct hcge_job *hcge_job_alloc(struct hcge_priv *priv,
				       const struct drm_hcge_job_desc *req,
				       struct drm_gem_object *dst_gem,
				       struct drm_gem_object *src_gem,
				       struct drm_gem_object *ptn_gem,
				       struct drm_gem_object *mask_gem)
{
	struct hcge_job *job;
	unsigned long flags;
	int idr_id;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return NULL;

	kref_init(&job->refcount);
	job->priv = priv;

	job->req = *req;
	job->dst_gem = dst_gem;
	job->src_gem = src_gem;
	job->ptn_gem = ptn_gem;
	job->mask_gem = mask_gem;

	spin_lock_irqsave(&priv->jobs_idr_lock, flags);
	idr_id = idr_alloc_cyclic(&priv->jobs_idr, job, 1, 0, GFP_ATOMIC);
	if (idr_id < 0) {
		spin_unlock_irqrestore(&priv->jobs_idr_lock, flags);
		kfree(job);
		return NULL;
	}
	job->id = idr_id;
	spin_unlock_irqrestore(&priv->jobs_idr_lock, flags);

	return job;
}

static void hcge_append_matrix_fix(u32 phy_addr,
				   u32 **desc_start_addr)
{
	u32 *desc = *desc_start_addr;

	/* TODO explain what it does */
	desc[0]  = 0x8100c002;
	desc[1]  = 0x80020000;
	desc[2]  = phy_addr & 0x0fffffff;
	desc[3]  = 0x02000307;
	desc[4]  = 0x00000001;
	desc[5]  = 0x10100000;
	desc[6]  = 0x00001002;
	desc[7]  = 0x10100000;
	desc[8]  = 0x00001002;
	desc[9]  = 0x00000000;
	desc[10] = 0x00010002;
	desc[11] = 0x00000000;
	desc += 12;
	*desc_start_addr = desc;
}

static void hcge_append_matrix_disable(u32 **desc_start_addr)
{
	u32 *desc = *desc_start_addr;

	/* TODO explain what it does */
	desc[0] = 0x81005402;
	desc[1] = 0x00000000;
	desc[2] = 0x00000000;
	desc += 3;
	*desc_start_addr = desc;
}

static inline u32 hcge_append_highmem_addr(u32 phy_addr, u32 nibble,
					   u32 **desc_start_addr)
{
	u32 *desc = *desc_start_addr;

	if (phy_addr > 0x0fffffff) {
		desc[0] = 0x81000001 | ((nibble + 0x2f) << 10);
		desc[1] = phy_addr;
		*desc_start_addr = desc + 2;
		phy_addr = (phy_addr & 0x0fffffff) | (nibble << 28);
	}
	return phy_addr;
}

static void hcge_build_hw_desc(struct hcge_priv *priv, struct hcge_job *job,
			       u32 **desc_start_addr)
{
	struct drm_hcge_job_desc *jd = &job->req;
	struct drm_gem_dma_object *dma_obj = NULL;
	u32 dst_phyaddr = 0, src_phyaddr = 0, ptn_phyaddr = 0, mask_phyaddr = 0;
	u32 *desc;

	if ((jd->job_flags & DRM_HCGE_JOB_USES_MATRIX)) {
		if (!priv->prev_job_uses_matrix) {
			if (job->dst_gem) {
				dma_obj = to_drm_gem_dma_obj(job->dst_gem);
				dst_phyaddr = lower_32_bits(dma_obj->dma_addr);
			}
			hcge_append_matrix_fix(dst_phyaddr, desc_start_addr);
		}
	} else {
		if (priv->prev_job_uses_matrix)
			hcge_append_matrix_disable(desc_start_addr);
	}

	if (job->dst_gem) {
		dma_obj = to_drm_gem_dma_obj(job->dst_gem);
		dst_phyaddr = lower_32_bits(dma_obj->dma_addr);
		dst_phyaddr = hcge_append_highmem_addr(dst_phyaddr,
				1u, desc_start_addr);
	}
	if (job->src_gem) {
		u32 nibble = job->src_gem == job->dst_gem ? 2u : 3u; /* FIXME: likely incorrect */

		dma_obj = to_drm_gem_dma_obj(job->src_gem);
		src_phyaddr = lower_32_bits(dma_obj->dma_addr);
		src_phyaddr = hcge_append_highmem_addr(src_phyaddr,
				nibble, desc_start_addr);
	}
	if (job->ptn_gem) {
		dma_obj = to_drm_gem_dma_obj(job->ptn_gem);
		ptn_phyaddr = lower_32_bits(dma_obj->dma_addr);
		ptn_phyaddr = hcge_append_highmem_addr(ptn_phyaddr,
				3u, desc_start_addr);
	}
	if (job->mask_gem) {
		dma_obj = to_drm_gem_dma_obj(job->mask_gem);
		mask_phyaddr = lower_32_bits(dma_obj->dma_addr);
		mask_phyaddr = hcge_append_highmem_addr(mask_phyaddr,
				4u, desc_start_addr);
	}

	desc = *desc_start_addr;

	/* sanitize control word, flt u32[128] not supported yet */
	jd->control_word &= GENMASK(18, 0);

	desc[0] = 0x02000000 | jd->control_word;
	desc += 1;

	if (jd->control_word & BIT(0)) {
		desc[0] = jd->function_word;
		desc += 1;
	}
	if (jd->control_word & BIT(1)) {
		desc[0] = dst_phyaddr;
		desc[1] = jd->dst_words[0];
		desc += 2;
	}

	if (jd->control_word & BIT(2)) {
		desc[0] = src_phyaddr;
		desc[1] = jd->src_words[0];
		desc += 2;
	}

	if (jd->control_word & BIT(3)) {
		desc[0] = ptn_phyaddr;
		desc[1] = jd->ptn_words[0];
		desc += 2;
	}

	if (jd->control_word & BIT(4)) {
		desc[0] = mask_phyaddr;
		desc[1] = jd->mask_words[0];
		desc += 2;
	}

	if (jd->control_word & BIT(5)) {
		desc[0] = jd->color_words[0];
		desc[1] = jd->color_words[1];
		desc[2] = jd->color_words[2];
		desc += 3;
	}

	if (jd->control_word & BIT(6)) {
		desc[0] = jd->paint_type_word;
		desc += 1;
	}

	if (jd->control_word & BIT(7)) {
		desc[0] = jd->colorkey_words[0];
		desc[1] = jd->colorkey_words[1];
		desc += 2;
	}

	if (jd->control_word & BIT(8)) {
		desc[0] = jd->dst_words[1];
		desc[1] = jd->dst_words[2];
		desc += 2;
	}

	if (jd->control_word & BIT(9)) {
		desc[0] = jd->src_words[1];
		desc += 1;
	}

	if (jd->control_word & BIT(10)) {
		desc[0] = jd->ptn_words[1];
		desc[1] = jd->ptn_words[2];
		desc += 2;
	}

	if (jd->control_word & BIT(11)) {
		desc[0] = jd->mask_words[1];
		desc[1] = jd->mask_words[2];
		desc += 2;
	}

	if (jd->control_word & BIT(12)) {
		desc[0] = jd->dither_words[0];
		desc += 1;
	}

	if (jd->control_word & BIT(13)) {
		desc[0] = jd->clut_words[0];
		desc[1] = jd->clut_words[1];
		desc += 2;
	}

	if (jd->control_word & BIT(14)) {
		desc[0] = jd->clip_words[0];
		desc[1] = jd->clip_words[1];
		desc += 2;
	}

	if (jd->control_word & BIT(15)) {
		desc[0] = jd->rop_word;
		desc += 1;
	}

	if (jd->control_word & BIT(16)) {
		desc[0] = jd->dither_words[1];
		desc += 1;
	}

	if (jd->control_word & BIT(17)) {
		desc[0] = jd->dfb_gcolor_word;
		desc += 1;
	}

	if (jd->control_word & BIT(18)) {
		desc[0] = jd->matrix_words[0];
		desc[1] = jd->matrix_words[1];
		desc[2] = jd->matrix_words[2];
		desc[3] = jd->matrix_words[3];
		desc[4] = jd->matrix_words[4];
		desc[5] = jd->matrix_words[5];
		desc[6] = jd->matrix_words[6];
		desc += 7;
	}

	*desc_start_addr = desc;
	priv->prev_job_uses_matrix = !!(jd->job_flags & DRM_HCGE_JOB_USES_MATRIX);
}

/* Write single descriptor into the 1-page coherent buffer and trigger HW */
static int hcge_hw_start_job(struct hcge_priv *priv, struct hcge_job *job)
{
	u32 *desc = priv->desc_vaddr; //< assuming single job
	u32 *tail = desc;

	if (job->dst_gem)
		hcge_gem_sync_for_device(priv, job->dst_gem);

	if (job->src_gem && job->src_gem != job->dst_gem)
		hcge_gem_sync_for_device(priv, job->src_gem);

	if (job->ptn_gem)
		hcge_gem_sync_for_device(priv, job->ptn_gem);

	if (job->mask_gem)
		hcge_gem_sync_for_device(priv, job->mask_gem);

	hcge_build_hw_desc(priv, job, &tail);

	/* Ensure descriptor writes are visible to GE before start */
	wmb();

	u32 val = (uintptr_t)tail - (uintptr_t)desc;
	if (val < 4)
		return -EINVAL;
	u32 first = lower_32_bits(priv->desc_dma_addr);
	u32 last = first + val - 4;

	writel(first, priv->base + HCGE_REG_FIRST_PTR);
	writel(last,  priv->base + HCGE_REG_LAST_PTR);
	priv->header_vaddr[6] = first & ~1u;
	wmb();

	val = readl(priv->base + HCGE_REG_CTRL);
	val |= HCGE_CTRL_IRQEN | HCGE_CTRL_MEMEN;
	writel(val, priv->base + HCGE_REG_CTRL);

	priv->header_vaddr[2] = 0;
	wmb();

	val = readl(priv->base + HCGE_REG_START);
	val &= ~HCGE_START_MASK;
	val |= HCGE_START_CMD;
	writel(val, priv->base + HCGE_REG_START);

	return 0;
}

static void hcge_hw_notify_done(struct hcge_priv *priv)
{
	struct hcge_job *job;
	unsigned long flags;

	spin_lock_irqsave(&priv->queue_lock, flags);
	job = priv->active_job;
	priv->active_job = NULL;
	if (job) {
		job->done = true;
		priv->completed_job = job;
	}

	spin_unlock_irqrestore(&priv->queue_lock, flags);

	wake_up_interruptible_all(&priv->done_wq);
	queue_work(priv->job_wq, &priv->worker);
}

static irqreturn_t hcge_irq_handler(int irq, void *data)
{
	struct hcge_priv *priv = data;
	u32 status;

	(void)irq;

	status = readl(priv->base + HCGE_REG_STATUS);
	if (!(status & HCGE_IRQ_DONE))
		return IRQ_NONE;

	/* Clear pending interrupt status in HW */
	writel(status, priv->base + HCGE_REG_STATUS);

	hcge_hw_notify_done(priv);
	return IRQ_HANDLED;
}

static void hcge_job_finish_cleanup(struct hcge_priv *priv, struct hcge_job *job)
{
	unsigned long flags;

	if (!job)
		return;

	if (job->dst_gem)
		hcge_gem_sync_for_cpu(priv, job->dst_gem);

	/* Remove from IDR first so new waiters won't look up a retiring job */
	spin_lock_irqsave(&priv->jobs_idr_lock, flags);
	idr_remove(&priv->jobs_idr, job->id);
	spin_unlock_irqrestore(&priv->jobs_idr_lock, flags);

	/* Drop the worker/execution reference; any waiters holding kref keep job alive */
	hcge_job_put(job);
}

static void hcge_job_worker(struct work_struct *work)
{
	struct hcge_priv *priv = container_of(work, struct hcge_priv, worker);

	mutex_lock(&priv->hw_lock);

	for (;;) {
		struct hcge_job_entry *entry = NULL;
		struct hcge_job *finished_job = NULL;
		struct hcge_job *next_job = NULL;
		unsigned long flags;
		int err;

		spin_lock_irqsave(&priv->queue_lock, flags);

		/* Check if previous active job finished and needs post-IRQ cleanup */
		if (!priv->active_job && priv->completed_job) {
			finished_job = priv->completed_job;
			priv->completed_job = NULL;
		}

		/* If HW is still busy or a cleanup is pending, handle that first */
		if (!finished_job && !priv->active_job) {
			entry = list_first_entry_or_null(&priv->pending_jobs,
							 struct hcge_job_entry,
							 node);
			if (entry) {
				list_del(&entry->node);
				priv->active_job = entry->job;
				next_job = entry->job;
			}
		}

		spin_unlock_irqrestore(&priv->queue_lock, flags);

		if (entry)
			kfree(entry);

		if (finished_job) {
			hcge_job_finish_cleanup(priv, finished_job);
			continue;
		}

		if (!next_job)
			break;

		err = hcge_hw_start_job(priv, next_job);
		if (err) {
			/* Mark failed immediately and let next iteration clean it up */
			hcge_hw_notify_done(priv);
			continue;
		}

		/* Single-job-at-a-time: wait for IRQ to signal completion */
		break;
	}

	mutex_unlock(&priv->hw_lock);
}

static int hcge_ioctl_gem_create(struct drm_device *dev, void *data,
				 struct drm_file *file)
{
	struct drm_hcge_gem_create *args = data;
	struct drm_gem_dma_object *dma_obj;
	u32 pitch;
	size_t size;

	if (!args->width || !args->height)
		return -EINVAL;

	if (args->bpp == 0 || args->bpp > 4)
		return -EINVAL;

	if (args->pitch) {
		if (args->pitch < args->width * args->bpp)
			return -EINVAL;
		pitch = args->pitch;
	} else {
		if (check_mul_overflow(args->width, args->bpp, &pitch))
			return -EOVERFLOW;
	}

	if (check_mul_overflow((size_t)pitch, (size_t)args->height, &size))
		return -EOVERFLOW;

	dma_obj = drm_gem_dma_create(dev, size);
	if (IS_ERR(dma_obj))
		return PTR_ERR(dma_obj);

	{
		u32 handle = 0;
		int ret = drm_gem_handle_create(file, &dma_obj->base, &handle);

		drm_gem_object_put(&dma_obj->base);
		if (ret)
			return ret;

		args->pitch = pitch;
		args->handle = handle;
		args->size = size;
	}

	return 0;
}

static int hcge_ioctl_gem_mmap(struct drm_device *dev, void *data,
			       struct drm_file *file)
{
	struct drm_hcge_gem_mmap *args = data;
	struct drm_gem_object *obj;
	int ret;

	if (args->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	ret = drm_gem_create_mmap_offset(obj);
	if (ret == 0)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);

	drm_gem_object_put(obj);
	return ret;
}

static int __hcge_ioctl_add_job(struct drm_device *dev, void *data,
				struct drm_file *file)
{
	struct hcge_priv *priv = to_hcge_priv(dev);
	struct drm_hcge_job_desc *args = data;
	struct drm_gem_object *dst_gem = NULL;
	struct drm_gem_object *src_gem = NULL;
	struct drm_gem_object *ptn_gem = NULL;
	struct drm_gem_object *mask_gem = NULL;
	struct hcge_job *job;
	struct hcge_job_entry *entry;
	unsigned long flags;
	int ret;

	if (args->dst_handle) {
		dst_gem = drm_gem_object_lookup(file, args->dst_handle);
		if (!dst_gem)
			return -ENOENT;
	}

	if (args->src_handle) {
		if (args->src_handle == args->dst_handle)
			src_gem = dst_gem;
		else {
			src_gem = drm_gem_object_lookup(file, args->src_handle);
			if (!src_gem) {
				ret = -ENOENT;
				goto err_put_gem;
			}
		}
	}

	if (args->ptn_handle) {
		ptn_gem = drm_gem_object_lookup(file, args->ptn_handle);
		if (!ptn_gem) {
			ret = -ENOENT;
			goto err_put_gem;
		}
	}

	if (args->mask_handle) {
		mask_gem = drm_gem_object_lookup(file, args->mask_handle);
		if (!mask_gem) {
			ret = -ENOENT;
			goto err_put_gem;
		}
	}

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		ret = -ENOMEM;
		goto err_put_gem;
	}

	job = hcge_job_alloc(priv, args, dst_gem, src_gem, ptn_gem, mask_gem);
	if (!job) {
		ret = -ENOMEM;
		goto err_free_entry;
	}

	entry->job = job;

	/* Hold a waiter reference if we need to read job->done below */
	if (args->job_flags & DRM_HCGE_SUBMIT_WAIT)
		hcge_job_get(job);
	else
		args->job_id = job->id;

	spin_lock_irqsave(&priv->queue_lock, flags);
	list_add_tail(&entry->node, &priv->pending_jobs);
	spin_unlock_irqrestore(&priv->queue_lock, flags);

	queue_work(priv->job_wq, &priv->worker);

	if (args->job_flags & DRM_HCGE_SUBMIT_WAIT) {
		ret = wait_event_interruptible(priv->done_wq, job->done);
		hcge_job_put(job);
		if (ret)
			return ret;
	}

	return 0;

err_free_entry:
	kfree(entry);

err_put_gem:
	if (mask_gem)
		drm_gem_object_put(mask_gem);
	if (ptn_gem)
		drm_gem_object_put(ptn_gem);
	if (src_gem && src_gem != dst_gem)
		drm_gem_object_put(src_gem);
	if (dst_gem)
		drm_gem_object_put(dst_gem);
	return ret;
}

static int hcge_ioctl_add_job(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	int idx, ret;

	if (!drm_dev_enter(dev, &idx))
		return -ENODEV;
	ret = __hcge_ioctl_add_job(dev, data, file);
	drm_dev_exit(idx);
	return ret;
}

static int hcge_ioctl_wait(struct drm_device *dev, void *data,
			   struct drm_file *file)
{
	struct hcge_priv *priv = to_hcge_priv(dev);
	struct drm_hcge_wait *args = data;
	struct hcge_job *job;
	long timeout_jiffies;
	long rem;
	bool is_done;

	(void)file;

	if (!args->job_id || args->flags)
		return -EINVAL;

	job = hcge_job_get_by_id(priv, args->job_id);
	if (!job)
		return 0; /* likely done and removed */

	if (args->timeout_ns < 0) {
		rem = wait_event_interruptible(priv->done_wq, job->done);
		hcge_job_put(job);
		if (rem < 0)
			return (int)rem;
		return 0;
	}

	if (args->timeout_ns == 0) {
		is_done = job->done;
		hcge_job_put(job);
		return is_done ? 0 : -ETIME;
	}

	timeout_jiffies = nsecs_to_jiffies((u64)args->timeout_ns);
	rem = wait_event_interruptible_timeout(priv->done_wq, job->done,
					       timeout_jiffies);
	is_done = job->done;
	hcge_job_put(job);

	if (rem < 0)
		return (int)rem;
	if (rem == 0 || !is_done)
		return -ETIME;

	return 0;
}

static const struct drm_ioctl_desc hcge_ioctls[] = {
	DRM_IOCTL_DEF_DRV(HCGE_GEM_CREATE, hcge_ioctl_gem_create,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HCGE_GEM_MMAP, hcge_ioctl_gem_mmap,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HCGE_ADD_JOB, hcge_ioctl_add_job,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HCGE_WAIT, hcge_ioctl_wait,
			  DRM_RENDER_ALLOW),
};

DEFINE_DRM_GEM_DMA_FOPS(hcge_gem_fops);

static struct drm_gem_object *hcge_gem_create_object(struct drm_device *dev,
						     size_t size)
{
	struct drm_gem_dma_object *obj;

	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return ERR_PTR(-ENOMEM);

	obj->map_noncoherent = true;
	return &obj->base;
}

static const struct drm_driver hcge_drm_driver = {
	.driver_features = DRIVER_RENDER | DRIVER_GEM,
	.fops = &hcge_gem_fops,
	.ioctls = hcge_ioctls,
	.num_ioctls = ARRAY_SIZE(hcge_ioctls),
	.prime_handle_to_fd = drm_gem_prime_handle_to_fd,
	.prime_fd_to_handle = drm_gem_prime_fd_to_handle,
	.gem_create_object = hcge_gem_create_object,
	.gem_prime_import_sg_table = drm_gem_dma_prime_import_sg_table,
	.dumb_create = drm_gem_dma_dumb_create,
	.name = HCGE_DRIVER_NAME,
	.desc = HCGE_DRIVER_DESC,
	.major = HCGE_DRIVER_MAJOR,
	.minor = HCGE_DRIVER_MINOR,
	.patchlevel = HCGE_DRIVER_PATCH,
};

static int hcge_probe(struct platform_device *pdev)
{
	struct hcge_priv *priv;
	int ret;

	priv = devm_drm_dev_alloc(&pdev->dev, &hcge_drm_driver,
				  struct hcge_priv, drm);
	if (IS_ERR(priv))
		return PTR_ERR(priv);

	priv->dev = &pdev->dev;
	platform_set_drvdata(pdev, priv);

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	priv->clk = devm_clk_get(&pdev->dev, NULL);
	if (IS_ERR(priv->clk))
		return PTR_ERR(priv->clk);

	priv->rst = devm_reset_control_get_exclusive(&pdev->dev, NULL);
	if (IS_ERR(priv->rst))
		return PTR_ERR(priv->rst);

	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0)
		return priv->irq;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	priv->header_vaddr = dma_alloc_coherent(&pdev->dev, PAGE_SIZE,
				&priv->header_dma_addr, GFP_KERNEL);
	if (!priv->header_vaddr)
		return -ENOMEM;
	priv->desc_vaddr = priv->header_vaddr + 512;
	priv->desc_dma_addr = priv->header_dma_addr + 512 * sizeof(u32);

	mutex_init(&priv->hw_lock);
	spin_lock_init(&priv->queue_lock);
	spin_lock_init(&priv->jobs_idr_lock);
	INIT_LIST_HEAD(&priv->pending_jobs);
	init_waitqueue_head(&priv->done_wq);
	idr_init(&priv->jobs_idr);
	INIT_WORK(&priv->worker, hcge_job_worker);

	priv->job_wq = alloc_ordered_workqueue("hcge_wq", WQ_MEM_RECLAIM);
	if (!priv->job_wq) {
		ret = -ENOMEM;
		goto err_idr;
	}

	ret = hcge_hw_power_on(priv);
	if (ret)
		goto err_wq;

	ret = devm_request_irq(&pdev->dev, priv->irq, hcge_irq_handler,
			       0, dev_name(&pdev->dev), priv);
	if (ret)
		goto err_power;

	ret = drm_dev_register(&priv->drm, 0);
	if (ret)
		goto err_power;

	dev_info(&pdev->dev, "registered HCGE DRM render driver (ID=%08x)\n",
		 readl(priv->base + HCGE_REG_ID));
	return 0;

err_power:
	hcge_hw_power_off(priv);
err_wq:
	destroy_workqueue(priv->job_wq);
err_idr:
	idr_destroy(&priv->jobs_idr);
	dma_free_coherent(&pdev->dev, PAGE_SIZE, priv->header_vaddr,
			  priv->header_dma_addr);
	return ret;
}

static bool hcge_queue_idle(struct hcge_priv *priv)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&priv->queue_lock, flags);
	idle = !priv->active_job && list_empty(&priv->pending_jobs);
	spin_unlock_irqrestore(&priv->queue_lock, flags);
	return idle;
}

/* Only has work to do if the HW hung or the drain timed out */
static void hcge_drop_unfinished(struct hcge_priv *priv)
{
	struct hcge_job_entry *entry, *tmp;
	struct hcge_job *active, *done;
	unsigned long flags;
	LIST_HEAD(dead);

	spin_lock_irqsave(&priv->queue_lock, flags);
	list_splice_init(&priv->pending_jobs, &dead);
	active = priv->active_job;
	done = priv->completed_job;
	priv->active_job = NULL;
	priv->completed_job = NULL;
	spin_unlock_irqrestore(&priv->queue_lock, flags);

	if (active)
		active->done = true;
	if (done)
		done->done = true;
	list_for_each_entry(entry, &dead, node)
		entry->job->done = true;
	wake_up_all(&priv->done_wq);

	hcge_job_finish_cleanup(priv, active);
	hcge_job_finish_cleanup(priv, done);
	list_for_each_entry_safe(entry, tmp, &dead, node) {
		list_del(&entry->node);
		hcge_job_finish_cleanup(priv, entry->job);
		kfree(entry);
	}
}

static void hcge_remove(struct platform_device *pdev)
{
	struct hcge_priv *priv = platform_get_drvdata(pdev);

	drm_dev_unplug(&priv->drm);

	wait_event_timeout(priv->done_wq, hcge_queue_idle(priv),
			   msecs_to_jiffies(1000));
	//drm_dev_unregister(&priv->drm);
	devm_free_irq(&pdev->dev, priv->irq, priv);
	flush_workqueue(priv->job_wq);
	destroy_workqueue(priv->job_wq);
	hcge_drop_unfinished(priv);

	hcge_hw_power_off(priv);
	idr_destroy(&priv->jobs_idr);
	dma_free_coherent(&pdev->dev, PAGE_SIZE, priv->header_vaddr,
			  priv->header_dma_addr);
}

static const struct of_device_id hcge_of_match[] = {
	{ .compatible = "hichip,hc16xx-" HCGE_DRIVER_NAME },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, hcge_of_match);

static struct platform_driver hcge_platform_driver = {
	.probe = hcge_probe,
	.remove = hcge_remove,
	.driver = {
		.name = HCGE_DRIVER_NAME,
		.of_match_table = hcge_of_match,
	},
};

module_platform_driver(hcge_platform_driver);

MODULE_AUTHOR("HCGE DRM Render");
MODULE_DESCRIPTION("HCGE 2D Fixed-Pipeline DRM Render Driver");
MODULE_LICENSE("GPL");
