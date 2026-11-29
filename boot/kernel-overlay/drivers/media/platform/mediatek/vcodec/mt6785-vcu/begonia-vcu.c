// SPDX-License-Identifier: GPL-2.0-only

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/iopoll.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pid.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "begonia-h264.h"

/* Fixed-width objects from the Xiaomi begonia-r-oss VCU userspace ABI. */
struct vcu_message {
	__s32 id;
	__u32 len;
	__u8 payload[72];
};

struct vcu_init {
	__u32 ready;
	char version[16];
	__u32 decoder_caps;
	__u32 encoder_caps;
};

struct vcu_log {
	char text[1024];
};

struct vcu_format_query {
	__u32 message;
	__u32 parameter;
	__u64 instance_cookie;
	__u64 data_cookie;
};

struct vcu_format_reply {
	__u32 message;
	__s32 status;
	__u64 instance_cookie;
	__u32 parameter;
	__u32 reserved;
	__u64 data_cookie;
	__u32 table_address;
};

struct vcu_video_format {
	__u32 fourcc;
	__u32 type;
	__u32 planes;
};

struct vcu_decoder_init {
	__u32 command;
	__u32 secure_mode;
	__u64 cookie;
};

struct vcu_decoder_command {
	__u32 command;
	__u32 address;
};

struct vcu_decoder_reply {
	__u32 command;
	__s32 status;
	__u64 cookie;
	__u32 address;
};

struct vcu_decoder_start {
	u32 command;
	u32 address;
	u32 bytes;
	u32 capacity;
	u32 flags;
	u32 reserved;
};

struct vcu_frame {
	u64 cookie;
	u64 y_iova;
	u64 c_iova;
	s32 poc;
	u64 timestamp;
	u32 reserved;
};

struct vcu_frame_list {
	struct vcu_frame frames[BEGONIA_FRAME_SLOTS];
	u32 read;
	u32 write;
	u32 count;
	u32 reserved;
};

struct vcu_decode_info {
	u32 dpb;
	u32 changed;
	u64 bs_iova;
	u64 bs_fd;
	u64 fb_iova[8];
	u64 fb_fd[8];
	u64 bs_cookie;
	u64 fb_cookie;
	u32 planes;
	u32 index;
	u32 wait_for_keyframe;
	u32 error_map;
	u64 timestamp;
	u32 queued_frames;
};

struct vcu_picture_info {
	u32 width;
	u32 height;
	u32 stride;
	u32 aligned_height;
	u32 sizes[8];
	u32 bit_depth;
	u32 layout;
	u32 fourcc;
};

struct vcu_vsi {
	u64 free_bitstreams[BEGONIA_FRAME_SLOTS];
	u32 bs_read;
	u32 bs_write;
	u32 bs_count;
	u32 bs_reserved;
	struct vcu_frame_list release;
	struct vcu_frame_list display;
	struct vcu_decode_info decode;
	struct vcu_picture_info picture;
};

static_assert(offsetof(struct vcu_vsi, decode) == 0x1a30);
static_assert(offsetof(struct vcu_vsi, picture) == 0x1af8);

struct vcu_submit {
	struct vcu_vsi *vsi;
	struct begonia_h264_buffer buffers[3];
	unsigned int num_buffers;
	unsigned int slot;
	u64 timestamp;
	int fd[3];
};

#define VCU_INIT		0
#define VCU_DECODER_COMMON	1
#define VCU_DECODER_H264	2
#define VCU_DECODER_H265	3
#define VCU_ENCODER_COMMON	16
#define VCU_IPI_MAX		50
#define VCU_SET_OBJECT		_IOW('v', 0, struct vcu_message)
#define VCU_GET_OBJECT		_IOWR('v', 10, struct vcu_message)
#define VCU_GET_LOG_OBJECT	_IOW('v', 11, struct vcu_log)
#define VCU_QUERY_CAPABILITY	0xa006
#define VCU_QUERY_REPLY		0xb006
#define VCU_DECODER_INIT	0xa000
#define VCU_DECODER_START	0xa001
#define VCU_DECODER_DEINIT	0xa003
#define VCU_DECODER_RESET	0xa004
#define VCU_DECODER_INIT_REPLY	0xb000
#define VCU_DECODER_START_REPLY	0xb001
#define VCU_DECODER_DEINIT_REPLY	0xb003
#define VCU_DECODER_RESET_REPLY	0xb004
#define VCU_WAIT_DECODER	0xc000
#define VCU_LOCK_DECODER	0xc003
#define VCU_UNLOCK_DECODER	0xc004
#define VCU_RES_CHANGE		BIT(0)
#define VCU_UNSUPPORTED		BIT(2)
#define VCU_NEED_HEADER		BIT(3)
#define VCU_NEED_CAPTURE	BIT(4)
#define VCU_IRQ_REG		0xa4
#define VCU_IRQ_DONE		BIT(16)
#define VCU_SUPPORTED_FORMATS	8
#define VCU_FORMAT_COUNT	128
#define VCU_FORMAT_DECODER	0

