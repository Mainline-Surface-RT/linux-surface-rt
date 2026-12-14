// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2020 NVIDIA Corporation */

#include <linux/dma-fence-array.h>
#include <linux/dma-mapping.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <linux/file.h>
#include <linux/host1x.h>
#include <linux/iommu.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/nospec.h>
#include <linux/overflow.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/sync_file.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>

#include "drm.h"
#include "gem.h"
#include "submit.h"
#include "uapi.h"

#define SUBMIT_ERR(context, fmt, ...) \
	dev_err_ratelimited(context->client->base.dev, \
		"%s: job submission failed: " fmt "\n", \
		current->comm, ##__VA_ARGS__)

/* Cache only idle command buffers. Active jobs keep their own references. */
#define GATHER_CACHE_MAX_SIZE SZ_128K
#define GATHER_CACHE_MAX_BYTES SZ_512K
#define GATHER_CACHE_MAX_BUFFERS 8

struct tegra_drm_gather_pool {
	struct kref ref;
	struct device *dev;
	spinlock_t lock;
	struct list_head idle;
	size_t idle_bytes;
	unsigned int idle_count;
	bool closed;
};

struct gather_bo {
	struct host1x_bo base;

	struct kref ref;

	struct device *dev;
	u32 *gather_data;
	dma_addr_t gather_data_dma;
	struct page *pages;
	size_t gather_data_words;
	size_t allocation_size;
	struct tegra_drm_gather_pool *pool;
	struct list_head idle;
};

static struct host1x_bo *gather_bo_get(struct host1x_bo *host_bo)
{
	struct gather_bo *bo = container_of(host_bo, struct gather_bo, base);

	kref_get(&bo->ref);

	return host_bo;
}

static void gather_pool_release(struct kref *ref)
{
	struct tegra_drm_gather_pool *pool =
		container_of(ref, struct tegra_drm_gather_pool, ref);

	put_device(pool->dev);
	kfree(pool);
}

int tegra_drm_gather_pool_init(struct tegra_drm_context *context, struct device *dev)
{
	struct tegra_drm_gather_pool *pool;

	pool = kzalloc_obj(*pool);
	if (!pool)
		return -ENOMEM;

	kref_init(&pool->ref);
	pool->dev = get_device(dev);
	spin_lock_init(&pool->lock);
	INIT_LIST_HEAD(&pool->idle);
	context->gather_pool = pool;
	return 0;
}

static void gather_bo_destroy(struct gather_bo *bo)
{
	struct tegra_drm_gather_pool *pool = bo->pool;

	if (bo->pages)
		__free_pages(bo->pages, get_order(bo->allocation_size));
	else
		dma_free_attrs(bo->dev, bo->allocation_size, bo->gather_data,
			       bo->gather_data_dma, 0);
	kfree(bo);
	kref_put(&pool->ref, gather_pool_release);
}

void tegra_drm_gather_pool_destroy(struct tegra_drm_gather_pool *pool)
{
	struct gather_bo *bo, *tmp;
	unsigned long flags;
	LIST_HEAD(idle);

	if (!pool)
		return;

	/* In-flight BOs keep the pool and DMA device alive after channel close. */
	spin_lock_irqsave(&pool->lock, flags);
	pool->closed = true;
	list_splice_init(&pool->idle, &idle);
	pool->idle_bytes = 0;
	pool->idle_count = 0;
	spin_unlock_irqrestore(&pool->lock, flags);

	list_for_each_entry_safe(bo, tmp, &idle, idle) {
		list_del(&bo->idle);
		gather_bo_destroy(bo);
	}
	kref_put(&pool->ref, gather_pool_release);
}

static void gather_bo_release(struct kref *ref)
{
	struct gather_bo *bo = container_of(ref, struct gather_bo, ref);
	struct tegra_drm_gather_pool *pool = bo->pool;
	struct gather_bo *victim, *tmp;
	unsigned long flags;
	bool cached = false;
	LIST_HEAD(retired);

	/* This is the final Host1x reference, including all pinned mappings. */
	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->closed && bo->allocation_size <= GATHER_CACHE_MAX_SIZE) {
		/* Small idle buffers must not permanently exclude larger, reusable
		 * command streams. Retain the larger buffers since they can also
		 * service small submissions, and free evictions outside the lock.
		 */
		while (pool->idle_count >= GATHER_CACHE_MAX_BUFFERS ||
		       pool->idle_bytes + bo->allocation_size > GATHER_CACHE_MAX_BYTES) {
			struct gather_bo *smallest = NULL;

			list_for_each_entry(victim, &pool->idle, idle)
				if (!smallest || victim->allocation_size < smallest->allocation_size)
					smallest = victim;
			if (!smallest || smallest->allocation_size >= bo->allocation_size)
				break;
			list_move_tail(&smallest->idle, &retired);
			pool->idle_count--;
			pool->idle_bytes -= smallest->allocation_size;
		}
		if (pool->idle_count < GATHER_CACHE_MAX_BUFFERS &&
		    pool->idle_bytes + bo->allocation_size <= GATHER_CACHE_MAX_BYTES) {
			list_add(&bo->idle, &pool->idle);
			pool->idle_count++;
			pool->idle_bytes += bo->allocation_size;
			cached = true;
		}
	}
	spin_unlock_irqrestore(&pool->lock, flags);

	list_for_each_entry_safe(victim, tmp, &retired, idle) {
		list_del(&victim->idle);
		gather_bo_destroy(victim);
	}
	if (!cached)
		gather_bo_destroy(bo);
}

