/*
 * Copyright (C) 2010-2011 Chia-I Wu <olvaffe@gmail.com>
 * Copyright (C) 2010-2011 LunarG Inc.
 * Copyright (C) 2016 Linaro, Ltd., Rob Herring <robh@kernel.org>
 * Copyright (C) 2018 Collabora, Robert Foss <robert.foss@collabora.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#ifndef __ANDROID_GRALLOC_HANDLE_H__
#define __ANDROID_GRALLOC_HANDLE_H__

#include <cutils/native_handle.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

/* support users of drm_gralloc/gbm_gralloc */
#define gralloc_gbm_handle_t gralloc_handle_t
#define gralloc_drm_handle_t gralloc_handle_t

struct gralloc_handle_t {
	native_handle_t base;

	/* dma-buf file descriptor
	 * Must be located first since, native_handle_t is allocated
	 * using native_handle_create(), which allocates space for
	 * sizeof(native_handle_t) + sizeof(int) * (numFds + numInts)
	 * numFds = GRALLOC_HANDLE_NUM_FDS
	 * numInts = GRALLOC_HANDLE_NUM_INTS
	 * Where numFds represents the number of FDs and
	 * numInts represents the space needed for the
	 * remainder of this struct.
	 * And the FDs are expected to be found first following
	 * native_handle_t.
	 */
	int prime_fd;

	/* api variables */
	uint32_t magic; /* differentiate between allocator impls */
	uint32_t version; /* api version */

	uint32_t width; /* width of buffer in pixels */
	uint32_t height; /* height of buffer in pixels */
	uint32_t format; /* pixel format (Android) */
	uint32_t usage; /* android libhardware usage flags */

	uint32_t stride; /* the stride in bytes */
	int data_owner; /* owner of data (for validation) */
	uint64_t modifier __attribute__((aligned(8))); /* buffer modifiers */

	union {
		void *data; /* pointer to struct gralloc_gbm_bo_t */
		uint64_t reserved;
	} __attribute__((aligned(8)));
};

#define GRALLOC_HANDLE_VERSION 4
#define GRALLOC_HANDLE_MAGIC 0x60585350
#define GRALLOC_HANDLE_NUM_FDS 1
#define GRALLOC_HANDLE_NUM_INTS (	\
	((sizeof(struct gralloc_handle_t) - sizeof(native_handle_t))/sizeof(int))	\
	 - GRALLOC_HANDLE_NUM_FDS)

static inline struct gralloc_handle_t *gralloc_handle(buffer_handle_t handle)
{
	return (struct gralloc_handle_t *)handle;
}

/**
 * Create a buffer handle.
 */
static inline native_handle_t *gralloc_handle_create(int32_t width,
                                                     int32_t height,
                                                     int32_t hal_format,
                                                     int32_t usage)
{
	struct gralloc_handle_t *handle;
	native_handle_t *nhandle = native_handle_create(GRALLOC_HANDLE_NUM_FDS,
							GRALLOC_HANDLE_NUM_INTS);

	if (!nhandle)
		return nullptr;

	handle = gralloc_handle(nhandle);
	handle->magic = GRALLOC_HANDLE_MAGIC;
	handle->version = GRALLOC_HANDLE_VERSION;
	handle->width = width;
	handle->height = height;
	handle->format = hal_format;
	handle->usage = usage;
	handle->prime_fd = -1;
	handle->data_owner = 0;
	handle->modifier = 0;
	handle->data = nullptr;

	return nhandle;
}

/*
 * Multi-view buffers (IAllocator V3 / IMapper V6).
 *
 * A multi-view handle groups two or more single-view buffers in one
 * native_handle_t. The file descriptors come first, as usual, followed by one
 * gralloc_multiview_meta in the integer region. The FDs are owned by the
 * multi-view handle; the metadata describes the geometry shared by every view.
 */
#define GRALLOC_MULTIVIEW_MAGIC 0x4d564844u /* "MVHD" */
#define GRALLOC_MULTIVIEW_VERSION 1
#define GRALLOC_MULTIVIEW_MAX_VIEWS 8u
#define GRALLOC_MULTIVIEW_NUM_INTS 16

struct gralloc_multiview_meta {
	uint32_t magic;
	uint32_t version;
	uint32_t view_count;
	uint32_t base_view;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t usage;
	uint32_t stride; /* byte stride of a single view */
	uint32_t modifier_lo;
	uint32_t modifier_hi;
	uint32_t data_owner;
	uint32_t layer_count;
	uint32_t reserved[3];
};

static inline const struct gralloc_multiview_meta *
gralloc_handle_get_multiview_meta_const(const native_handle_t *handle)
{
	if (!handle || handle->numFds < 2 ||
	    handle->numInts < GRALLOC_MULTIVIEW_NUM_INTS)
		return nullptr;

	return (const struct gralloc_multiview_meta *)(handle->data + handle->numFds);
}

