/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BEGONIA_H264_H
#define BEGONIA_H264_H

#include <linux/types.h>

#define BEGONIA_FRAME_SLOTS 64

struct dma_buf;
struct device;
struct vcu_session;

struct begonia_h264_buffer {
	struct dma_buf *dmabuf;
	dma_addr_t iova;
};

struct begonia_h264_picture {
	u32 width;
	u32 height;
	u32 stride;
	u32 aligned_height;
	u32 planes[2];
	u32 fourcc;
	u32 dpb;
};

struct begonia_h264_frames {
	u8 display[BEGONIA_FRAME_SLOTS];
	unsigned int display_count;
	u64 release;
};

struct vcu_session *begonia_h264_open(void);
int begonia_h264_close(struct vcu_session *session);
int begonia_h264_drain(struct vcu_session *session, struct begonia_h264_frames *frames);
int begonia_h264_submit(struct vcu_session *session,
			const struct begonia_h264_buffer *input, u32 bytes,
			const struct begonia_h264_buffer *capture, u32 y_size,
			unsigned int slot, u64 timestamp,
			struct begonia_h264_picture *picture,
			struct begonia_h264_frames *frames);
int begonia_h264_alloc(struct device *dev, size_t size, struct begonia_h264_buffer *buffer);
int begonia_h264_write(const struct begonia_h264_buffer *buffer, const void *src, size_t bytes);
int begonia_h264_read(const struct begonia_h264_buffer *buffer,
		     const struct begonia_h264_picture *picture, void *y, void *c, bool tiled);

#endif
