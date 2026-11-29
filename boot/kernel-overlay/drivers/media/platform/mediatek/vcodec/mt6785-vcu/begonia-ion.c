// SPDX-License-Identifier: GPL-2.0-only

#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/file.h>
#include <linux/highmem.h>
#include <linux/idr.h>
#include <linux/iommu-dma.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "begonia-h264.h"

/* Legacy AArch32 ION ABI used by the stock Android libion and libion_mtk. */
struct ion_allocation32 {
	__u32 len;
	__u32 align;
	__u32 heap_mask;
	__u32 flags;
	__s32 handle;
};

struct ion_fd_data {
	__s32 handle;
	__s32 fd;
};

struct ion_custom32 {
	__u32 cmd;
	__u32 arg;
};

struct ion_client_name32 {
	__u32 cmd;
	char name[48];
};

struct ion_cache_sync32 {
	__u32 cmd;
	__u32 pad;
	__s32 handle;
	__u32 va;
	__u32 size;
	__u32 type;
};

struct ion_get_iova32 {
	__u32 cmd;
	__u32 pad;
	__s32 handle;
	__s32 module_id;
	__u32 security;
	__u32 coherent;
	__u32 reserve_start;
	__u32 reserve_end;
	__aligned_u64 iova;
	__u32 len;
};

static_assert(sizeof(struct ion_allocation32) == 20);
static_assert(sizeof(struct ion_custom32) == 8);
static_assert(offsetof(struct ion_get_iova32, iova) == 32);
static_assert(offsetof(struct ion_get_iova32, len) == 40);

#define ION_ALLOC	_IOWR('I', 0, struct ion_allocation32)
#define ION_FREE	_IOWR('I', 1, __s32)
#define ION_MAP		_IOWR('I', 2, struct ion_fd_data)
#define ION_SHARE	_IOWR('I', 4, struct ion_fd_data)
#define ION_IMPORT	_IOWR('I', 5, struct ion_fd_data)
#define ION_CUSTOM	_IOWR('I', 6, struct ion_custom32)

#define ION_SYSTEM		0
#define ION_MULTIMEDIA		1
#define ION_CACHE_SYNC		0
#define ION_SET_CLIENT_NAME	4
#define ION_GET_IOVA		8
#define ION_CACHE_CLEAN		0
#define ION_CACHE_INVALIDATE	1
#define ION_CACHE_FLUSH		2
#define ION_CACHE_CLEAN_PA	3
#define ION_CACHE_FLUSH_PA	5
#define ION_MM_HEAP		BIT(10)
#define ION_CAMERA_HEAP		BIT(12)
#define ION_CACHED		BIT(0)
#define ION_CACHED_NEEDS_SYNC	BIT(1)
/* Xiaomi numbers the first port of LARB2 after 9 + 14 display ports. */
#define ION_PORT_VDEC_MC	23

struct begonia_ion {
	struct miscdevice misc;
	struct device *vdec;
	atomic_t live_buffers;
	atomic64_t live_bytes;
	atomic64_t allocations;
	atomic64_t iova_queries;
};

struct ion_client {
	struct begonia_ion *ion;
	struct idr handles;
	struct mutex lock;
};

struct ion_handle {
	struct dma_buf *dmabuf;
	refcount_t refs;
};

struct ion_buffer {
	struct begonia_ion *ion;
	struct sg_table *sgt;
	size_t size;
	bool cached;
};

static int ion_buffer_attach(struct dma_buf *dmabuf,
			     struct dma_buf_attachment *attachment)
{
	struct ion_buffer *buffer = dmabuf->priv;

	/* The allocation carries a pinned mapping for the VDEC only. */
	return attachment->dev == buffer->ion->vdec ? 0 : -EOPNOTSUPP;
}

static struct sg_table *ion_buffer_map(struct dma_buf_attachment *attachment,
				      enum dma_data_direction dir)
{
	struct ion_buffer *buffer = attachment->dmabuf->priv;
	struct sg_table *sgt;
	struct scatterlist *src, *dst;
	unsigned int i;
	int ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	ret = sg_alloc_table(sgt, buffer->sgt->orig_nents, GFP_KERNEL);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}

	dst = sgt->sgl;
	for_each_sgtable_sg(buffer->sgt, src, i) {
		sg_set_page(dst, sg_page(src), src->length, src->offset);
		dst = sg_next(dst);
	}
	sg_dma_address(sgt->sgl) = sg_dma_address(buffer->sgt->sgl);
	sg_dma_len(sgt->sgl) = buffer->size;
	sgt->nents = 1;
	return sgt;
}

