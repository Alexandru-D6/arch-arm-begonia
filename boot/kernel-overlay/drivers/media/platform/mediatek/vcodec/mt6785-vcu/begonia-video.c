// SPDX-License-Identifier: GPL-2.0-only

#include <linux/dma-buf.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-vmalloc.h>

#include "begonia-h264.h"

struct begonia_frame_slot {
	struct begonia_h264_buffer dma;
	struct vb2_v4l2_buffer *capture;
};

struct begonia_video {
	struct device *vdec;
	struct v4l2_device v4l2;
	struct video_device video;
	struct v4l2_m2m_dev *m2m;
	struct mutex lock;
};

struct begonia_video_ctx {
	struct v4l2_fh fh;
	struct work_struct work;
	struct begonia_video *dev;
	struct vcu_session *session;
	struct v4l2_pix_format_mplane output;
	struct v4l2_pix_format_mplane capture;
	struct begonia_frame_slot slots[BEGONIA_FRAME_SLOTS];
	unsigned int sequence;
	bool have_header;
	bool accepted_frame;
	bool abort;
};

static struct begonia_video decoder;

static struct begonia_video_ctx *video_ctx(void *fh)
{
	return container_of(fh, struct begonia_video_ctx, fh);
}

static void begonia_video_format(struct v4l2_pix_format_mplane *pix, bool output)
{
	u32 width = clamp_t(u32, pix->width, 64, 1920);
	u32 height = clamp_t(u32, pix->height, 64, 1088);
	u32 stride = ALIGN(width, 16);
	u32 aligned_height = ALIGN(height, 32);

	*pix = (struct v4l2_pix_format_mplane) {
		.width = width,
		.height = height,
		.pixelformat = output ? V4L2_PIX_FMT_H264 : V4L2_PIX_FMT_MM21,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_REC709,
		.num_planes = output ? 1 : 2,
	};
	if (output) {
		pix->plane_fmt[0].sizeimage = SZ_1M;
	} else {
		pix->plane_fmt[0].bytesperline = stride;
		pix->plane_fmt[1].bytesperline = stride;
		pix->plane_fmt[0].sizeimage = stride * aligned_height;
		pix->plane_fmt[1].sizeimage = stride * aligned_height / 2;
	}
}

static int begonia_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "begonia-vdec");
	strscpy(cap->card, "MT6785 H.264 decoder");
	return 0;
}

static int begonia_enum_fmt(struct file *file, void *fh, struct v4l2_fmtdesc *fmt)
{
	if (fmt->index)
		return -EINVAL;
	fmt->pixelformat = V4L2_TYPE_IS_OUTPUT(fmt->type) ? V4L2_PIX_FMT_H264 : V4L2_PIX_FMT_MM21;
	return 0;
}

static int begonia_try_fmt(struct file *file, void *fh, struct v4l2_format *fmt)
{
	begonia_video_format(&fmt->fmt.pix_mp, V4L2_TYPE_IS_OUTPUT(fmt->type));
	return 0;
}

static int begonia_get_fmt(struct file *file, void *fh, struct v4l2_format *fmt)
{
	struct begonia_video_ctx *ctx = video_ctx(fh);

	fmt->fmt.pix_mp = V4L2_TYPE_IS_OUTPUT(fmt->type) ? ctx->output : ctx->capture;
	return 0;
}

static int begonia_set_fmt(struct file *file, void *fh, struct v4l2_format *fmt)
{
	struct begonia_video_ctx *ctx = video_ctx(fh);
	bool output = V4L2_TYPE_IS_OUTPUT(fmt->type);
	struct vb2_queue *queue = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, fmt->type);

	if (vb2_is_busy(queue))
		return -EBUSY;
	begonia_video_format(&fmt->fmt.pix_mp, output);
	if (output)
		ctx->output = fmt->fmt.pix_mp;
	else
		ctx->capture = fmt->fmt.pix_mp;
	return 0;
}

static const struct v4l2_ioctl_ops begonia_ioctls = {
	.vidioc_querycap = begonia_querycap,
	.vidioc_enum_fmt_vid_cap = begonia_enum_fmt,
	.vidioc_enum_fmt_vid_out = begonia_enum_fmt,
	.vidioc_g_fmt_vid_cap_mplane = begonia_get_fmt,
	.vidioc_g_fmt_vid_out_mplane = begonia_get_fmt,
	.vidioc_try_fmt_vid_cap_mplane = begonia_try_fmt,
	.vidioc_try_fmt_vid_out_mplane = begonia_try_fmt,
	.vidioc_s_fmt_vid_cap_mplane = begonia_set_fmt,
	.vidioc_s_fmt_vid_out_mplane = begonia_set_fmt,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
};

