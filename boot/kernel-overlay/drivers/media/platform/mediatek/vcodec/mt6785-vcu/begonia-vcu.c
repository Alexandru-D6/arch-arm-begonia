// SPDX-License-Identifier: GPL-2.0-only

#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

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
#define VCU_DECODER_DEINIT	0xa003
#define VCU_DECODER_INIT_REPLY	0xb000
#define VCU_DECODER_DEINIT_REPLY	0xb003
#define VCU_SUPPORTED_FORMATS	8
#define VCU_FORMAT_COUNT	128
#define VCU_FORMAT_DECODER	0

#define VCU_ALLOC_PGOFF		(0x80000000UL >> PAGE_SHIFT)
#define VCU_COMMIT_PGOFF	(0x88000000UL >> PAGE_SHIFT)
#define VCU_SHARED_SIZE		SZ_512K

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
	unsigned int reply_command;
	u64 decoder_cookie;
	u32 decoder_address;
	int decoder_result;
};

static DEFINE_MUTEX(vcu_lock);
static DEFINE_MUTEX(vcu_decoder_lock);
static struct vcu_session *active_session;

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
	WRITE_ONCE(session->decoder_state, VCU_QUERY_PENDING);
	mutex_unlock(&vcu_lock);
	wake_up_interruptible(&session->requests);

	waited = wait_for_completion_interruptible_timeout(&session->decoder_reply,
							    msecs_to_jiffies(3000));
	mutex_lock(&vcu_lock);
	if (active_session != session || !session->init.ready) {
		ret = -ENODEV;
	} else if (session->decoder_state == VCU_QUERY_DONE ||
		   (waited > 0 && session->decoder_state == VCU_QUERY_FAILED)) {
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
	session = active_session;
	if (!session || session->query_state != VCU_QUERY_DONE) {
		mutex_unlock(&vcu_lock);
		ret = -EAGAIN;
		goto unlock;
	}
	kref_get(&session->ref);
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

	WRITE_ONCE(session->decoder_state, VCU_QUERY_DONE);
	complete(&session->decoder_reply);
	ret = 0;

unlock:
	mutex_unlock(&vcu_lock);
	return ret;
}

static int vcu_set_object(struct vcu_session *session, void __user *arg)
{
	struct vcu_message message;
	struct vcu_init init;
	unsigned int i;

	if (copy_from_user(&message, arg, sizeof(message)))
		return -EFAULT;
	if (message.len > sizeof(message.payload))
		return -EINVAL;
	if (message.id == VCU_DECODER_COMMON)
		return vcu_receive_formats(session, &message);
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
		session->format_count = 0;
	} else if (!session->init.ready && session->committed_size) {
		WRITE_ONCE(session->query_state, VCU_QUERY_PENDING);
		wake_up_interruptible(&session->requests);
	}
	session->init = init;
	mutex_unlock(&vcu_lock);
	return 0;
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

static int vcu_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct vcu_session *session = file->private_data;
	size_t len = vma->vm_end - vma->vm_start;
	int ret;

	if (file != session->control_file)
		return -EOPNOTSUPP;
	if (vma->vm_pgoff != VCU_ALLOC_PGOFF && vma->vm_pgoff != VCU_COMMIT_PGOFF)
		return -EINVAL;
	if (len > VCU_SHARED_SIZE)
		return -EINVAL;
	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;

	vm_flags_clear(vma, VM_MAYEXEC);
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