#define VCU_ALLOC_PGOFF		(0x80000000UL >> PAGE_SHIFT)
#define VCU_COMMIT_PGOFF	(0x88000000UL >> PAGE_SHIFT)
#define VCU_SHARED_SIZE		SZ_512K
#define VCU_VDEC_REGS_BASE	0x16000000UL
#define VCU_VDEC_REGS_SIZE	SZ_256K

static const struct vcu_format_query format_query = {
	.message = VCU_QUERY_CAPABILITY,
	.parameter = VCU_SUPPORTED_FORMATS,
	.instance_cookie = 1,
	.data_cookie = 2,
};

enum vcu_query_state {
	VCU_QUERY_IDLE,
	VCU_QUERY_PENDING,
	VCU_QUERY_SENT,
	VCU_QUERY_DONE,
	VCU_QUERY_FAILED,
};

struct vcu_session {
	struct kref ref;
	struct file *control_file;
	struct pid *owner;
	bool disconnected;
	void *shared;
	unsigned long committed_base;
	size_t committed_size;
	wait_queue_head_t requests;
	struct vcu_init init;
	enum vcu_query_state query_state;
	u32 formats[VCU_FORMAT_COUNT];
	unsigned int format_count;
	enum vcu_query_state decoder_state;
	struct vcu_message decoder_request;
	struct completion decoder_reply;
	struct completion decoder_dispatch;
	pid_t receiver;
	unsigned int reply_command;
	u64 decoder_cookie;
	u32 decoder_address;
	int decoder_result;
	bool video_decoder;
	struct vcu_submit *submit;
};

struct vcu_register_mapping {
	struct kref ref;
	struct device *dev;
	struct module *owner;
	struct clk *clock;
};

static DEFINE_MUTEX(vcu_lock);
static DEFINE_MUTEX(vcu_decoder_lock);
static struct vcu_session *active_session;

static int vcu_match_vdec(struct device *dev, const void *unused)
{
	return of_device_is_compatible(dev_of_node(dev), "mediatek,mt6785-vcodec-dec");
}

static ssize_t firmware_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct vcu_init init = {};

	mutex_lock(&vcu_lock);
	if (active_session)
		init = active_session->init;
	mutex_unlock(&vcu_lock);

	if (!init.ready)
		return sysfs_emit(buf, "waiting\n");

	return sysfs_emit(buf, "ready %.16s decoder=0x%08x encoder=0x%08x\n",
			  init.version, init.decoder_caps, init.encoder_caps);
}
static DEVICE_ATTR_RO(firmware);

static ssize_t formats_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct vcu_session *session;
	ssize_t len = 0;
	unsigned int i;

	mutex_lock(&vcu_lock);
	session = active_session;
	if (!session || session->query_state == VCU_QUERY_IDLE) {
		len = sysfs_emit(buf, "waiting\n");
	} else if (session->query_state == VCU_QUERY_FAILED) {
		len = sysfs_emit(buf, "failed\n");
	} else if (session->query_state == VCU_QUERY_DONE) {
		for (i = 0; i < session->format_count; i++)
			len += sysfs_emit_at(buf, len, "%p4cc\n", &session->formats[i]);
		if (!len)
			len = sysfs_emit(buf, "empty\n");
	} else {
		len = sysfs_emit(buf, "pending\n");
	}
	mutex_unlock(&vcu_lock);
	return len;
}
static DEVICE_ATTR_RO(formats);

static int vcu_decoder_exchange(struct vcu_session *session, int channel,
				const void *payload, size_t size, u32 reply_command)
{
	long waited;
	int ret;

	mutex_lock(&vcu_lock);
	if (active_session != session || !session->init.ready) {
		ret = -ENODEV;
		goto unlock;
	}
	if (session->decoder_state == VCU_QUERY_FAILED) {
		ret = -EIO;
		goto unlock;
	}

	session->decoder_request = (struct vcu_message) { .id = channel, .len = size };
	memcpy(session->decoder_request.payload, payload, size);
	session->reply_command = reply_command;
	reinit_completion(&session->decoder_reply);
	reinit_completion(&session->decoder_dispatch);
	session->receiver = 0;
	WRITE_ONCE(session->decoder_state, VCU_QUERY_PENDING);
	mutex_unlock(&vcu_lock);
	wake_up_interruptible(&session->requests);

	waited = wait_for_completion_interruptible_timeout(&session->decoder_reply,
							    msecs_to_jiffies(3000));
	/* vpud's receiver enters GET_OBJECT again after dispatching this IPI. */
	if (waited > 0)
		waited = wait_for_completion_interruptible_timeout(&session->decoder_dispatch,
								    waited);
	mutex_lock(&vcu_lock);
	if (active_session != session || !session->init.ready) {
		ret = -ENODEV;
	} else if (waited > 0 && (session->decoder_state == VCU_QUERY_DONE ||
				   session->decoder_state == VCU_QUERY_FAILED)) {
		ret = session->decoder_result;
	} else {
		/* A late reply could belong to a decoder still open in vpud. */
		WRITE_ONCE(session->decoder_state, VCU_QUERY_FAILED);
		ret = waited < 0 ? waited : -ETIMEDOUT;
	}

unlock:
	mutex_unlock(&vcu_lock);
	return ret;
}