static void ion_buffer_unmap(struct dma_buf_attachment *attachment,
			     struct sg_table *sgt, enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
}

static int ion_buffer_begin_cpu_access(struct dma_buf *dmabuf,
				       enum dma_data_direction dir)
{
	struct ion_buffer *buffer = dmabuf->priv;

	dma_sync_sgtable_for_cpu(buffer->ion->vdec, buffer->sgt, DMA_BIDIRECTIONAL);
	return 0;
}

static int ion_buffer_end_cpu_access(struct dma_buf *dmabuf,
				     enum dma_data_direction dir)
{
	struct ion_buffer *buffer = dmabuf->priv;

	dma_wmb();
	dma_sync_sgtable_for_device(buffer->ion->vdec, buffer->sgt, DMA_BIDIRECTIONAL);
	return 0;
}

static int ion_buffer_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct ion_buffer *buffer = dmabuf->priv;

	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;

	vm_flags_clear(vma, VM_MAYEXEC);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	if (!buffer->cached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	return dma_mmap_noncontiguous(buffer->ion->vdec, vma,
				      buffer->size, buffer->sgt);
}

static void ion_buffer_free(struct ion_buffer *buffer)
{
	dma_free_noncontiguous(buffer->ion->vdec, buffer->size,
			       buffer->sgt, DMA_BIDIRECTIONAL);
	kfree(buffer);
}

static void ion_buffer_release(struct dma_buf *dmabuf)
{
	struct ion_buffer *buffer = dmabuf->priv;
	struct begonia_ion *ion = buffer->ion;
	size_t size = buffer->size;

	ion_buffer_free(buffer);
	atomic64_sub(size, &ion->live_bytes);
	atomic_dec(&ion->live_buffers);
}

static const struct dma_buf_ops ion_buffer_ops = {
	.attach = ion_buffer_attach,
	.map_dma_buf = ion_buffer_map,
	.unmap_dma_buf = ion_buffer_unmap,
	.begin_cpu_access = ion_buffer_begin_cpu_access,
	.end_cpu_access = ion_buffer_end_cpu_access,
	.mmap = ion_buffer_mmap,
	.release = ion_buffer_release,
};

static struct dma_buf *ion_alloc_buffer(struct begonia_ion *ion, size_t size,
					bool cached)
{
	DEFINE_DMA_BUF_EXPORT_INFO(export);
	struct ion_buffer *buffer;
	struct dma_buf *dmabuf;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	buffer->ion = ion;
	buffer->size = size;
	buffer->cached = cached;
	buffer->sgt = dma_alloc_noncontiguous(ion->vdec, size, DMA_BIDIRECTIONAL,
					      GFP_KERNEL | __GFP_ZERO, 0);
	if (!buffer->sgt) {
		kfree(buffer);
		return ERR_PTR(-ENOMEM);
	}

	export.exp_name = "begonia-ion";
	export.ops = &ion_buffer_ops;
	export.size = size;
	export.flags = O_RDWR;
	export.priv = buffer;
	dmabuf = dma_buf_export(&export);
	if (IS_ERR(dmabuf)) {
		ion_buffer_free(buffer);
		return dmabuf;
	}

	atomic_inc(&ion->live_buffers);
	atomic64_add(size, &ion->live_bytes);
	return dmabuf;
}

int begonia_h264_alloc(struct device *dev, size_t size, struct begonia_h264_buffer *out)
{
	struct begonia_ion *ion = dev_get_drvdata(dev);
	struct ion_buffer *buffer;
	struct dma_buf *dmabuf;

	if (!ion || !size || size > round_down(U32_MAX, PAGE_SIZE))
		return -EINVAL;
	dmabuf = ion_alloc_buffer(ion, PAGE_ALIGN(size), true);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);
	buffer = dmabuf->priv;
	out->dmabuf = dmabuf;
	out->iova = sg_dma_address(buffer->sgt->sgl);
	return 0;
}
EXPORT_SYMBOL_GPL(begonia_h264_alloc);