static int begonia_queue_setup(struct vb2_queue *queue, unsigned int *buffers,
			       unsigned int *planes, unsigned int sizes[],
			       struct device *alloc_devs[])
{
	struct begonia_video_ctx *ctx = vb2_get_drv_priv(queue);
	const struct v4l2_pix_format_mplane *pix = queue->is_output ? &ctx->output : &ctx->capture;
	unsigned int i;

	if (*planes && *planes != pix->num_planes)
		return -EINVAL;
	for (i = 0; i < pix->num_planes; i++) {
		if (*planes && sizes[i] < pix->plane_fmt[i].sizeimage)
			return -EINVAL;
		sizes[i] = pix->plane_fmt[i].sizeimage;
	}
	*planes = pix->num_planes;
	return 0;
}

static void begonia_queue_buffer(struct vb2_buffer *buffer)
{
	struct begonia_video_ctx *ctx = vb2_get_drv_priv(buffer->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(buffer));
}

static void begonia_release_slot(struct begonia_frame_slot *slot)
{
	if (slot->capture) {
		v4l2_m2m_buf_done(slot->capture, VB2_BUF_STATE_ERROR);
		slot->capture = NULL;
	}
	if (slot->dma.dmabuf) {
		dma_buf_put(slot->dma.dmabuf);
		slot->dma.dmabuf = NULL;
	}
}

static void begonia_stop_streaming(struct vb2_queue *queue)
{
	struct begonia_video_ctx *ctx = vb2_get_drv_priv(queue);
	struct vb2_v4l2_buffer *buffer;
	unsigned int i;

	if (ctx->session) {
		begonia_h264_close(ctx->session);
		ctx->session = NULL;
	}
	for (i = 0; i < BEGONIA_FRAME_SLOTS; i++)
		begonia_release_slot(&ctx->slots[i]);
	ctx->have_header = false;
	ctx->accepted_frame = false;
	ctx->abort = false;
	ctx->sequence = 0;

	while ((buffer = queue->is_output ? v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx) :
		v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx)))
		v4l2_m2m_buf_done(buffer, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops begonia_queue_ops = {
	.queue_setup = begonia_queue_setup,
	.buf_queue = begonia_queue_buffer,
	.stop_streaming = begonia_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static int begonia_queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct begonia_video_ctx *ctx = priv;
	struct vb2_queue *queues[] = { src, dst };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(queues); i++) {
		struct vb2_queue *queue = queues[i];

		queue->type = i ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		queue->io_modes = VB2_MMAP;
		queue->drv_priv = ctx;
		queue->ops = &begonia_queue_ops;
		queue->mem_ops = &vb2_vmalloc_memops;
		queue->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
		queue->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		queue->lock = &ctx->dev->lock;
		queue->dev = ctx->dev->vdec;
		ret = vb2_queue_init(queue);
		if (ret)
			return ret;
	}
	return 0;
}