static inline struct gralloc_multiview_meta *
gralloc_handle_get_multiview_meta(native_handle_t *handle)
{
	if (!handle || handle->numFds < 2 ||
	    handle->numInts < GRALLOC_MULTIVIEW_NUM_INTS)
		return nullptr;

	return (struct gralloc_multiview_meta *)(handle->data + handle->numFds);
}

static inline bool gralloc_handle_is_multiview(const native_handle_t *handle)
{
	const struct gralloc_multiview_meta *meta =
		gralloc_handle_get_multiview_meta_const(handle);

	return meta && meta->magic == GRALLOC_MULTIVIEW_MAGIC &&
	       meta->version == GRALLOC_MULTIVIEW_VERSION &&
	       meta->view_count >= 2 && meta->view_count <= GRALLOC_MULTIVIEW_MAX_VIEWS &&
	       meta->view_count == (uint32_t)handle->numFds &&
	       meta->base_view < meta->view_count;
}

/**
 * Create a multi-view handle from @view_count single-view handles.
 *
 * The file descriptors of the view handles are duplicated; ownership of the
 * view handles is left to the caller.
 */
static inline native_handle_t *gralloc_multiview_handle_create(native_handle_t *const *views,
                                                               uint32_t view_count,
                                                               uint32_t base_view)
{
	if (!views || view_count < 2 || view_count > GRALLOC_MULTIVIEW_MAX_VIEWS ||
	    base_view >= view_count)
		return nullptr;

	const struct gralloc_handle_t *first = gralloc_handle(views[0]);
	if (!first || first->magic != GRALLOC_HANDLE_MAGIC ||
	    first->version != GRALLOC_HANDLE_VERSION)
		return nullptr;

	native_handle_t *handle =
		native_handle_create((int)view_count, GRALLOC_MULTIVIEW_NUM_INTS);
	if (!handle)
		return nullptr;

	for (uint32_t i = 0; i < view_count; i++) {
		const struct gralloc_handle_t *view = gralloc_handle(views[i]);
		int fd;

		if (!view || views[i]->numFds != GRALLOC_HANDLE_NUM_FDS ||
		    view->magic != GRALLOC_HANDLE_MAGIC ||
		    view->version != GRALLOC_HANDLE_VERSION || view->prime_fd < 0) {
			handle->numFds = (int)i;
			goto fail;
		}

		fd = dup(view->prime_fd);
		if (fd < 0) {
			handle->numFds = (int)i;
			goto fail;
		}
		handle->data[i] = fd;
	}

	{
		struct gralloc_multiview_meta *meta =
			gralloc_handle_get_multiview_meta(handle);

		meta->magic = GRALLOC_MULTIVIEW_MAGIC;
		meta->version = GRALLOC_MULTIVIEW_VERSION;
		meta->view_count = view_count;
		meta->base_view = base_view;
		meta->width = first->width;
		meta->height = first->height;
		meta->format = first->format;
		meta->usage = first->usage;
		meta->stride = first->stride;
		meta->modifier_lo = (uint32_t)first->modifier;
		meta->modifier_hi = (uint32_t)(first->modifier >> 32);
		meta->data_owner = (uint32_t)first->data_owner;
		meta->layer_count = 1;
		meta->reserved[0] = 0;
		meta->reserved[1] = 0;
		meta->reserved[2] = 0;
	}

	return handle;

fail:
	native_handle_close(handle);
	native_handle_delete(handle);
	return nullptr;
}

/**
 * Fill @out with the single-view handle metadata of a multi-view handle.
 *
 * The caller owns @fd; this helper only copies it into the handle description.
 */
static inline void gralloc_multiview_fill_view(const native_handle_t *handle, int fd,
                                               struct gralloc_handle_t *out)
{
	const struct gralloc_multiview_meta *meta =
		gralloc_handle_get_multiview_meta_const(handle);

	if (!out)
		return;

	memset(out, 0, sizeof(*out));
	out->base.version = sizeof(native_handle_t);
	out->base.numFds = GRALLOC_HANDLE_NUM_FDS;
	out->base.numInts = GRALLOC_HANDLE_NUM_INTS;
	out->prime_fd = fd;
	out->magic = GRALLOC_HANDLE_MAGIC;
	out->version = GRALLOC_HANDLE_VERSION;
	out->data_owner = 0;

	if (!meta || !gralloc_handle_is_multiview(handle))
		return;

	out->width = meta->width;
	out->height = meta->height;
	out->format = meta->format;
	out->usage = meta->usage;
	out->stride = meta->stride;
	out->data_owner = (int)meta->data_owner;
	out->modifier = ((uint64_t)meta->modifier_hi << 32) | meta->modifier_lo;
}

#endif