int begonia_h264_write(const struct begonia_h264_buffer *input, const void *src, size_t bytes)
{
	struct ion_buffer *buffer = input->dmabuf->priv;
	struct device *dev = buffer->ion->vdec;
	void *va;

	if (bytes > buffer->size)
		return -EINVAL;
	va = dma_vmap_noncontiguous(dev, buffer->size, buffer->sgt);
	if (!va)
		return -ENOMEM;
	memcpy(va, src, bytes);
	flush_kernel_vmap_range(va, bytes);
	ion_buffer_end_cpu_access(input->dmabuf, DMA_BIDIRECTIONAL);
	dma_vunmap_noncontiguous(dev, va);
	return 0;
}
EXPORT_SYMBOL_GPL(begonia_h264_write);

static void begonia_untile_plane(void *dst, const u8 *src, unsigned int stride,
				unsigned int height, unsigned int tile_height)
{
	unsigned int row, col, y;

	for (row = 0; row < height; row += tile_height) {
		for (col = 0; col < stride; col += 16) {
			for (y = 0; y < min(tile_height, height - row); y++)
				memcpy(dst + (row + y) * stride + col, src + y * 16, 16);
			src += tile_height * 16;
		}
	}
}

int begonia_h264_read(const struct begonia_h264_buffer *capture,
		     const struct begonia_h264_picture *picture, void *y, void *c, bool tiled)
{
	struct ion_buffer *buffer = capture->dmabuf->priv;
	struct device *dev = buffer->ion->vdec;
	size_t y_size = picture->planes[0];
	size_t c_size = picture->planes[1];
	void *va;

	if (y_size > buffer->size || c_size > buffer->size - y_size)
		return -EINVAL;
	ion_buffer_begin_cpu_access(capture->dmabuf, DMA_BIDIRECTIONAL);
	va = dma_vmap_noncontiguous(dev, buffer->size, buffer->sgt);
	if (!va)
		return -ENOMEM;
	if (tiled) {
		memcpy(y, va, y_size);
		memcpy(c, va + y_size, c_size);
	} else {
		begonia_untile_plane(y, va, picture->stride, picture->height, 32);
		begonia_untile_plane(c, va + y_size, picture->stride, picture->height / 2, 16);
	}
	dma_vunmap_noncontiguous(dev, va);
	return 0;
}
EXPORT_SYMBOL_GPL(begonia_h264_read);

static void ion_handle_destroy(struct ion_handle *handle)
{
	dma_buf_put(handle->dmabuf);
	kfree(handle);
}

static int ion_handle_add(struct ion_client *client, struct dma_buf *dmabuf)
{
	struct ion_handle *handle;
	int id;

	idr_for_each_entry(&client->handles, handle, id) {
		if (handle->dmabuf == dmabuf) {
			refcount_inc(&handle->refs);
			return id;
		}
	}

	handle = kmalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dmabuf = dmabuf;
	refcount_set(&handle->refs, 1);
	id = idr_alloc(&client->handles, handle, 1, 0, GFP_KERNEL);
	if (id < 0) {
		kfree(handle);
		return id;
	}

	get_dma_buf(dmabuf);
	return id;
}

static int ion_handle_drop(struct ion_client *client, int id)
{
	struct ion_handle *handle = idr_find(&client->handles, id);

	if (!handle)
		return -EINVAL;
	if (refcount_dec_and_test(&handle->refs)) {
		idr_remove(&client->handles, id);
		ion_handle_destroy(handle);
	}
	return 0;
}

static struct dma_buf *ion_handle_buffer(struct ion_client *client, int id)
{
	struct ion_handle *handle = idr_find(&client->handles, id);

	return handle ? handle->dmabuf : NULL;
}