static int begonia_display(struct begonia_video_ctx *ctx, unsigned int index)
{
	struct begonia_frame_slot *slot = &ctx->slots[index];
	struct vb2_v4l2_buffer *dst = slot->capture;
	struct vb2_buffer *vb;
	u32 y_size = ctx->capture.plane_fmt[0].sizeimage;
	u32 c_size = ctx->capture.plane_fmt[1].sizeimage;
	int ret;

	if (!dst)
		return -EPROTO;
	vb = &dst->vb2_buf;
	ret = begonia_h264_read(&slot->dma, vb2_plane_vaddr(vb, 0), y_size,
			       vb2_plane_vaddr(vb, 1), c_size);
	vb2_set_plane_payload(vb, 0, ret ? 0 : y_size);
	vb2_set_plane_payload(vb, 1, ret ? 0 : c_size);
	dst->sequence = ctx->sequence++;
	dst->field = V4L2_FIELD_NONE;
	slot->capture = NULL;
	v4l2_m2m_buf_done(dst, ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
	return ret;
}

static int begonia_decode(struct begonia_video_ctx *ctx, struct vb2_v4l2_buffer *src)
{
	struct vb2_buffer *vb = &src->vb2_buf;
	struct begonia_h264_buffer input;
	struct begonia_h264_picture pic;
	struct begonia_h264_frames frames;
	struct begonia_frame_slot *slot;
	unsigned int index, i;
	u32 y_size = ctx->capture.plane_fmt[0].sizeimage;
	u32 c_size = ctx->capture.plane_fmt[1].sizeimage;
	u32 offset = vb->planes[0].data_offset;
	u32 bytes = vb2_get_plane_payload(vb, 0);
	int ret;

	if (bytes <= offset)
		return -EINVAL;
	bytes -= offset;
	if (!ctx->session) {
		ctx->session = begonia_h264_open();
		if (IS_ERR(ctx->session)) {
			ret = PTR_ERR(ctx->session);
			ctx->session = NULL;
			return ret;
		}
	}
	ret = begonia_h264_alloc(ctx->dev->vdec, ctx->output.plane_fmt[0].sizeimage, &input);
	if (ret)
		return ret;
	ret = begonia_h264_write(&input, vb2_plane_vaddr(vb, 0) + offset, bytes);
	if (ret)
		goto put;

	if (!ctx->have_header) {
		ret = begonia_h264_submit(ctx->session, &input, bytes, NULL, 0, 0, 0, &pic, &frames);
		if (ret)
			goto put;
		if (pic.fourcc != V4L2_PIX_FMT_MM21 || pic.width != ctx->capture.width ||
		    pic.height != ctx->capture.height || pic.planes[0] != y_size ||
		    pic.planes[1] != c_size || pic.stride != ctx->capture.plane_fmt[0].bytesperline ||
		    pic.aligned_height != y_size / pic.stride || pic.dpb >= BEGONIA_FRAME_SLOTS) {
			ret = -EPIPE;
			goto put;
		}
		ctx->have_header = true;
	}

	for (index = 0; index < BEGONIA_FRAME_SLOTS; index++) {
		if (!ctx->slots[index].dma.dmabuf)
			break;
	}
	if (index == BEGONIA_FRAME_SLOTS) {
		ret = -ENOBUFS;
		goto put;
	}
	slot = &ctx->slots[index];
	ret = begonia_h264_alloc(ctx->dev->vdec, y_size + c_size, &slot->dma);
	if (ret)
		goto put;
	slot->capture = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	if (!slot->capture) {
		begonia_release_slot(slot);
		ret = -ENOBUFS;
		goto put;
	}
	v4l2_m2m_buf_copy_metadata(src, slot->capture, true);
	ret = begonia_h264_submit(ctx->session, &input, bytes, &slot->dma, y_size, index,
				  vb->timestamp, &pic, &frames);
	if (ret)
		goto put;
	ctx->accepted_frame = true;
	for (i = 0; i < frames.display_count; i++) {
		ret = begonia_display(ctx, frames.display[i]);
		if (ret)
			goto put;
	}
	for (i = 0; i < BEGONIA_FRAME_SLOTS; i++) {
		if (frames.release & BIT_ULL(i))
			begonia_release_slot(&ctx->slots[i]);
	}
put:
	dma_buf_put(input.dmabuf);
	return ret;
}

static bool begonia_restart_first_picture(struct begonia_video_ctx *ctx)
{
	unsigned int i;
	int ret;

	if (!ctx->session || ctx->accepted_frame || READ_ONCE(ctx->abort))
		return false;

	ret = begonia_h264_close(ctx->session);
	ctx->session = NULL;
	if (ret)
		return false;

	for (i = 0; i < BEGONIA_FRAME_SLOTS; i++) {
		struct begonia_frame_slot *slot = &ctx->slots[i];

		if (slot->capture) {
			v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, slot->capture);
			slot->capture = NULL;
		}
		begonia_release_slot(slot);
	}
	ctx->have_header = false;
	return true;
}