static void vcu_session_free(struct kref *ref)
{
	struct vcu_session *session = container_of(ref, struct vcu_session, ref);

	put_pid(session->owner);
	vfree(session->shared);
	kfree(session);
}

static struct vcu_session *vcu_get_ready_session(void)
{
	struct vcu_session *session = active_session;

	lockdep_assert_held(&vcu_lock);
	if (!session || session->query_state != VCU_QUERY_DONE)
		return ERR_PTR(-EAGAIN);
	if (session->video_decoder)
		return ERR_PTR(-EBUSY);

	kref_get(&session->ref);
	return session;
}

struct vcu_session *begonia_h264_open(void)
{
	struct vcu_decoder_init init = { .command = VCU_DECODER_INIT };
	struct vcu_session *session;
	int ret;

	mutex_lock(&vcu_decoder_lock);
	mutex_lock(&vcu_lock);
	session = vcu_get_ready_session();
	if (!IS_ERR(session))
		init.cookie = ++session->decoder_cookie;
	mutex_unlock(&vcu_lock);
	if (IS_ERR(session))
		goto unlock;

	ret = vcu_decoder_exchange(session, VCU_DECODER_H264, &init, sizeof(init),
				   VCU_DECODER_INIT_REPLY);
	if (ret) {
		kref_put(&session->ref, vcu_session_free);
		session = ERR_PTR(ret);
	} else {
		mutex_lock(&vcu_lock);
		session->video_decoder = true;
		mutex_unlock(&vcu_lock);
	}
unlock:
	mutex_unlock(&vcu_decoder_lock);
	return session;
}
EXPORT_SYMBOL_GPL(begonia_h264_open);