static int ion_alloc(struct ion_client *client, void __user *arg)
{
	struct ion_allocation32 data;
	struct dma_buf *dmabuf;
	int ret;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > round_down(U32_MAX, PAGE_SIZE) ||
	    data.align > PAGE_SIZE)
		return -EINVAL;
	if (!(data.heap_mask & (ION_MM_HEAP | ION_CAMERA_HEAP)) ||
	    (data.flags & ~(ION_CACHED | ION_CACHED_NEEDS_SYNC)))
		return -EOPNOTSUPP;

	dmabuf = ion_alloc_buffer(client->ion, PAGE_ALIGN(data.len),
				 data.flags & ION_CACHED);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = ion_handle_add(client, dmabuf);
	dma_buf_put(dmabuf);
	if (ret < 0)
		return ret;

	data.handle = ret;
	if (copy_to_user(arg, &data, sizeof(data))) {
		ion_handle_drop(client, data.handle);
		return -EFAULT;
	}
	atomic64_inc(&client->ion->allocations);
	return 0;
}

static int ion_free(struct ion_client *client, void __user *arg)
{
	__s32 handle;

	if (get_user(handle, (__s32 __user *)arg))
		return -EFAULT;
	return ion_handle_drop(client, handle);
}

static int ion_share(struct ion_client *client, void __user *arg)
{
	struct ion_fd_data data;
	struct dma_buf *dmabuf;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	dmabuf = ion_handle_buffer(client, data.handle);
	if (!dmabuf)
		return -EINVAL;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	data.fd = fd;
	if (copy_to_user(arg, &data, sizeof(data))) {
		put_unused_fd(fd);
		return -EFAULT;
	}
	get_dma_buf(dmabuf);
	fd_install(fd, dmabuf->file);
	return 0;
}

static int ion_import(struct ion_client *client, void __user *arg)
{
	struct ion_fd_data __user *data = arg;
	struct dma_buf *dmabuf;
	int fd, id;

	if (get_user(fd, &data->fd))
		return -EFAULT;
	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	/* vpud imports the input and output buffers already mapped by VDEC. */
	if (dmabuf->ops == &ion_buffer_ops &&
	    ((struct ion_buffer *)dmabuf->priv)->ion == client->ion)
		id = ion_handle_add(client, dmabuf);
	else
		id = -EOPNOTSUPP;
	dma_buf_put(dmabuf);
	if (id < 0)
		return id;
	if (put_user(id, &data->handle)) {
		ion_handle_drop(client, id);
		return -EFAULT;
	}
	return 0;
}

static int ion_get_iova(struct ion_client *client, void __user *arg)
{
	struct ion_get_iova32 __user *out = arg;
	struct ion_get_iova32 data;
	struct dma_buf *dmabuf;
	struct ion_buffer *buffer;

	if (copy_from_user(&data, arg, offsetof(struct ion_get_iova32, iova)))
		return -EFAULT;
	if (data.module_id != ION_PORT_VDEC_MC || data.security || data.coherent ||
	    data.reserve_start || data.reserve_end)
		return -EOPNOTSUPP;

	dmabuf = ion_handle_buffer(client, data.handle);
	if (!dmabuf)
		return -EINVAL;
	buffer = dmabuf->priv;

	if (put_user(sg_dma_address(buffer->sgt->sgl), &out->iova) ||
	    put_user(buffer->size, &out->len))
		return -EFAULT;
	atomic64_inc(&client->ion->iova_queries);
	return 0;
}

static int ion_cache_sync(struct ion_client *client, void __user *arg)
{
	struct ion_cache_sync32 data;
	struct dma_buf *dmabuf;
	u32 type;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	dmabuf = ion_handle_buffer(client, data.handle);
	if (!dmabuf || data.size > dmabuf->size)
		return -EINVAL;
	if (data.type > ION_CACHE_FLUSH_PA)
		return -EOPNOTSUPP;

	/* Synchronize the backing pages without dereferencing the supplied VA. */
	type = data.type >= ION_CACHE_CLEAN_PA ?
		data.type - ION_CACHE_CLEAN_PA : data.type;
	if (type != ION_CACHE_INVALIDATE)
		ion_buffer_end_cpu_access(dmabuf, DMA_TO_DEVICE);
	if (type != ION_CACHE_CLEAN)
		ion_buffer_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
	return 0;
}