static void begonia_decode_work(struct work_struct *work)
{
	struct begonia_video_ctx *ctx = container_of(work, struct begonia_video_ctx, work);
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;
	struct vb2_v4l2_buffer *src = v4l2_m2m_src_buf_remove(m2m);
	int ret = -ECANCELED;
	unsigned int retries = 0;

	if (src) {
		if (!READ_ONCE(ctx->abort)) {
			do {
				ret = begonia_decode(ctx, src);
				if (ret != -EIO || retries == 2 || !begonia_restart_first_picture(ctx))
					break;
				retries++;
				dev_dbg(ctx->dev->vdec, "restarting H.264 after first picture failure\n");
			} while (!READ_ONCE(ctx->abort));
		}
		v4l2_m2m_buf_done(src, ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
	}
	if (ret && ret != -ENODATA) {
		WRITE_ONCE(ctx->abort, true);
		dev_warn_ratelimited(ctx->dev->vdec, "H.264 decode failed: %d\n", ret);
		vb2_queue_error(v4l2_m2m_get_src_vq(m2m));
		vb2_queue_error(v4l2_m2m_get_dst_vq(m2m));
	}
	v4l2_m2m_job_finish(ctx->dev->m2m, m2m);
}

static void begonia_device_run(void *priv)
{
	struct begonia_video_ctx *ctx = priv;

	schedule_work(&ctx->work);
}

static void begonia_job_abort(void *priv)
{
	struct begonia_video_ctx *ctx = priv;

	WRITE_ONCE(ctx->abort, true);
}

static int begonia_job_ready(void *priv)
{
	struct begonia_video_ctx *ctx = priv;

	return !READ_ONCE(ctx->abort);
}

static const struct v4l2_m2m_ops begonia_m2m_ops = {
	.device_run = begonia_device_run,
	.job_abort = begonia_job_abort,
	.job_ready = begonia_job_ready,
};

static int begonia_video_open(struct file *file)
{
	struct begonia_video *dev = video_drvdata(file);
	struct begonia_video_ctx *ctx;
	int ret = -ENOMEM;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->dev = dev;
	INIT_WORK(&ctx->work, begonia_decode_work);
	ctx->capture.width = ctx->output.width = 1280;
	ctx->capture.height = ctx->output.height = 720;
	begonia_video_format(&ctx->output, true);
	begonia_video_format(&ctx->capture, false);
	v4l2_fh_init(&ctx->fh, &dev->video);
	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(dev->m2m, ctx, begonia_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		return ret;
	}
	file->private_data = &ctx->fh;
	v4l2_fh_add(&ctx->fh);
	return 0;
}

static int begonia_video_release(struct file *file)
{
	struct begonia_video_ctx *ctx = video_ctx(file->private_data);
	struct begonia_video *dev = ctx->dev;

	mutex_lock(&dev->lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	cancel_work_sync(&ctx->work);
	v4l2_fh_del(&ctx->fh);
	v4l2_fh_exit(&ctx->fh);
	mutex_unlock(&dev->lock);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations begonia_fops = {
	.owner = THIS_MODULE,
	.open = begonia_video_open,
	.release = begonia_video_release,
	.unlocked_ioctl = video_ioctl2,
	.poll = v4l2_m2m_fop_poll,
	.mmap = v4l2_m2m_fop_mmap,
};

static int begonia_match_video_device(struct device *dev, const void *unused)
{
	return of_device_is_compatible(dev_of_node(dev), "mediatek,mt6785-vcodec-dec") &&
	       dev->driver && !strcmp(dev->driver->name, "begonia-ion");
}

static int __init begonia_video_init(void)
{
	struct begonia_video *dev = &decoder;
	int ret;

	if (!of_machine_is_compatible("xiaomi,begonia"))
		return -ENODEV;
	dev->vdec = bus_find_device(&platform_bus_type, NULL, NULL, begonia_match_video_device);
	if (!dev->vdec)
		return -ENODEV;
	mutex_init(&dev->lock);
	ret = v4l2_device_register(dev->vdec, &dev->v4l2);
	if (ret)
		goto put;
	dev->m2m = v4l2_m2m_init(&begonia_m2m_ops);
	if (IS_ERR(dev->m2m)) {
		ret = PTR_ERR(dev->m2m);
		goto unregister;
	}
	strscpy(dev->video.name, "begonia-vdec");
	dev->video.v4l2_dev = &dev->v4l2;
	dev->video.fops = &begonia_fops;
	dev->video.ioctl_ops = &begonia_ioctls;
	dev->video.release = video_device_release_empty;
	dev->video.lock = &dev->lock;
	dev->video.vfl_dir = VFL_DIR_M2M;
	dev->video.device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	video_set_drvdata(&dev->video, dev);
	ret = video_register_device(&dev->video, VFL_TYPE_VIDEO, -1);
	if (!ret)
		return 0;
	v4l2_m2m_release(dev->m2m);
unregister:
	v4l2_device_unregister(&dev->v4l2);
put:
	put_device(dev->vdec);
	return ret;
}
module_init(begonia_video_init);

static void __exit begonia_video_exit(void)
{
	video_unregister_device(&decoder.video);
	v4l2_m2m_release(decoder.m2m);
	v4l2_device_unregister(&decoder.v4l2);
	put_device(decoder.vdec);
}
module_exit(begonia_video_exit);

MODULE_DESCRIPTION("Xiaomi begonia VCU H.264 V4L2 decoder");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