static struct gather_bo *gather_bo_reuse(struct tegra_drm_gather_pool *pool,
				       size_t size)
{
	struct gather_bo *bo, *best = NULL;
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	list_for_each_entry(bo, &pool->idle, idle) {
		if (bo->allocation_size >= size &&
		    (!best || bo->allocation_size < best->allocation_size))
			best = bo;
	}
	if (best) {
		list_del_init(&best->idle);
		pool->idle_count--;
		pool->idle_bytes -= best->allocation_size;
		kref_init(&best->ref);
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	return best;
}

static void gather_bo_put(struct host1x_bo *host_bo)
{
	struct gather_bo *bo = container_of(host_bo, struct gather_bo, base);

	kref_put(&bo->ref, gather_bo_release);
}

static struct host1x_bo_mapping *
gather_bo_pin(struct device *dev, struct host1x_bo *bo, enum dma_data_direction direction)
{
	struct gather_bo *gather = container_of(bo, struct gather_bo, base);
	struct host1x_bo_mapping *map;
	unsigned long attrs = 0;
	int err;

	map = kzalloc_obj(*map);
	if (!map)
		return ERR_PTR(-ENOMEM);

	kref_init(&map->ref);
	map->bo = bo;
	map->direction = direction;
	map->dev = dev;

	map->sgt = kzalloc_obj(*map->sgt);
	if (!map->sgt) {
		err = -ENOMEM;
		goto free;
	}

	if (gather->pages) {
		err = sg_alloc_table(map->sgt, 1, GFP_KERNEL);
		if (!err)
			sg_set_page(map->sgt->sgl, gather->pages,
				    gather->allocation_size, 0);
	} else {
		err = dma_get_sgtable(gather->dev, map->sgt, gather->gather_data,
				      gather->gather_data_dma, gather->allocation_size);
		/* Keep the existing coherent allocation's CPU alias untouched. */
		attrs = DMA_ATTR_SKIP_CPU_SYNC;
	}
	if (err)
		goto free_sgt;

	/* Flush the commands written and validated by the CPU for cached pages. */
	err = dma_map_sgtable(dev, map->sgt, direction, attrs);
	if (err)
		goto free_sgt;

	map->phys = sg_dma_address(map->sgt->sgl);
	map->size = gather->allocation_size;
	map->chunks = err;

	return map;

free_sgt:
	sg_free_table(map->sgt);
	kfree(map->sgt);
free:
	kfree(map);
	return ERR_PTR(err);
}

static void gather_bo_unpin(struct host1x_bo_mapping *map)
{
	struct gather_bo *gather;

	if (!map)
		return;

	gather = container_of(map->bo, struct gather_bo, base);
	dma_unmap_sgtable(map->dev, map->sgt, map->direction,
			  gather->pages ? 0 : DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(map->sgt);
	kfree(map->sgt);

	kfree(map);
}

static void *gather_bo_mmap(struct host1x_bo *host_bo)
{
	struct gather_bo *bo = container_of(host_bo, struct gather_bo, base);

	return bo->gather_data;
}

static void gather_bo_munmap(struct host1x_bo *host_bo, void *addr)
{
}

static const struct host1x_bo_ops gather_bo_ops = {
	.get = gather_bo_get,
	.put = gather_bo_put,
	.pin = gather_bo_pin,
	.unpin = gather_bo_unpin,
	.mmap = gather_bo_mmap,
	.munmap = gather_bo_munmap,
};

static struct tegra_drm_mapping *
tegra_drm_mapping_get(struct tegra_drm_context *context, u32 id)
{
	struct tegra_drm_mapping *mapping;

	xa_lock(&context->mappings);

	mapping = xa_load(&context->mappings, id);
	if (mapping)
		kref_get(&mapping->ref);

	xa_unlock(&context->mappings);

	return mapping;
}

static void *alloc_copy_user_array(void __user *from, size_t count, size_t size)
{
	size_t copy_len;
	void *data;

	if (check_mul_overflow(count, size, &copy_len))
		return ERR_PTR(-EINVAL);

	if (copy_len > 0x4000)
		return ERR_PTR(-E2BIG);

	data = vmemdup_user(from, copy_len);
	if (IS_ERR(data))
		return ERR_CAST(data);

	return data;
}

static int submit_copy_gather_data(struct gather_bo **pbo, struct device *dev,
				   struct tegra_drm_context *context,
				   struct drm_tegra_channel_submit *args)
{
	struct gather_bo *bo;
	size_t copy_len;

	if (args->gather_data_words == 0) {
		SUBMIT_ERR(context, "gather_data_words cannot be zero");
		return -EINVAL;
	}

	if (check_mul_overflow((size_t)args->gather_data_words, (size_t)4, &copy_len)) {
		SUBMIT_ERR(context, "gather_data_words is too large");
		return -EINVAL;
	}

	bo = gather_bo_reuse(context->gather_pool, copy_len);
	if (!bo) {
		size_t allocation_size = copy_len;

		if (copy_len <= GATHER_CACHE_MAX_SIZE)
			allocation_size = roundup_pow_of_two(max_t(size_t, copy_len, PAGE_SIZE));

		bo = kzalloc_obj(*bo);
		if (!bo) {
			SUBMIT_ERR(context, "failed to allocate memory for bo info");
			return -ENOMEM;
		}

		host1x_bo_init(&bo->base, &gather_bo_ops);
		kref_init(&bo->ref);
		INIT_LIST_HEAD(&bo->idle);
		bo->dev = dev;
		bo->allocation_size = allocation_size;
		bo->pool = context->gather_pool;
		kref_get(&bo->pool->ref);

		/* Small command buffers fit in lowmem on Surface RT. Try the
		 * page allocator without reclaim before entering synchronous CMA.
		 * The Host1x mapping will handle the CPU cache for these pages.
		 */
		if (allocation_size <= SZ_16K &&
		    of_machine_is_compatible("microsoft,surface-rt"))
			bo->pages = alloc_pages(GFP_NOWAIT | __GFP_NOWARN,
						get_order(allocation_size));

		if (bo->pages)
			bo->gather_data = page_address(bo->pages);
		else
			bo->gather_data = dma_alloc_attrs(dev, allocation_size,
							  &bo->gather_data_dma,
							  GFP_KERNEL | __GFP_NOWARN, 0);
		if (!bo->gather_data) {
			SUBMIT_ERR(context, "failed to allocate memory for gather data");
			kref_put(&bo->pool->ref, gather_pool_release);
			kfree(bo);
			return -ENOMEM;
		}
	}

	/* Preserve zeroed padding and never expose data left by a previous job. */
	memset(bo->gather_data, 0, bo->allocation_size);
	if (copy_from_user(bo->gather_data, u64_to_user_ptr(args->gather_data_ptr), copy_len)) {
		SUBMIT_ERR(context, "failed to copy gather data from userspace");
		gather_bo_put(&bo->base);
		return -EFAULT;
	}

	bo->gather_data_words = args->gather_data_words;

	*pbo = bo;

	return 0;
}

static int submit_write_reloc(struct tegra_drm_context *context, struct gather_bo *bo,
			      struct drm_tegra_submit_buf *buf, struct tegra_drm_mapping *mapping)
{
	dma_addr_t iova;
	u64 address;
	size_t size = host1x_to_tegra_bo(mapping->bo)->gem.size;
	u32 written_ptr;

	/* A valid mapping ID does not make an arbitrary offset valid. Keep the
	 * 64-bit UAPI offset intact until it has been checked, especially on
	 * ARM32 where assigning it to dma_addr_t could silently truncate it.
	 */
	if (buf->reloc.target_offset >= size ||
	    buf->reloc.shift >= sizeof(iova) * 8) {
		SUBMIT_ERR(context, "invalid relocation target offset %llu (size %zu), shift %u",
			   (unsigned long long)buf->reloc.target_offset, size,
			   buf->reloc.shift);
		return -EINVAL;
	}

	if (check_add_overflow((u64)mapping->iova, buf->reloc.target_offset, &address) ||
	    address > (dma_addr_t)~0) {
		SUBMIT_ERR(context, "relocation address overflow");
		return -EINVAL;
	}
	iova = address;

#ifdef CONFIG_ARCH_DMA_ADDR_T_64BIT
	if (buf->flags & DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT)
		iova |= BIT_ULL(39);
#endif

	address = (u64)iova >> buf->reloc.shift;
	if (address > U32_MAX) {
		SUBMIT_ERR(context, "relocation address does not fit gather word");
		return -EINVAL;
	}
	written_ptr = address;

	if (buf->reloc.gather_offset_words >= bo->gather_data_words) {
		SUBMIT_ERR(context,
			   "relocation has too large gather offset (%u vs gather length %zu)",
			   buf->reloc.gather_offset_words, bo->gather_data_words);
		return -EINVAL;
	}

	buf->reloc.gather_offset_words = array_index_nospec(buf->reloc.gather_offset_words,
							    bo->gather_data_words);

	bo->gather_data[buf->reloc.gather_offset_words] = written_ptr;

	return 0;
}

static int submit_process_bufs(struct tegra_drm_context *context, struct gather_bo *bo,
			       struct drm_tegra_channel_submit *args,
			       struct tegra_drm_submit_data *job_data)
{
	struct tegra_drm_used_mapping *mappings;
	struct drm_tegra_submit_buf *bufs;
	int err;
	u32 i;

	bufs = alloc_copy_user_array(u64_to_user_ptr(args->bufs_ptr), args->num_bufs,
				     sizeof(*bufs));
	if (IS_ERR(bufs)) {
		SUBMIT_ERR(context, "failed to copy bufs array from userspace");
		return PTR_ERR(bufs);
	}

	mappings = kzalloc_objs(*mappings, args->num_bufs);
	if (!mappings) {
		SUBMIT_ERR(context, "failed to allocate memory for mapping info");
		err = -ENOMEM;
		goto done;
	}

	for (i = 0; i < args->num_bufs; i++) {
		struct drm_tegra_submit_buf *buf = &bufs[i];
		struct tegra_drm_mapping *mapping;

		if (buf->flags & ~DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT) {
			SUBMIT_ERR(context, "invalid flag specified for buffer");
			err = -EINVAL;
			goto drop_refs;
		}

		mapping = tegra_drm_mapping_get(context, buf->mapping);
		if (!mapping) {
			SUBMIT_ERR(context, "invalid mapping ID '%u' for buffer", buf->mapping);
			err = -EINVAL;
			goto drop_refs;
		}

		err = submit_write_reloc(context, bo, buf, mapping);
		if (err) {
			tegra_drm_mapping_put(mapping);
			goto drop_refs;
		}

		mappings[i].mapping = mapping;
		mappings[i].flags = buf->flags;
	}

	job_data->used_mappings = mappings;
	job_data->num_used_mappings = i;

	err = 0;

	goto done;

drop_refs:
	while (i--)
		tegra_drm_mapping_put(mappings[i].mapping);

	kfree(mappings);
	job_data->used_mappings = NULL;

done:
	kvfree(bufs);

	return err;
}

static int submit_get_syncpt(struct tegra_drm_context *context, struct host1x_job *job,
			     struct xarray *syncpoints, struct drm_tegra_channel_submit *args)
{
	struct host1x_syncpt *sp;

	if (args->syncpt.flags) {
		SUBMIT_ERR(context, "invalid flag specified for syncpt");
		return -EINVAL;
	}

	/* Syncpt ref will be dropped on job release */
	sp = xa_load(syncpoints, args->syncpt.id);
	if (!sp) {
		SUBMIT_ERR(context, "syncpoint specified in syncpt was not allocated");
		return -EINVAL;
	}

	job->syncpt = host1x_syncpt_get(sp);
	job->syncpt_incrs = args->syncpt.increments;

	return 0;
}

static int submit_job_add_gather(struct host1x_job *job, struct tegra_drm_context *context,
				 struct drm_tegra_submit_cmd_gather_uptr *cmd,
				 struct gather_bo *bo, u32 *offset,
				 struct tegra_drm_submit_data *job_data,
				 u32 *class)
{
	u32 next_offset;

	if (cmd->reserved[0] || cmd->reserved[1] || cmd->reserved[2]) {
		SUBMIT_ERR(context, "non-zero reserved field in GATHER_UPTR command");
		return -EINVAL;
	}

	/* Check for maximum gather size */
	if (cmd->words > 16383) {
		SUBMIT_ERR(context, "too many words in GATHER_UPTR command");
		return -EINVAL;
	}

	if (check_add_overflow(*offset, cmd->words, &next_offset)) {
		SUBMIT_ERR(context, "too many total words in job");
		return -EINVAL;
	}

	if (next_offset > bo->gather_data_words) {
		SUBMIT_ERR(context, "GATHER_UPTR command overflows gather data");
		return -EINVAL;
	}

	if (tegra_drm_fw_validate(context->client, bo->gather_data, *offset,
				  cmd->words, job_data, class)) {
		SUBMIT_ERR(context, "job was rejected by firewall");
		return -EINVAL;
	}

	host1x_job_add_gather(job, &bo->base, cmd->words, *offset * 4);

	*offset = next_offset;

	return 0;
}

static struct host1x_job *
submit_create_job(struct tegra_drm_context *context, struct gather_bo *bo,
		  struct drm_tegra_channel_submit *args, struct tegra_drm_submit_data *job_data,
		  struct xarray *syncpoints)
{
	struct drm_tegra_submit_cmd *cmds;
	u32 i, gather_offset = 0, class;
	struct host1x_job *job;
	int err;

	/* Set initial class for firewall. */
	class = context->client->base.class;

	cmds = alloc_copy_user_array(u64_to_user_ptr(args->cmds_ptr), args->num_cmds,
				     sizeof(*cmds));
	if (IS_ERR(cmds)) {
		SUBMIT_ERR(context, "failed to copy cmds array from userspace");
		return ERR_CAST(cmds);
	}

	job = host1x_job_alloc(context->channel, args->num_cmds, 0, true);
	if (!job) {
		SUBMIT_ERR(context, "failed to allocate memory for job");
		job = ERR_PTR(-ENOMEM);
		goto done;
	}

	err = submit_get_syncpt(context, job, syncpoints, args);
	if (err < 0)
		goto free_job;

	job->client = &context->client->base;
	job->class = context->client->base.class;
	job->serialize = true;

	for (i = 0; i < args->num_cmds; i++) {
		struct drm_tegra_submit_cmd *cmd = &cmds[i];

		if (cmd->flags) {
			SUBMIT_ERR(context, "unknown flags given for cmd");
			err = -EINVAL;
			goto free_job;
		}

		if (cmd->type == DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR) {
			err = submit_job_add_gather(job, context, &cmd->gather_uptr, bo,
						    &gather_offset, job_data, &class);
			if (err)
				goto free_job;
		} else if (cmd->type == DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT) {
			if (cmd->wait_syncpt.reserved[0] || cmd->wait_syncpt.reserved[1]) {
				SUBMIT_ERR(context, "non-zero reserved value");
				err = -EINVAL;
				goto free_job;
			}

			host1x_job_add_wait(job, cmd->wait_syncpt.id, cmd->wait_syncpt.value,
					    false, class);
		} else if (cmd->type == DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT_RELATIVE) {
			if (cmd->wait_syncpt.reserved[0] || cmd->wait_syncpt.reserved[1]) {
				SUBMIT_ERR(context, "non-zero reserved value");
				err = -EINVAL;
				goto free_job;
			}

			if (cmd->wait_syncpt.id != args->syncpt.id) {
				SUBMIT_ERR(context, "syncpoint ID in CMD_WAIT_SYNCPT_RELATIVE is not used by the job");
				err = -EINVAL;
				goto free_job;
			}

			host1x_job_add_wait(job, cmd->wait_syncpt.id, cmd->wait_syncpt.value,
					    true, class);
		} else {
			SUBMIT_ERR(context, "unknown cmd type");
			err = -EINVAL;
			goto free_job;
		}
	}

	if (gather_offset == 0) {
		SUBMIT_ERR(context, "job must have at least one gather");
		err = -EINVAL;
		goto free_job;
	}

	goto done;

free_job:
	host1x_job_put(job);
	job = ERR_PTR(err);

done:
	kvfree(cmds);

	return job;
}

static void release_job(struct host1x_job *job)
{
	struct tegra_drm_client *client = container_of(job->client, struct tegra_drm_client, base);
	struct tegra_drm_submit_data *job_data = job->user_data;
	u32 i;

	if (job->memory_context)
		host1x_memory_context_put(job->memory_context);

	for (i = 0; i < job_data->num_used_mappings; i++)
		tegra_drm_mapping_put(job_data->used_mappings[i].mapping);

	kfree(job_data->used_mappings);
	kfree(job_data);

	pm_runtime_mark_last_busy(client->base.dev);
	pm_runtime_put_autosuspend(client->base.dev);
}

int tegra_drm_ioctl_channel_submit(struct drm_device *drm, void *data,
				   struct drm_file *file)
{
	struct tegra_drm_file *fpriv = file->driver_priv;
	struct drm_tegra_channel_submit *args = data;
	struct tegra_drm_submit_data *job_data;
	struct drm_syncobj *syncobj = NULL;
	struct tegra_drm_context *context;
	struct host1x_job *job;
	struct gather_bo *bo;
	u32 i;
	int err;

	mutex_lock(&fpriv->lock);

	context = xa_load(&fpriv->contexts, args->context);
	if (!context) {
		mutex_unlock(&fpriv->lock);
		pr_err_ratelimited("%s: %s: invalid channel context '%#x'", __func__,
				   current->comm, args->context);
		return -EINVAL;
	}

	if (args->syncobj_in) {
		struct dma_fence *fence;

		err = drm_syncobj_find_fence(file, args->syncobj_in, 0, 0, &fence);
		if (err) {
			SUBMIT_ERR(context, "invalid syncobj_in '%#x'", args->syncobj_in);
			goto unlock;
		}

		err = dma_fence_wait_timeout(fence, true, msecs_to_jiffies(10000));
		dma_fence_put(fence);
		if (err <= 0) {
			if (!err)
				err = -ETIMEDOUT;
			SUBMIT_ERR(context, "wait for syncobj_in failed: %d", err);
			goto unlock;
		}
		err = 0;
	}

	if (args->syncobj_out) {
		syncobj = drm_syncobj_find(file, args->syncobj_out);
		if (!syncobj) {
			SUBMIT_ERR(context, "invalid syncobj_out '%#x'", args->syncobj_out);
			err = -ENOENT;
			goto unlock;
		}
	}

	/* Allocate gather BO and copy gather words in. */
	err = submit_copy_gather_data(&bo, drm->dev, context, args);
	if (err)
		goto unlock;

	job_data = kzalloc_obj(*job_data);
	if (!job_data) {
		SUBMIT_ERR(context, "failed to allocate memory for job data");
		err = -ENOMEM;
		goto put_bo;
	}

	/* Get data buffer mappings and do relocation patching. */
	err = submit_process_bufs(context, bo, args, job_data);
	if (err)
		goto free_job_data;

	/* Allocate host1x_job and add gathers and waits to it. */
	job = submit_create_job(context, bo, args, job_data, &fpriv->syncpoints);
	if (IS_ERR(job)) {
		err = PTR_ERR(job);
		goto free_job_data;
	}

	/* Map gather data for Host1x. */
	err = host1x_job_pin(job, context->client->base.dev);
	if (err) {
		SUBMIT_ERR(context, "failed to pin job: %d", err);
		goto put_job;
	}

	if (context->client->ops->get_streamid_offset) {
		err = context->client->ops->get_streamid_offset(
			context->client, &job->engine_streamid_offset);
		if (err) {
			SUBMIT_ERR(context, "failed to get streamid offset: %d", err);
			goto unpin_job;
		}
	}

	if (context->memory_context && context->client->ops->can_use_memory_ctx) {
		bool supported;

		err = context->client->ops->can_use_memory_ctx(context->client, &supported);
		if (err) {
			SUBMIT_ERR(context, "failed to detect if engine can use memory context: %d", err);
			goto unpin_job;
		}

		if (supported) {
			job->memory_context = context->memory_context;
			host1x_memory_context_get(job->memory_context);
		}
	} else if (context->client->ops->get_streamid_offset) {
		/*
		 * Job submission will need to temporarily change stream ID,
		 * so need to tell it what to change it back to.
		 */
		if (!tegra_dev_iommu_get_stream_id(context->client->base.dev,
						   &job->engine_fallback_streamid))
			job->engine_fallback_streamid = TEGRA_STREAM_ID_BYPASS;
	}

	/* Boot engine. */
	err = pm_runtime_resume_and_get(context->client->base.dev);
	if (err < 0) {
		SUBMIT_ERR(context, "could not power up engine: %d", err);
		goto put_memory_context;
	}

	job->user_data = job_data;
	job->release = release_job;
	job->timeout = 10000;

	/*
	 * job_data is now part of job reference counting, so don't release
	 * it from here.
	 */
	job_data = NULL;

	/* Submit job to hardware. */
	err = host1x_job_submit(job);
	if (err) {
		SUBMIT_ERR(context, "host1x job submission failed: %d", err);
		goto unpin_job;
	}

	/* Return postfences to userspace and add fences to DMA reservations. */
	args->syncpt.value = job->syncpt_end;

	if (syncobj) {
		/* The channel already created and armed this completion fence.
		 * Reuse it instead of allocating another fence after submission.
		 * replace_fence() takes its own reference; the job keeps its own.
		 */
		if (!job->fence) {
			err = -ENOMEM;
			SUBMIT_ERR(context, "job has no completion fence");
			goto put_job;
		}

		drm_syncobj_replace_fence(syncobj, job->fence);
	}

	goto put_job;

put_memory_context:
	if (job->memory_context)
		host1x_memory_context_put(job->memory_context);
unpin_job:
	host1x_job_unpin(job);
put_job:
	host1x_job_put(job);
free_job_data:
	if (job_data && job_data->used_mappings) {
		for (i = 0; i < job_data->num_used_mappings; i++)
			tegra_drm_mapping_put(job_data->used_mappings[i].mapping);

		kfree(job_data->used_mappings);
	}

	kfree(job_data);
put_bo:
	gather_bo_put(&bo->base);
unlock:
	if (syncobj)
		drm_syncobj_put(syncobj);

	mutex_unlock(&fpriv->lock);
	return err;
}