static int ion_custom(struct ion_client *client, void __user *arg)
{
	struct ion_client_name32 name;
	struct ion_custom32 data;
	void __user *payload;
	__u32 op;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	payload = compat_ptr(data.arg);
	if (get_user(op, (__u32 __user *)payload))
		return -EFAULT;

	if (data.cmd == ION_MULTIMEDIA && op == ION_GET_IOVA)
		return ion_get_iova(client, payload);
	if (data.cmd != ION_SYSTEM)
		return -EOPNOTSUPP;
	if (op == ION_CACHE_SYNC)
		return ion_cache_sync(client, payload);
	if (op != ION_SET_CLIENT_NAME)
		return -EOPNOTSUPP;
	if (copy_from_user(&name, payload, sizeof(name)))
		return -EFAULT;
	dev_dbg(client->ion->vdec, "ION client %.48s\n", name.name);
	return 0;
}

static long ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ion_client *client = file->private_data;
	void __user *data = (void __user *)arg;
	int ret;

	mutex_lock(&client->lock);
	switch (cmd) {
	case ION_ALLOC:
		ret = ion_alloc(client, data);
		break;
	case ION_FREE:
		ret = ion_free(client, data);
		break;
	case ION_MAP:
	case ION_SHARE:
		ret = ion_share(client, data);
		break;
	case ION_IMPORT:
		ret = ion_import(client, data);
		break;
	case ION_CUSTOM:
		ret = ion_custom(client, data);
		break;
	default:
		/* libion uses the unsupported HEAP_QUERY to detect legacy ION. */
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&client->lock);
	return ret;
}

static int ion_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct ion_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	client->ion = container_of(misc, struct begonia_ion, misc);
	idr_init(&client->handles);
	mutex_init(&client->lock);
	file->private_data = client;
	return nonseekable_open(inode, file);
}

static int ion_release(struct inode *inode, struct file *file)
{
	struct ion_client *client = file->private_data;
	struct ion_handle *handle;
	int id;

	idr_for_each_entry(&client->handles, handle, id)
		ion_handle_destroy(handle);
	idr_destroy(&client->handles);
	mutex_destroy(&client->lock);
	kfree(client);
	return 0;
}

static const struct file_operations ion_fops = {
	.owner = THIS_MODULE,
	.open = ion_open,
	.release = ion_release,
	.unlocked_ioctl = ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static ssize_t buffer_stats_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct begonia_ion *ion = container_of(misc, struct begonia_ion, misc);

	return sysfs_emit(buf, "%d %lld %lld %lld\n",
			  atomic_read(&ion->live_buffers), atomic64_read(&ion->live_bytes),
			  atomic64_read(&ion->allocations), atomic64_read(&ion->iova_queries));
}
static DEVICE_ATTR_RO(buffer_stats);

static struct attribute *ion_attrs[] = {
	&dev_attr_buffer_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ion);

static int begonia_ion_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct begonia_ion *ion;
	int ret;

	if (!of_machine_is_compatible("xiaomi,begonia"))
		return -ENODEV;
	if (!use_dma_iommu(dev))
		return dev_err_probe(dev, -ENODEV, "VDEC requires a DMA IOMMU domain\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "cannot set VDEC DMA mask\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ion = devm_kzalloc(dev, sizeof(*ion), GFP_KERNEL);
	if (!ion)
		return -ENOMEM;

	ion->vdec = dev;
	ion->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "ion",
		.fops = &ion_fops,
		.parent = dev,
		.groups = ion_groups,
		.mode = 0600,
	};
	platform_set_drvdata(pdev, ion);
	return misc_register(&ion->misc);
}

static void begonia_ion_remove(struct platform_device *pdev)
{
	struct begonia_ion *ion = platform_get_drvdata(pdev);

	misc_deregister(&ion->misc);
}

static const struct of_device_id begonia_ion_of_match[] = {
	{ .compatible = "mediatek,mt6785-vcodec-dec" },
	{ }
};
MODULE_DEVICE_TABLE(of, begonia_ion_of_match);

static struct platform_driver begonia_ion_driver = {
	.probe = begonia_ion_probe,
	.remove = begonia_ion_remove,
	.driver = {
		.name = "begonia-ion",
		.of_match_table = begonia_ion_of_match,
		/* DMA-buf and ION file references pin the module and its DMA device. */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(begonia_ion_driver);

MODULE_DESCRIPTION("Xiaomi begonia legacy ION for VDEC work buffers");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
