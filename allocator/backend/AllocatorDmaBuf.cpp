/*
 * SPDX-FileCopyrightText: Copyright 2026 Valentin Liu (LIU, YUANCHEN) <valentinliu@icloud.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <drm/android/gralloc_handle.h>
#include <errno.h>
#include <hardware/gralloc.h>
#include <string.h>
#include <system/graphics.h>
#include <BufferAllocator/BufferAllocator.h>

#include <atomic>
#include <mutex>
#include <new>

#include <gralloc_generic_format.h>

#define LOG_TAG "AllocatorDmaBuf"
#include <log.h>

#include "AllocatorDmaBuf.hpp"

namespace {

typedef struct dmabuf_layout {
	size_t stride;           /* byte stride of the first plane */
	size_t size;             /* total size of the single DMA-BUF */
	uint8_t bytes_per_pixel; /* bytes per pixel of the first plane */
	uint8_t bpp;             /* average bits per pixel of all planes */
	uint8_t vertical_subsampling;
} dmabuf_layout_t;

/*
 * Compute the first-plane byte stride and the total size of a single
 * contiguous DMA-BUF that stores every plane of a @width x @height buffer.
 *
 * The size is scaled by the average bits per pixel of the format: NV12/NV21/
 * YV12 need 12/8 = 1.5x of the luma plane, P010 needs 24/8 = 3x, and packed
 * formats need exactly stride * height. For vertically subsampled formats an
 * odd height is rounded up so the last chroma row is covered.
 *
 * Returns false when the format is unknown.
 */
bool dmabuf_get_layout(const uint32_t gbm_format, const int32_t width, const int32_t height,
		       dmabuf_layout_t *out)
{
	uint8_t bpp;
	uint8_t bytes_per_pixel;
	uint8_t vertical_subsampling;

	if (!out || width <= 0 || height <= 0)
		return false;

	switch (gbm_format) {
	case GBM_FORMAT_NV12:
	case GBM_FORMAT_NV21:
	case GBM_FORMAT_YVU420:
	case GBM_FORMAT_EXT_YUV420_FLEXIBLE:
		bpp = 12;
		bytes_per_pixel = 1;
		vertical_subsampling = 2;
		break;
	case GBM_FORMAT_NV16:
		bpp = 16;
		bytes_per_pixel = 1;
		vertical_subsampling = 1;
		break;
	case __gbm_fourcc_code('P', '0', '1', '0'): /* HAL_PIXEL_FORMAT_YCBCR_P010 */
		bpp = 24;
		bytes_per_pixel = 2;
		vertical_subsampling = 2;
		break;
	default:
		bpp = color_bpp(gbm_format);
		if (!bpp || (bpp % 8))
			return false;
		bytes_per_pixel = bpp / 8;
		vertical_subsampling = 1;
		break;
	}

	/*
	 * Align rows for DMA-BUF importers (GPUs need 16 bytes, display
	 * controllers 64) and keep the alignment an exact multiple of the
	 * pixel size, as the stride is also reported in pixels.
	 */
	size_t alignment = 64;
	while (alignment % bytes_per_pixel)
		alignment += 64;

	const size_t pitch = (size_t) width * bytes_per_pixel;
	const size_t stride = ((pitch + alignment - 1) / alignment) * alignment;
	const size_t rows = (vertical_subsampling > 1)
				  ? (size_t) ALIGN(height, vertical_subsampling)
				  : (size_t) height;

	out->stride = stride;
	out->size = stride * rows * bpp / (8 * bytes_per_pixel);
	out->bytes_per_pixel = bytes_per_pixel;
	out->bpp = bpp;
	out->vertical_subsampling = vertical_subsampling;

	return true;
}

}  // namespace

static std::atomic<class BufferAllocator *> allocator{nullptr};

bool AllocatorBackendDmaBuf::isReady() const
{
	LOG_TRACE();

	class BufferAllocator *current = allocator.load(std::memory_order_acquire);
	if (current == nullptr) {
		LOG_D("No available DMA allocator, is it initialized?");
		return false;
	}

	if (current->GetDmabufHeapList().empty()) {
		LOG_D("No available DMA heap.");
		return false;
	}

	return true;
}