int begonia_h264_close(struct vcu_session *session)
{
	struct vcu_decoder_command deinit = { .command = VCU_DECODER_DEINIT };
	int ret = -ENODEV;

	mutex_lock(&vcu_decoder_lock);
	deinit.address = READ_ONCE(session->decoder_address);
	if (deinit.address)
		ret = vcu_decoder_exchange(session, VCU_DECODER_H264, &deinit, sizeof(deinit),
					   VCU_DECODER_DEINIT_REPLY);
	mutex_lock(&vcu_lock);
	session->video_decoder = false;
	if (ret && active_session == session)
		WRITE_ONCE(session->decoder_state, VCU_QUERY_FAILED);
	mutex_unlock(&vcu_lock);
	kref_put(&session->ref, vcu_session_free);
	mutex_unlock(&vcu_decoder_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(begonia_h264_close);

static int vcu_consume_frame_list(struct vcu_frame_list *list, u64 *mask, u8 *order,
				  unsigned int *length)
{
	u32 count = READ_ONCE(list->count);
	u32 read = READ_ONCE(list->read);
	u64 result = 0, cookie;
	unsigned int i;

	if (count > BEGONIA_FRAME_SLOTS || read >= BEGONIA_FRAME_SLOTS)
		return -EPROTO;
	for (i = 0; i < count; i++) {
		cookie = READ_ONCE(list->frames[read].cookie);
		if (!cookie || cookie > BEGONIA_FRAME_SLOTS || (result & BIT_ULL(cookie - 1)))
			return -EPROTO;
		result |= BIT_ULL(cookie - 1);
		if (order)
			order[i] = cookie - 1;
		read = (read + 1) % BEGONIA_FRAME_SLOTS;
	}
	WRITE_ONCE(list->read, read);
	WRITE_ONCE(list->count, 0);
	if (mask)
		*mask = result;
	if (length)
		*length = count;
	return 0;
}

static struct vcu_vsi *vcu_decoder_shared(struct vcu_session *session, u32 address)
{
	size_t offset = address - session->committed_base;

	if (!address || !IS_ALIGNED(offset, 8) || offset >= session->committed_size ||
	    sizeof(struct vcu_vsi) > session->committed_size - offset)
		return NULL;
	return session->shared + offset;
}

static int vcu_decoder_frames(struct vcu_vsi *vsi, struct begonia_h264_frames *frames)
{
	int ret;

	ret = vcu_consume_frame_list(&vsi->display, NULL, frames->display, &frames->display_count);
	if (ret)
		return ret;
	return vcu_consume_frame_list(&vsi->release, &frames->release, NULL, NULL);
}

int begonia_h264_drain(struct vcu_session *session, struct begonia_h264_frames *frames)
{
	struct vcu_decoder_command reset = { .command = VCU_DECODER_RESET };
	struct vcu_vsi *vsi;
	int ret = -EPROTO;

	mutex_lock(&vcu_decoder_lock);
	mutex_lock(&vcu_lock);
	reset.address = session->decoder_address;
	vsi = vcu_decoder_shared(session, reset.address);
	mutex_unlock(&vcu_lock);
	if (vsi) {
		ret = vcu_decoder_exchange(session, VCU_DECODER_H264, &reset, sizeof(reset),
					   VCU_DECODER_RESET_REPLY);
		if (!ret)
			ret = vcu_decoder_frames(vsi, frames);
	}
	mutex_unlock(&vcu_decoder_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(begonia_h264_drain);

int begonia_h264_submit(struct vcu_session *session,
			const struct begonia_h264_buffer *input, u32 bytes,
			const struct begonia_h264_buffer *capture, u32 y_size,
			unsigned int slot, u64 timestamp,
			struct begonia_h264_picture *picture,
			struct begonia_h264_frames *frames)
{
	struct vcu_decoder_start start = {
		.command = VCU_DECODER_START,
		.bytes = bytes,
		.capacity = input->dmabuf->size,
	};
	struct vcu_submit submit = {
		.buffers[0] = *input,
		.num_buffers = 1,
		.slot = slot,
		.timestamp = timestamp,
	};
	struct vcu_vsi *vsi;
	u32 changed;
	int ret;

	if (!bytes || bytes > start.capacity || slot >= BEGONIA_FRAME_SLOTS)
		return -EINVAL;
	if (capture) {
		if (!y_size || y_size >= capture->dmabuf->size)
			return -EINVAL;
		submit.buffers[1] = submit.buffers[2] = *capture;
		submit.buffers[2].iova += y_size;
		submit.num_buffers = 3;
	}

	mutex_lock(&vcu_decoder_lock);
	mutex_lock(&vcu_lock);
	start.address = session->decoder_address;
	vsi = vcu_decoder_shared(session, start.address);
	if (!vsi) {
		mutex_unlock(&vcu_lock);
		ret = -EPROTO;
		goto unlock;
	}
	submit.vsi = vsi;
	session->submit = &submit;
	mutex_unlock(&vcu_lock);
	ret = vcu_decoder_exchange(session, VCU_DECODER_H264, &start, sizeof(start),
				   VCU_DECODER_START_REPLY);
	mutex_lock(&vcu_lock);
	session->submit = NULL;
	mutex_unlock(&vcu_lock);
	if (ret)
		goto unlock;

	changed = READ_ONCE(vsi->decode.changed);
	if (changed & VCU_NEED_HEADER) {
		ret = -ENODATA;
		goto unlock;
	}
	if (changed & VCU_UNSUPPORTED) {
		ret = -EPIPE;
		goto unlock;
	}
	if (!capture && !(changed & VCU_RES_CHANGE)) {
		ret = -ENODATA;
		goto unlock;
	}
	picture->width = READ_ONCE(vsi->picture.width);
	picture->height = READ_ONCE(vsi->picture.height);
	picture->stride = READ_ONCE(vsi->picture.stride);
	picture->aligned_height = READ_ONCE(vsi->picture.aligned_height);
	picture->planes[0] = READ_ONCE(vsi->picture.sizes[0]);
	picture->planes[1] = READ_ONCE(vsi->picture.sizes[1]);
	picture->fourcc = READ_ONCE(vsi->picture.fourcc);
	picture->dpb = READ_ONCE(vsi->decode.dpb);
	ret = vcu_decoder_frames(vsi, frames);

	/* Input bookkeeping is consumed synchronously by this backend. */
	WRITE_ONCE(vsi->bs_read, READ_ONCE(vsi->bs_write));
	WRITE_ONCE(vsi->bs_count, 0);
	if (!ret && capture && (changed & VCU_RES_CHANGE))
		ret = -EAGAIN;
	else if (!ret && (changed & VCU_NEED_CAPTURE))
		ret = -ENOBUFS;
unlock:
	mutex_unlock(&vcu_decoder_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(begonia_h264_submit);

static ssize_t test_decoder_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct vcu_decoder_init init = { .command = VCU_DECODER_INIT };
	struct vcu_decoder_command deinit = { .command = VCU_DECODER_DEINIT };
	struct vcu_session *session;
	int channel;
	int ret;

	if (sysfs_streq(buf, "H264"))
		channel = VCU_DECODER_H264;
	else if (sysfs_streq(buf, "H265"))
		channel = VCU_DECODER_H265;
	else
		return -EINVAL;

	ret = mutex_lock_interruptible(&vcu_decoder_lock);
	if (ret)
		return ret;

	mutex_lock(&vcu_lock);
	session = vcu_get_ready_session();
	if (IS_ERR(session)) {
		mutex_unlock(&vcu_lock);
		ret = PTR_ERR(session);
		goto unlock;
	}
	init.cookie = ++session->decoder_cookie;
	mutex_unlock(&vcu_lock);

	ret = vcu_decoder_exchange(session, channel, &init, sizeof(init),
				   VCU_DECODER_INIT_REPLY);
	if (!ret) {
		deinit.address = session->decoder_address;
		ret = vcu_decoder_exchange(session, channel, &deinit, sizeof(deinit),
					   VCU_DECODER_DEINIT_REPLY);
	}
	kref_put(&session->ref, vcu_session_free);

unlock:
	mutex_unlock(&vcu_decoder_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(test_decoder);

static struct attribute *vcu_attrs[] = {
	&dev_attr_firmware.attr,
	&dev_attr_formats.attr,
	&dev_attr_test_decoder.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vcu);

static int vcu_open(struct inode *inode, struct file *file)
{
	struct vcu_session *session;
	int ret;

	ret = nonseekable_open(inode, file);
	if (ret)
		return ret;

	mutex_lock(&vcu_lock);
	if (active_session) {
		session = active_session;
		/* The Android codec worker opens its own fd in the daemon process. */
		if (session->owner != task_tgid(current)) {
			ret = -EBUSY;
			goto unlock;
		}
		kref_get(&session->ref);
		goto set_private;
	}

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session) {
		ret = -ENOMEM;
		goto unlock;
	}

	session->shared = vmalloc_user(VCU_SHARED_SIZE);
	if (!session->shared) {
		kfree(session);
		ret = -ENOMEM;
		goto unlock;
	}

	kref_init(&session->ref);
	session->control_file = file;
	session->owner = get_task_pid(current, PIDTYPE_TGID);
	init_waitqueue_head(&session->requests);
	init_completion(&session->decoder_reply);
	init_completion(&session->decoder_dispatch);
	active_session = session;

set_private:
	file->private_data = session;

unlock:
	mutex_unlock(&vcu_lock);
	return ret;
}

static int vcu_release(struct inode *inode, struct file *file)
{
	struct vcu_session *session = file->private_data;

	mutex_lock(&vcu_lock);
	if (session->control_file == file) {
		active_session = NULL;
		WRITE_ONCE(session->disconnected, true);
		complete_all(&session->decoder_reply);
		complete_all(&session->decoder_dispatch);
		wake_up_interruptible(&session->requests);
	}
	mutex_unlock(&vcu_lock);

	kref_put(&session->ref, vcu_session_free);
	return 0;
}

static int vcu_receive_formats(struct vcu_session *session, const struct vcu_message *message)
{
	const struct vcu_video_format *table;
	struct vcu_format_reply reply;
	const size_t reply_size = offsetofend(struct vcu_format_reply, table_address);
	const size_t table_size = sizeof(*table) * VCU_FORMAT_COUNT;
	unsigned long offset;
	unsigned int i;
	int ret = 0;

	if (message->len < reply_size)
		return -EINVAL;
	memcpy(&reply, message->payload, reply_size);
	if (reply.message != VCU_QUERY_REPLY ||
	    reply.parameter != format_query.parameter ||
	    reply.instance_cookie != format_query.instance_cookie ||
	    reply.data_cookie != format_query.data_cookie)
		return -EINVAL;

	mutex_lock(&vcu_lock);
	if (session->query_state != VCU_QUERY_SENT) {
		ret = -EINVAL;
		goto unlock;
	}
	WRITE_ONCE(session->query_state, VCU_QUERY_FAILED);
	if (reply.status)
		goto unlock;

	/* The daemon returns an address in its committed mapping. */
	offset = reply.table_address - session->committed_base;
	if (offset >= session->committed_size ||
	    session->committed_size - offset < table_size ||
	    !IS_ALIGNED(offset, __alignof__(*table))) {
		ret = -EINVAL;
		goto unlock;
	}

	table = session->shared + offset;
	for (i = 0; i < VCU_FORMAT_COUNT; i++) {
		u32 fourcc = READ_ONCE(table[i].fourcc);

		if (fourcc && READ_ONCE(table[i].type) == VCU_FORMAT_DECODER)
			session->formats[session->format_count++] = fourcc;
	}
	WRITE_ONCE(session->query_state, VCU_QUERY_DONE);

unlock:
	mutex_unlock(&vcu_lock);
	return ret;
}

static int vcu_receive_decoder_reply(struct vcu_session *session, const struct vcu_message *message)
{
	struct vcu_decoder_reply reply = {};
	size_t header_size = offsetof(struct vcu_decoder_reply, address);
	int ret = -EINVAL;

	if (message->len < header_size)
		return -EINVAL;
	memcpy(&reply, message->payload, min_t(size_t, message->len, sizeof(reply)));

	mutex_lock(&vcu_lock);
	if (session->decoder_state != VCU_QUERY_SENT ||
	    message->id != session->decoder_request.id ||
	    reply.command != session->reply_command ||
	    reply.cookie != session->decoder_cookie)
		goto unlock;

	session->decoder_result = reply.status ? -EIO : 0;
	if (!reply.status && reply.command == VCU_DECODER_INIT_REPLY) {
		if (message->len < offsetofend(struct vcu_decoder_reply, address) ||
		    reply.address - session->committed_base >= session->committed_size) {
			session->decoder_result = -EPROTO;
			WRITE_ONCE(session->decoder_state, VCU_QUERY_FAILED);
			complete(&session->decoder_reply);
			goto unlock;
		}
		session->decoder_address = reply.address;
	}
	if (!reply.status && reply.command == VCU_DECODER_DEINIT_REPLY)
		session->decoder_address = 0;

	WRITE_ONCE(session->decoder_state, VCU_QUERY_DONE);
	complete(&session->decoder_reply);
	ret = 0;

unlock:
	mutex_unlock(&vcu_lock);
	return ret;
}

static int vcu_wait_decoder(void)
{
	struct platform_device *pdev;
	struct resource *resource;
	struct device *dev;
	void __iomem *regs;
	u32 value;
	int ret = -1;

	dev = bus_find_device(&platform_bus_type, NULL, NULL, vcu_match_vdec);
	if (!dev)
		return -1;
	pdev = to_platform_device(dev);
	resource = platform_get_resource_byname(pdev, IORESOURCE_MEM, "misc");
	if (!resource || resource_size(resource) < VCU_IRQ_REG + sizeof(value))
		goto put;
	regs = ioremap(resource->start, resource_size(resource));
	if (!regs)
		goto put;
	if (!readl_poll_timeout(regs + VCU_IRQ_REG, value, value & VCU_IRQ_DONE, 50, 100000)) {
		writel(value | 0x11, regs + VCU_IRQ_REG);
		writel(readl(regs + VCU_IRQ_REG) & ~0x10, regs + VCU_IRQ_REG);
		ret = 0;
	}
	iounmap(regs);
put:
	put_device(dev);
	return ret;
}

static int vcu_handle_h264_callback(struct vcu_session *session, struct vcu_message *message,
				    void __user *arg)
{
	struct vcu_decoder_reply reply = {};
	int ret = 0;

	if (message->len < offsetof(struct vcu_decoder_reply, address))
		return -EINVAL;
	memcpy(&reply, message->payload, offsetof(struct vcu_decoder_reply, address));
	mutex_lock(&vcu_lock);
	if (active_session != session || !session->submit ||
	    session->decoder_state != VCU_QUERY_SENT ||
	    reply.cookie != session->decoder_cookie ||
	    session->owner != task_tgid(current)) {
		ret = -EINVAL;
		goto unlock;
	}

	switch (reply.command) {
	case VCU_WAIT_DECODER:
		reply.status = vcu_wait_decoder();
		break;
	case VCU_LOCK_DECODER:
	case VCU_UNLOCK_DECODER:
		/* The register mapping already holds the VDEC power and clock. */
		reply.status = 0;
		break;
	default:
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	memcpy(message->payload, &reply, offsetof(struct vcu_decoder_reply, address));
unlock:
	mutex_unlock(&vcu_lock);
	if (ret)
		return ret;
	return copy_to_user(arg, message, sizeof(*message)) ? -EFAULT : 0;
}

static void vcu_close_submit_fds(struct vcu_submit *submit)
{
	unsigned int i;

	for (i = 0; i < submit->num_buffers; i++) {
		struct file *file = fget(submit->fd[i]);

		if (!file)
			continue;
		if (file == submit->buffers[i].dmabuf->file)
			close_fd(submit->fd[i]);
		fput(file);
	}
}

static int vcu_set_object(struct vcu_session *session, void __user *arg)
{
	struct vcu_message message;
	struct vcu_init init;
	u32 command;
	unsigned int i;

	if (copy_from_user(&message, arg, sizeof(message)))
		return -EFAULT;
	if (message.len > sizeof(message.payload))
		return -EINVAL;
	if (message.id == VCU_DECODER_COMMON)
		return vcu_receive_formats(session, &message);
	if (message.id == VCU_DECODER_H264 && message.len >= sizeof(command)) {
		memcpy(&command, message.payload, sizeof(command));
		if (command >= VCU_WAIT_DECODER)
			return vcu_handle_h264_callback(session, &message, arg);
		if (command == VCU_DECODER_START_REPLY) {
			struct vcu_decoder_reply reply;

			if (message.len < offsetof(struct vcu_decoder_reply, address))
				return -EINVAL;
			memcpy(&reply, message.payload, offsetof(struct vcu_decoder_reply, address));
			mutex_lock(&vcu_lock);
			if (session->submit && session->decoder_state == VCU_QUERY_SENT &&
			    reply.cookie == session->decoder_cookie &&
			    session->owner == task_tgid(current))
				vcu_close_submit_fds(session->submit);
			mutex_unlock(&vcu_lock);
		}
	}
	if (message.id == VCU_DECODER_H264 || message.id == VCU_DECODER_H265)
		return vcu_receive_decoder_reply(session, &message);
	if (message.id != VCU_INIT)
		return -EOPNOTSUPP;
	if (message.len < sizeof(init))
		return -EINVAL;

	memcpy(&init, message.payload, sizeof(init));
	if (init.ready > 1)
		return -EINVAL;
	for (i = 0; i < sizeof(init.version) && init.version[i]; i++) {
		if (init.version[i] < ' ' || init.version[i] > '~')
			return -EINVAL;
	}

	mutex_lock(&vcu_lock);
	if (session->disconnected) {
		mutex_unlock(&vcu_lock);
		return -ENODEV;
	}
	if (!init.ready) {
		WRITE_ONCE(session->query_state, VCU_QUERY_IDLE);
		WRITE_ONCE(session->decoder_state, VCU_QUERY_IDLE);
		complete_all(&session->decoder_reply);
		complete_all(&session->decoder_dispatch);
		session->decoder_address = 0;
		session->format_count = 0;
	} else if (!session->init.ready && session->committed_size) {
		WRITE_ONCE(session->query_state, VCU_QUERY_PENDING);
		wake_up_interruptible(&session->requests);
	}
	session->init = init;
	mutex_unlock(&vcu_lock);
	return 0;
}

static int vcu_publish_submit(struct vcu_submit *submit, void __user *arg,
			      const struct vcu_message *response)
{
	struct vcu_decode_info *decode = &submit->vsi->decode;
	unsigned int i;
	int ret;

	for (i = 0; i < submit->num_buffers; i++) {
		ret = get_unused_fd_flags(O_CLOEXEC);
		if (ret < 0)
			goto release;
		submit->fd[i] = ret;
	}
	if (copy_to_user(arg, response, sizeof(*response))) {
		ret = -EFAULT;
		goto release;
	}
	for (i = 0; i < submit->num_buffers; i++) {
		get_dma_buf(submit->buffers[i].dmabuf);
		fd_install(submit->fd[i], submit->buffers[i].dmabuf->file);
	}
	decode->bs_iova = submit->buffers[0].iova;
	decode->bs_fd = submit->fd[0];
	decode->bs_cookie = 1;
	decode->planes = 2;
	decode->index = 0xff;
	if (submit->num_buffers > 1) {
		for (i = 1; i < submit->num_buffers; i++) {
			decode->fb_iova[i - 1] = submit->buffers[i].iova;
			decode->fb_fd[i - 1] = submit->fd[i];
		}
		decode->fb_cookie = submit->slot + 1;
		decode->index = submit->slot;
		decode->queued_frames = 1;
	} else {
		decode->fb_cookie = 0;
	}
	decode->timestamp = submit->timestamp;
	return 0;

release:
	while (i)
		put_unused_fd(submit->fd[--i]);
	return ret;
}

static int vcu_get_object(struct file *file, void __user *arg)
{
	struct vcu_session *session = file->private_data;
	struct vcu_message request;
	struct vcu_message response;
	enum vcu_query_state *state;
	int ret;

	if (copy_from_user(&request, arg, sizeof(request)))
		return -EFAULT;
	if (request.id < 0 || request.id >= VCU_IPI_MAX)
		return -EINVAL;

	if (request.id >= VCU_ENCODER_COMMON) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(session->requests,
					       READ_ONCE(session->disconnected));
		return ret ?: -ENODEV;
	}

	mutex_lock(&vcu_lock);
	if (session->receiver == task_pid_nr(current))
		complete(&session->decoder_dispatch);
	mutex_unlock(&vcu_lock);

	for (;;) {
		mutex_lock(&vcu_lock);
		if (session->disconnected) {
			mutex_unlock(&vcu_lock);
			return -ENODEV;
		}
		if (session->query_state == VCU_QUERY_PENDING) {
			state = &session->query_state;
			response = (struct vcu_message) {
				.id = VCU_DECODER_COMMON,
				.len = sizeof(format_query),
			};
			memcpy(response.payload, &format_query, sizeof(format_query));
		} else if (session->decoder_state == VCU_QUERY_PENDING) {
			state = &session->decoder_state;
			response = session->decoder_request;
			session->receiver = task_pid_nr(current);
			if (session->submit && session->reply_command == VCU_DECODER_START_REPLY) {
				if (session->owner != task_tgid(current)) {
					mutex_unlock(&vcu_lock);
					return -EPERM;
				}
				ret = vcu_publish_submit(session->submit, arg, &response);
				if (!ret)
					WRITE_ONCE(*state, VCU_QUERY_SENT);
				mutex_unlock(&vcu_lock);
				return ret;
			}
		} else {
			state = NULL;
		}
		if (state)
			WRITE_ONCE(*state, VCU_QUERY_SENT);
		mutex_unlock(&vcu_lock);
		if (state)
			break;

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(session->requests,
				READ_ONCE(session->disconnected) ||
				READ_ONCE(session->query_state) == VCU_QUERY_PENDING ||
				READ_ONCE(session->decoder_state) == VCU_QUERY_PENDING);
		if (ret)
			return ret;
	}

	if (!copy_to_user(arg, &response, sizeof(response)))
		return 0;

	mutex_lock(&vcu_lock);
	if (*state == VCU_QUERY_SENT) {
		WRITE_ONCE(*state, VCU_QUERY_PENDING);
		wake_up_interruptible(&session->requests);
	}
	mutex_unlock(&vcu_lock);
	return -EFAULT;
}

static long vcu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *data = (void __user *)arg;
	struct vcu_session *session = file->private_data;
	int ret;

	if (READ_ONCE(session->disconnected))
		return -ENODEV;

	switch (cmd) {
	case VCU_SET_OBJECT:
		return vcu_set_object(session, data);
	case VCU_GET_OBJECT:
		return vcu_get_object(file, data);
	case VCU_GET_LOG_OBJECT:
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(session->requests,
					       READ_ONCE(session->disconnected));
		return ret ?: -ENODEV;
	default:
		return -ENOTTY;
	}
}

static void vcu_register_mapping_free(struct kref *ref)
{
	struct vcu_register_mapping *mapping;

	mapping = container_of(ref, struct vcu_register_mapping, ref);
	clk_disable_unprepare(mapping->clock);
	pm_runtime_put(mapping->dev);
	clk_put(mapping->clock);
	module_put(mapping->owner);
	put_device(mapping->dev);
	kfree(mapping);
}

static void vcu_register_vma_open(struct vm_area_struct *vma)
{
	struct vcu_register_mapping *mapping = vma->vm_private_data;

	kref_get(&mapping->ref);
}

static void vcu_register_vma_close(struct vm_area_struct *vma)
{
	struct vcu_register_mapping *mapping = vma->vm_private_data;

	kref_put(&mapping->ref, vcu_register_mapping_free);
}

static const struct vm_operations_struct vcu_register_vm_ops = {
	.open = vcu_register_vma_open,
	.close = vcu_register_vma_close,
};

static int vcu_mmap_registers(struct vcu_session *session, struct vm_area_struct *vma)
{
	struct vcu_register_mapping *mapping;
	struct device_node *syscon;
	struct resource resource;
	struct device *dev;
	int ret;

	if (vma->vm_end - vma->vm_start != VCU_VDEC_REGS_SIZE)
		return -EINVAL;

	mutex_lock(&vcu_lock);
	ret = active_session == session && session->decoder_address &&
	      session->owner == task_tgid(current) ? 0 : -ENODEV;
	mutex_unlock(&vcu_lock);
	if (ret)
		return ret;

	dev = bus_find_device(&platform_bus_type, NULL, NULL, vcu_match_vdec);
	if (!dev)
		return -ENODEV;

	syscon = of_parse_phandle(dev_of_node(dev), "mediatek,vdecsys", 0);
	ret = syscon ? of_address_to_resource(syscon, 0, &resource) : -ENODEV;
	of_node_put(syscon);
	if (!ret && resource.start != VCU_VDEC_REGS_BASE)
		ret = -EINVAL;
	if (ret)
		goto put_device;

	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping) {
		ret = -ENOMEM;
		goto put_device;
	}

	/* Keep the VDEC driver, power domain, SMI supplier and clock active. */
	device_lock(dev);
	if (!dev->driver || !pm_runtime_enabled(dev) ||
	    !try_module_get(dev->driver->owner)) {
		device_unlock(dev);
		ret = -ENODEV;
		goto free_mapping;
	}
	mapping->owner = dev->driver->owner;
	device_unlock(dev);
	mapping->dev = dev;

	mapping->clock = clk_get(dev, "vdec");
	if (IS_ERR(mapping->clock)) {
		ret = PTR_ERR(mapping->clock);
		goto put_module;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto put_clock;
	ret = clk_prepare_enable(mapping->clock);
	if (ret)
		goto put_power;

	vma->vm_pgoff = 0;
	vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
	vm_flags_set(vma, VM_DONTCOPY | VM_DONTDUMP | VM_DONTEXPAND);
	ret = vm_iomap_memory(vma, resource.start, VCU_VDEC_REGS_SIZE);
	if (ret)
		goto disable_clock;

	kref_init(&mapping->ref);
	vma->vm_private_data = mapping;
	vma->vm_ops = &vcu_register_vm_ops;
	return 0;

disable_clock:
	clk_disable_unprepare(mapping->clock);
put_power:
	pm_runtime_put(dev);
put_clock:
	clk_put(mapping->clock);
put_module:
	module_put(mapping->owner);
free_mapping:
	kfree(mapping);
put_device:
	put_device(dev);
	return ret;
}

static int vcu_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct vcu_session *session = file->private_data;
	size_t len = vma->vm_end - vma->vm_start;
	int ret;

	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	vm_flags_clear(vma, VM_MAYEXEC);

	if (vma->vm_pgoff == VCU_VDEC_REGS_BASE >> PAGE_SHIFT)
		return vcu_mmap_registers(session, vma);
	if (file != session->control_file)
		return -EOPNOTSUPP;
	if (vma->vm_pgoff != VCU_ALLOC_PGOFF && vma->vm_pgoff != VCU_COMMIT_PGOFF)
		return -EINVAL;
	if (len > VCU_SHARED_SIZE)
		return -EINVAL;

	ret = remap_vmalloc_range(vma, session->shared, 0);
	if (!ret && vma->vm_pgoff == VCU_COMMIT_PGOFF) {
		mutex_lock(&vcu_lock);
		session->committed_base = vma->vm_start;
		session->committed_size = len;
		mutex_unlock(&vcu_lock);
	}
	return ret;
}

static const struct file_operations vcu_fops = {
	.owner = THIS_MODULE,
	.open = vcu_open,
	.release = vcu_release,
	.unlocked_ioctl = vcu_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = vcu_mmap,
};

static struct miscdevice vcu_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "vcu",
	.fops = &vcu_fops,
	.groups = vcu_groups,
	.mode = 0600,
};

static int __init begonia_vcu_init(void)
{
	if (!of_machine_is_compatible("xiaomi,begonia"))
		return -ENODEV;

	return misc_register(&vcu_device);
}
module_init(begonia_vcu_init);

static void __exit begonia_vcu_exit(void)
{
	misc_deregister(&vcu_device);
}
module_exit(begonia_vcu_exit);

MODULE_DESCRIPTION("Xiaomi begonia VCU userspace startup transport");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