int AllocatorBackendDmaBuf::init()
{
	LOG_TRACE();

	static std::once_flag init_once;
	static int init_result = -ENODEV;

	std::call_once(init_once, [] {
		auto *created = new (std::nothrow) BufferAllocator();
		if (!created) {
			LOG_E("Failed to create the DMA-BUF allocator.");
			init_result = -ENOMEM;
			return;
		}

		const size_t heaps = created->GetDmabufHeapList().size();
		if (heaps == 0) {
			LOG_E("No DMA-BUF heap is available.");
			delete created;
			init_result = -ENODEV;
			return;
		}

		allocator.store(created, std::memory_order_release);
		LOG_I("DMA-BUF allocator initialized (%zu heap(s) available).", heaps);
		init_result = 0;
	});

	return init_result;
}

ndk::ScopedAStatus AllocatorBackendDmaBuf::allocate2(const BufferDescriptorInfo& descriptor, int32_t count,
							 AllocationResult* outResult)
{
	LOG_TRACE();
	LOG_V("count=%d, desc: %s.", count, descriptor.toString().c_str());

	if (count <= 0 || !outResult) {
		LOG_E("Invalid allocation request: count=%d.", count);
		return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
	}

	if (descriptor.width <= 0 || descriptor.height <= 0) {
		LOG_E("Invalid buffer dimensions: %dx%d.",
		      descriptor.width, descriptor.height);
		return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
	}

	if (descriptor.layerCount != 1 || descriptor.reservedSize != 0) {
		LOG_E("Unsupported descriptor: layerCount=%d, reservedSize=%lld.",
		      descriptor.layerCount, static_cast<long long>(descriptor.reservedSize));
		return ToBinderStatus(AllocationError::UNSUPPORTED);
	}

	const uint32_t usage = static_cast<uint32_t>(descriptor.usage);
	if (usage & GRALLOC_USAGE_PROTECTED) {
		LOG_E("Protected buffers are not supported by the DMA-BUF backend.");
		return ToBinderStatus(AllocationError::UNSUPPORTED);
	}

	const bool is_blob = (descriptor.format == PixelFormat::BLOB);
	uint8_t bytes_per_pixel = 1;
	size_t stride = 0;
	size_t buffer_size = 0;
	uint32_t drm_format = 0;

	if (is_blob) {
		/*
		 * A BLOB is a one-dimensional byte buffer: its stride is the
		 * width in bytes and it has exactly one row.
		 */
		if (descriptor.height != 1) {
			LOG_E("Invalid BLOB descriptor: height must be 1, got %d.",
			      descriptor.height);
			return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
		}
		stride = static_cast<size_t>(descriptor.width);
		buffer_size = stride;
	} else {
		dmabuf_layout_t layout = {};

		drm_format = color_fmt_a2g(static_cast<uint32_t>(descriptor.format));
		if (!dmabuf_get_layout(drm_format, descriptor.width, descriptor.height, &layout)) {
			LOG_E("Unsupported or unknown Android HAL format %u!",
			      static_cast<uint32_t>(descriptor.format));
			return ToBinderStatus(AllocationError::UNSUPPORTED);
		}
		stride = layout.stride;
		buffer_size = layout.size;
		bytes_per_pixel = layout.bytes_per_pixel;
	}

	LOG_D("new buffer allocating request: %dx%d, %s, stride=%zu bytes, size=%zu bytes.",
	      descriptor.width, descriptor.height,
	      is_blob ? "HAL_PIXEL_FORMAT_BLOB" : color_fmt_getname(drm_format, true),
	      stride, buffer_size);

	std::vector<native_handle_t *> handles;
	handles.resize(count, nullptr);

	auto releaseHandles = [&handles](const int32_t n) {
		for (int32_t i = 0; i < n; i++) {
			if (!handles[i])
				continue;
			native_handle_close(handles[i]);
			native_handle_delete(handles[i]);
		}
	};

	class BufferAllocator *current = allocator.load(std::memory_order_acquire);
	if (!current) {
		LOG_E("DMA-BUF allocator is not initialized.");
		return ToBinderStatus(AllocationError::NO_RESOURCES);
	}

	for (int32_t i = 0; i < count; i++) {
		native_handle_t *handle = gralloc_handle_create(descriptor.width, descriptor.height,
								static_cast<int32_t>(descriptor.format),
								static_cast<int32_t>(descriptor.usage));
		if (!handle) {
			LOG_E("gralloc_handle_create() failed (index=%d).", i);
			releaseHandles(i);
			return ToBinderStatus(AllocationError::NO_RESOURCES);
		}
		int fd = current->AllocSystem(true, buffer_size);
		if (fd < 0) {
			LOG_E("Allocation from the system heap failed (ret=%d, size=%zu): %s",
			      fd, buffer_size, strerror(errno));
			native_handle_delete(handle);
			releaseHandles(i);
			return ToBinderStatus(AllocationError::NO_RESOURCES);
		}
		gralloc_handle(handle)->prime_fd = fd;
		gralloc_handle(handle)->stride = static_cast<uint32_t>(stride);
		handles[i] = handle;
		LOG_V("allocated handle #%d/%d at %p (fd=%d).", i, count, handle, fd);
	}

	LOG_D("allocated %d buffer(s), stride=%zu bytes (pixel stride=%zu).",
	      count, stride, stride / bytes_per_pixel);

	outResult->buffers.resize(count);
	for (int32_t i = 0; i < count; i++) {
		if (!handles[i])
			continue;
		auto handle = handles[i];
		outResult->buffers[i] = ::android::dupToAidl(handle);
		LOG_D("Copy handle from %p to %p (index: %d).",
		      handle, (void *) &outResult->buffers[i], i);
		// Release buffer and handle
		native_handle_close(handle);
		native_handle_delete(handle);
	}
	outResult->stride = static_cast<int32_t>(stride / bytes_per_pixel);

	return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus AllocatorBackendDmaBuf::isSupported(const BufferDescriptorInfo& descriptor, bool* outResult)
{
	LOG_TRACE();
	LOG_V("Descriptor: %s.", descriptor.toString().c_str());

	*outResult = false;

	if (descriptor.width <= 0 || descriptor.height <= 0) {
		LOG_V("Not supported (invalid dimensions %dx%d).",
		      descriptor.width, descriptor.height);
		return ndk::ScopedAStatus::ok();
	}

	if (descriptor.layerCount != 1 || descriptor.reservedSize != 0) {
		LOG_V("Not supported (layerCount=%d, reservedSize=%lld).",
		      descriptor.layerCount, static_cast<long long>(descriptor.reservedSize));
		return ndk::ScopedAStatus::ok();
	}

	const uint32_t usage = static_cast<uint32_t>(descriptor.usage);
	if (usage & GRALLOC_USAGE_PROTECTED) {
		LOG_V("Not supported (protected usage).");
		return ndk::ScopedAStatus::ok();
	}

	if (descriptor.format == PixelFormat::BLOB) {
		*outResult = (descriptor.height == 1);
		LOG_V("1D BLOB supported=%d.", *outResult);
		return ndk::ScopedAStatus::ok();
	}

	dmabuf_layout_t layout = {};
	const uint32_t drm_format = color_fmt_a2g(static_cast<uint32_t>(descriptor.format));
	if (!dmabuf_get_layout(drm_format, descriptor.width, descriptor.height, &layout)) {
		LOG_V("Not supported (unknown Android HAL format %u).",
		      static_cast<uint32_t>(descriptor.format));
		return ndk::ScopedAStatus::ok();
	}

	if (usage & (GRALLOC_USAGE_HW_VIDEO_ENCODER | GRALLOC_USAGE_HW_IMAGE_ENCODER)) {
		*outResult = true;
		LOG_V("Supported (hardware encoder usage).");
		return ndk::ScopedAStatus::ok();
	}

	if (usage & (GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN)) {
		*outResult = true;
		LOG_V("Supported (software access usage).");
		return ndk::ScopedAStatus::ok();
	}

	LOG_V("Not supported.");
	return ndk::ScopedAStatus::ok();
}