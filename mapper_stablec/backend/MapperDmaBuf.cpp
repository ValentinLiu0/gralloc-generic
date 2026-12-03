/*
 * SPDX-FileCopyrightText: Copyright 2026 Valentin Liu (LIU, YUANCHEN) <valentinliu@icloud.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <aidl/android/hardware/graphics/common/StandardMetadataType.h>
#include <drm/android/gralloc_handle.h>
#include <errno.h>
#include <gralloc_generic.h>
#include <hardware/gralloc.h>
#include <string.h>
#include <sys/mman.h>
#include <BufferAllocator/BufferAllocator.h>

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <new>

#include <gralloc_generic_format.h>

#define LOG_TAG "MapperDmaBuf"
#include <log.h>

#include "MapperDmaBuf.hpp"
#include "../MapperPlaneLayouts.hpp"

#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif

using namespace ::android::hardware::graphics::mapper;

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

typedef struct dma_buffer_info {
	int prime_fd;
	void *buffer_id;
	int32_t width;
	int32_t height;
	int32_t format;
	int32_t android_format;
	int64_t usage;
	uint32_t stride;
	uint32_t android_stride;
	size_t size;
	void *mapped;
	int lock_count;

	bool is_protected;
	buffer_metadata_t metadata;
} dma_buffer_info_t, buffer_info_t;

static std::atomic<class BufferAllocator *> allocator{nullptr};
static std::unordered_map<int, buffer_info_t *> importedBufferTable;
static std::shared_mutex g_buffer_table_mutex;

bool MapperBackendDmaBuf::isReady() const
{
	LOG_TRACE();

	/*
	 * init() only publishes the allocator after it has found at least one
	 * heap, and GetDmabufHeapList() scans /dev/dma_heap, so avoid repeating
	 * that scan on every request.
	 */
	return allocator.load(std::memory_order_acquire) != nullptr;
}

int MapperBackendDmaBuf::init()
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

inline buffer_info_t *buffer_info_create(const gralloc_handle_t *handle)
{
	if (!handle) {
		LOG_E("invalid handle.");
		return nullptr;
	}

	buffer_info_t *bi = (buffer_info_t *) calloc(1, sizeof(buffer_info_t));
	if (!bi) {
		LOG_E("no memory.");
		return nullptr;
	}

	bi->prime_fd = handle->prime_fd;
	bi->buffer_id = (void *) handle;
	bi->width = handle->width;
	bi->height = handle->height;
	bi->format = color_fmt_a2g(handle->format);
	bi->android_format = handle->format;
	bi->usage = handle->usage;

	const bool is_blob = (handle->format == HAL_PIXEL_FORMAT_BLOB);
	uint8_t bytes_per_pixel = 1;
	size_t stride = handle->stride;

	if (is_blob) {
		/* A BLOB is one row of bytes, so its stride is its size. */
		if (handle->height != 1) {
			LOG_E("invalid BLOB dimensions: %ux%u.",
			      handle->width, handle->height);
			free(bi);
			return nullptr;
		}
		if (!stride)
			stride = handle->width;
		bi->size = stride;
	} else {
		dmabuf_layout_t layout = {};

		if (!dmabuf_get_layout(bi->format, static_cast<int32_t>(handle->width),
				       static_cast<int32_t>(handle->height), &layout)) {
			LOG_E("unsupported Android HAL format %u (gbm fmt=0x%x).",
			      handle->format, static_cast<uint32_t>(bi->format));
			free(bi);
			return nullptr;
		}

		/* A handle from another allocator may carry a different stride. */
		stride = handle->stride ? (size_t) handle->stride : layout.stride;
		bytes_per_pixel = layout.bytes_per_pixel;
		if (stride % bytes_per_pixel) {
			LOG_E("stride %zu is not a multiple of the %u-byte pixel size.",
			      stride, bytes_per_pixel);
			free(bi);
			return nullptr;
		}

		const size_t rows = (layout.vertical_subsampling > 1)
					  ? (size_t) ALIGN(handle->height,
							   layout.vertical_subsampling)
					  : (size_t) handle->height;
		bi->size = stride / bytes_per_pixel * rows * layout.bpp / 8;
		if (!bi->size) {
			LOG_E("invalid buffer geometry: %ux%u, gbm fmt=0x%x.",
			      handle->width, handle->height, static_cast<uint32_t>(bi->format));
			free(bi);
			return nullptr;
		}
	}

	bi->stride = static_cast<uint32_t>(stride);
	bi->android_stride = static_cast<uint32_t>(stride / bytes_per_pixel);
	
	if (handle->usage & GRALLOC_USAGE_PROTECTED)
		bi->is_protected = true;

	LOG_V("handle=%p, fd=%d, %dx%d, hal fmt=%d, gbm fmt=0x%x, usage=0x%llx, "
	      "stride=%u bytes (%u px), size=%zu bytes.",
	      handle, bi->prime_fd, bi->width, bi->height, bi->android_format,
	      (uint32_t) bi->format, (unsigned long long) bi->usage, bi->stride,
	      bi->android_stride, bi->size);

	return bi;
}

int MapperBackendDmaBuf::importBuffer(const native_handle_t* _Nonnull handle)
{
	LOG_TRACE();

	gralloc_handle_t *ghandle = gralloc_handle(handle);
	if (!ghandle) {
		LOG_E("Failed to get gralloc handle!");
		return -EINVAL;
	}
	buffer_info_t *bi = buffer_info_create(ghandle);
	if (!bi) {
		LOG_E("Failed to create buffer info!");
		return -EINVAL;
	}

	std::unique_lock<std::shared_mutex> lock(g_buffer_table_mutex);
	const auto result = importedBufferTable.emplace(bi->prime_fd, bi);
	if (!result.second) {
		LOG_E("fd=%d is already imported, refusing duplicate.", bi->prime_fd);
		free(bi);
		return -EEXIST;
	}

	LOG_D("imported buffer (handle=%p, fd=%d): %ux%u, hal fmt=%u, usage=0x%x, stride=%u",
	      handle, ghandle->prime_fd, ghandle->width, ghandle->height,
	      ghandle->format, ghandle->usage, ghandle->stride);
	return 0;
}

int MapperBackendDmaBuf::freeBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();

	gralloc_handle_t *ghandle = gralloc_handle(buffer);
	if (!ghandle) {
		LOG_E("Failed to get gralloc handle!");
		return -EINVAL;
	}

	const int fd = ghandle->prime_fd;
	buffer_info_t *bi = nullptr;
	{
		std::unique_lock<std::shared_mutex> lock(g_buffer_table_mutex);
		auto it = importedBufferTable.find(fd);
		if (it != importedBufferTable.end()) {
			bi = it->second;
			importedBufferTable.erase(it);
		}
	}
	if (!bi) {
		LOG_E("no managed buffer for fd=%d, handle=%p.", fd, buffer);
		return -EINVAL;
	}

	if (bi->mapped) {
		munmap(bi->mapped, bi->size);
		bi->mapped = nullptr;
	}
	free(bi->metadata.smpte2086);
	free(bi->metadata.cta861_3);
	free(bi->metadata.smpte2094_50);
	free(bi);

	LOG_D("freed buffer (handle=%p, fd=%d)", buffer, fd);
	return 0;
}

int MapperBackendDmaBuf::lock(buffer_handle_t _Nonnull buffer, uint64_t cpuUsage, ARect accessRegion,
				  int acquireFence, void* _Nullable* _Nonnull outData)
{
	LOG_TRACE();

	gralloc_handle_t *ghandle = gralloc_handle(buffer);
	if (!ghandle) {
		LOG_E("Failed to get gralloc handle!");
		return -EINVAL;
	}
	LOG_V("buffer=%p, fd=%d, cpuUsage=0x%llx, region=[%d,%d,%d,%d], acquireFence=%d.",
	      buffer, ghandle->prime_fd, (unsigned long long) cpuUsage,
	      accessRegion.left, accessRegion.top, accessRegion.right, accessRegion.bottom,
	      acquireFence);

	buffer_info_t *bi = nullptr;
	{
		std::unique_lock<std::shared_mutex> lock(g_buffer_table_mutex);
		auto it = importedBufferTable.find(ghandle->prime_fd);
		if (it != importedBufferTable.end()) {
			bi = it->second;
		}
	}
	if (!bi) {
		LOG_E("no managed buffer for fd=%d, handle=%p.", ghandle->prime_fd, buffer);
		return -EINVAL;
	}

	/* Framebuffer must NOT be locked */
	if (cpuUsage & GRALLOC_USAGE_HW_FB) {
		LOG_W("The framebuffer shouldn't be locked!");
		return -EINVAL;
	}

	if (bi->is_protected) {
		LOG_E("CPU access to a protected buffer is not allowed (fd=%d).", bi->prime_fd);
		return -EACCES;
	}

	if (!bi->mapped) {
		void *p = mmap(nullptr, bi->size, PROT_READ | PROT_WRITE, MAP_SHARED, bi->prime_fd, 0);
		if (p == MAP_FAILED) {
			LOG_E("mmap failed for fd=%d (size=%zu): %s", bi->prime_fd, bi->size,
			      strerror(errno));
			return -errno;
		}
		bi->mapped = p;
		LOG_V("mapped DMA-BUF fd=%d at %p (size=%zu).", bi->prime_fd, p, bi->size);
	}

	bool cpu_read = false;
	bool cpu_write = false;
	if (cpuUsage & GRALLOC_USAGE_SW_READ_OFTEN || cpuUsage & GRALLOC_USAGE_SW_READ_RARELY)
		cpu_read = true;
	if (cpuUsage & GRALLOC_USAGE_SW_WRITE_OFTEN || cpuUsage & GRALLOC_USAGE_SW_WRITE_RARELY)
		cpu_write = true;
	
	SyncType syncType = SyncType::kSyncReadWrite;
	if (cpu_read && cpu_write)
		syncType = SyncType::kSyncReadWrite;
	else if (cpu_read)
		syncType = SyncType::kSyncRead;
	else if (cpu_write)
		syncType = SyncType::kSyncWrite;
	else
		LOG_W("Unknown CPU usage for locking buffer, use RW by default.");

	if (bi->lock_count == 0) {
		LOG_V("cpu sync start (fd=%d, syncType=%d), outData=%p.",
		      ghandle->prime_fd, static_cast<int>(syncType), bi->mapped);
		allocator.load(std::memory_order_acquire)->CpuSyncStart(ghandle->prime_fd, syncType);
	}
	bi->lock_count++;
	*outData = bi->mapped;

	return 0;
}

int MapperBackendDmaBuf::unlock(buffer_handle_t _Nonnull buffer, int* _Nonnull releaseFence)
{
	LOG_TRACE();

	gralloc_handle_t *ghandle = gralloc_handle(buffer);
	if (!ghandle) {
		LOG_E("Failed to get gralloc handle!");
		return -EINVAL;
	}
	LOG_V("buffer=%p, fd=%d.", buffer, ghandle->prime_fd);

	/* Framebuffer must NOT be locked */
	if (ghandle->usage & GRALLOC_USAGE_HW_FB) {
		LOG_W("The framebuffer shouldn't be locked!");
		return -EINVAL;
	}

	bool cpu_read = false;
	bool cpu_write = false;
	if (ghandle->usage & GRALLOC_USAGE_SW_READ_OFTEN || ghandle->usage & GRALLOC_USAGE_SW_READ_RARELY)
		cpu_read = true;
	if (ghandle->usage & GRALLOC_USAGE_SW_WRITE_OFTEN || ghandle->usage & GRALLOC_USAGE_SW_WRITE_RARELY)
		cpu_write = true;
	
	SyncType syncType = SyncType::kSyncReadWrite;
	if (cpu_read && cpu_write)
		syncType = SyncType::kSyncReadWrite;
	else if (cpu_read)
		syncType = SyncType::kSyncRead;
	else if (cpu_write)
		syncType = SyncType::kSyncWrite;
	else
		LOG_W("Unknown CPU usage for locking buffer, use RW by default.");

	buffer_info_t *bi = nullptr;
	{
		std::unique_lock<std::shared_mutex> lock(g_buffer_table_mutex);
		auto it = importedBufferTable.find(ghandle->prime_fd);
		if (it != importedBufferTable.end()) {
			bi = it->second;
		}
	}
	if (!bi) {
		LOG_E("no managed buffer for fd=%d, handle=%p.", ghandle->prime_fd, buffer);
		return -EINVAL;
	}

	if (bi->lock_count == 0) {
		LOG_W("Trying to unlock an already unlocked buffer (fd=%d).",
		      ghandle->prime_fd);
		return 0;
	}

	bi->lock_count--;
	if (bi->lock_count == 0) {
		LOG_V("cpu sync end (fd=%d, syncType=%d).",
		      ghandle->prime_fd, static_cast<int>(syncType));
		allocator.load(std::memory_order_acquire)->CpuSyncEnd(ghandle->prime_fd, syncType);
	}

	return 0;
}

int MapperBackendDmaBuf::flushLockedBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();
	LOG_V("buffer=%p (no-op).", buffer);

	return 0;
}

int MapperBackendDmaBuf::rereadLockedBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();
	LOG_V("buffer=%p (no-op).", buffer);

	return 0;
}

template <typename F, StandardMetadataType metadataType>
int32_t queryAndroidBufferMetadata(buffer_handle_t handle, F&& provide,
					     StandardMetadata<metadataType>)
{
	LOG_TRACE();

	gralloc_handle_t *ghandle = gralloc_handle(handle);
	if (!ghandle) {
		LOG_E("Failed to get gralloc handle!");
		return -EINVAL;
	}

	buffer_info_t *info = nullptr;
	{
		std::shared_lock<std::shared_mutex> lock(g_buffer_table_mutex);
		auto it = importedBufferTable.find(ghandle->prime_fd);
		if (it != importedBufferTable.end()) {
			info = it->second;
		}
	}
	if (!info) {
		LOG_E("Failed to get managed buffer.");
		return -EINVAL;
	}

	if constexpr (metadataType == StandardMetadataType::BUFFER_ID) {
		return provide(reinterpret_cast<uint64_t>(info->buffer_id));
	}
	if constexpr (metadataType == StandardMetadataType::NAME) {
		return provide(std::string("dma-buf"));
	}
	if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_MODIFIER) {
		/* The DMA-BUF backend always allocates linear buffers. */
		return provide(static_cast<uint64_t>(0));
	}
	if constexpr (metadataType == StandardMetadataType::WIDTH) {
		return provide(static_cast<int32_t>(info->width));
	}
	if constexpr (metadataType == StandardMetadataType::HEIGHT) {
		return provide(static_cast<int32_t>(info->height));
	}
	if constexpr (metadataType == StandardMetadataType::LAYER_COUNT) {
		return provide(static_cast<int32_t>(1));
	}
	if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_REQUESTED) {
		return provide(static_cast<PixelFormat>(info->android_format));
	}
	if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_FOURCC) {
		return provide(static_cast<uint32_t>(info->format));
	}
	if constexpr (metadataType == StandardMetadataType::USAGE) {
		return provide(static_cast<BufferUsage>(info->usage));
	}
	if constexpr (metadataType == StandardMetadataType::ALLOCATION_SIZE) {
		return provide(static_cast<uint64_t>(info->size));
	}
	if constexpr (metadataType == StandardMetadataType::PROTECTED_CONTENT) {
		return provide(static_cast<bool>(info->is_protected));
	}
	if constexpr (metadataType == StandardMetadataType::COMPRESSION) {
		return provide(android::gralloc4::Compression_None);
	}
	if constexpr (metadataType == StandardMetadataType::INTERLACED) {
		return provide(android::gralloc4::Interlaced_None);
	}
	if constexpr (metadataType == StandardMetadataType::CHROMA_SITING) {
		return provide(android::gralloc4::ChromaSiting_None);
	}
	if constexpr (metadataType == StandardMetadataType::PLANE_LAYOUTS) {
		std::vector<PlaneLayout> planeLayouts;
		if (getPlaneLayouts(info->format, &planeLayouts))
			return AIMAPPER_ERROR_UNSUPPORTED;

		uint64_t offset = 0;
		for (size_t plane = 0; plane < planeLayouts.size(); plane++) {
			PlaneLayout &planeLayout = planeLayouts[plane];
			const uint32_t plane_height = DIV_ROUND_UP(
				static_cast<uint32_t>(info->height),
				planeLayout.verticalSubsampling);

			planeLayout.offsetInBytes = offset;
			planeLayout.strideInBytes = info->stride;
			planeLayout.totalSizeInBytes =
				static_cast<uint64_t>(info->stride) * plane_height;
			planeLayout.widthInSamples = DIV_ROUND_UP(
				static_cast<uint32_t>(info->width),
				planeLayout.horizontalSubsampling);
			planeLayout.heightInSamples = plane_height;
			offset = planeLayout.offsetInBytes + planeLayout.totalSizeInBytes;
		}
		return provide(planeLayouts);
	}
	if constexpr (metadataType == StandardMetadataType::CROP) {
		const uint32_t numPlanes = 1; // FIXME: We only support 1 currently
		std::vector<aidl::android::hardware::graphics::common::Rect> crops;
		for (uint32_t plane = 0; plane < numPlanes; plane++) {
			aidl::android::hardware::graphics::common::Rect crop;
			crop.left = 0;
			crop.top = 0;
			crop.right = info->width;
			crop.bottom = info->height;
			crops.push_back(crop);
		}
		return provide(crops);
	}
	if constexpr (metadataType == StandardMetadataType::STRIDE) {
		return provide(static_cast<int32_t>(info->android_stride));
	}
	if constexpr (metadataType == StandardMetadataType::DATASPACE) {
		return provide(static_cast<Dataspace>(info->metadata.dataspace));
	}
	if constexpr (metadataType == StandardMetadataType::BLEND_MODE) {
		return provide(static_cast<BlendMode>(info->metadata.blend_mode));
	}
	if constexpr (metadataType == StandardMetadataType::SMPTE2086) {
		if (!info->metadata.smpte2086) {
			return provide(std::optional<Smpte2086>{});
		}
		std::optional<Smpte2086> value{std::in_place};
		value->primaryRed = XyColor(info->metadata.smpte2086->primary_red_x,
					    info->metadata.smpte2086->primary_red_y);
		value->primaryGreen = XyColor(info->metadata.smpte2086->primary_green_x,
					      info->metadata.smpte2086->primary_green_y);
		value->primaryBlue = XyColor(info->metadata.smpte2086->primary_blue_x,
					     info->metadata.smpte2086->primary_blue_y);
		value->whitePoint = XyColor(info->metadata.smpte2086->white_point_x,
					    info->metadata.smpte2086->white_point_y);
		value->maxLuminance = info->metadata.smpte2086->max_luminance;
		value->minLuminance = info->metadata.smpte2086->min_luminance;
		return provide(value);
	}
	if constexpr (metadataType == StandardMetadataType::CTA861_3) {
		if (!info->metadata.cta861_3) {
			return provide(std::optional<Cta861_3>{});
		}
		std::optional<Cta861_3> value{std::in_place};
		value->maxContentLightLevel = info->metadata.cta861_3->max_content_light_level;
		value->maxFrameAverageLightLevel = info->metadata.cta861_3->max_frame_average_light_level;
		return provide(value);
	}
	if constexpr (metadataType == StandardMetadataType::SMPTE2094_50) {
		if (info->metadata.smpte2094_50_size > 0 && info->metadata.smpte2094_50) {
			std::vector<uint8_t> data(info->metadata.smpte2094_50,
						  info->metadata.smpte2094_50 +
						  info->metadata.smpte2094_50_size);
			return provide(std::optional<std::vector<uint8_t>>(data));
		}
		return provide(std::optional<std::vector<uint8_t>>{});
	}
	if constexpr (metadataType == StandardMetadataType::SMPTE2094_40 ||
		      metadataType == StandardMetadataType::SMPTE2094_10) {
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	LOG_W("Unknown or unsupported metadata type: %s", toString(metadataType).c_str());
	return AIMAPPER_ERROR_UNSUPPORTED;
}

int MapperBackendDmaBuf::getStandardMetadata(buffer_handle_t _Nonnull buffer,
						 int64_t standardMetadataType,
						 void* _Nullable destBuffer, size_t destBufferSize)
{
	LOG_TRACE();
	LOG_V("buffer=%p, type=%s, dest size=%zu.",
	      buffer, toString(static_cast<StandardMetadataType>(standardMetadataType)).c_str(),
	      destBufferSize);

	auto provider = [&]<StandardMetadataType T>(auto&& provide) -> int32_t {
		return queryAndroidBufferMetadata(buffer, provide, StandardMetadata<T>{});
	};

	int ret = provideStandardMetadata(static_cast<StandardMetadataType>(standardMetadataType),
					  destBuffer, destBufferSize, provider);
	if (ret < 0)
		LOG_D("type %s is not available for buffer %p (%d).",
		      toString(static_cast<StandardMetadataType>(standardMetadataType)).c_str(), buffer, ret);
	return ret;
}

int MapperBackendDmaBuf::setStandardMetadata(buffer_handle_t _Nonnull buffer,
						 int64_t standardMetadataType,
						 buffer_metadata_t* _Nonnull metadata)
{
	LOG_TRACE();
	LOG_V("buffer=%p, type=%s.",
	      buffer, toString(static_cast<StandardMetadataType>(standardMetadataType)).c_str());

	std::unique_lock<std::shared_mutex> lock(g_buffer_table_mutex);
	gralloc_handle_t *ghandle = gralloc_handle(buffer);
	buffer_info_t *bi = nullptr;
	if (ghandle) {
		auto it = importedBufferTable.find(ghandle->prime_fd);
		if (it != importedBufferTable.end())
			bi = it->second;
	}
	if (!bi) {
		LOG_E("no managed buffer for handle %p.", buffer);
		return -EINVAL;
	}

	switch (static_cast<StandardMetadataType>(standardMetadataType)) {
	case StandardMetadataType::DATASPACE:
		bi->metadata.dataspace = metadata->dataspace;
		break;
	case StandardMetadataType::BLEND_MODE:
		bi->metadata.blend_mode = metadata->blend_mode;
		break;
	case StandardMetadataType::SMPTE2086:
		free(bi->metadata.smpte2086);
		bi->metadata.smpte2086 = metadata->smpte2086;
		break;
	case StandardMetadataType::CTA861_3:
		free(bi->metadata.cta861_3);
		bi->metadata.cta861_3 = metadata->cta861_3;
		break;
	case StandardMetadataType::SMPTE2094_50:
		free(bi->metadata.smpte2094_50);
		bi->metadata.smpte2094_50 = metadata->smpte2094_50;
		bi->metadata.smpte2094_50_size = metadata->smpte2094_50_size;
		break;
	default:
		LOG_D("Metadata type %s cannot be set on a DMA-BUF buffer.",
		      toString(static_cast<StandardMetadataType>(standardMetadataType)).c_str());
		return -EOPNOTSUPP;
	}

	return 0;
}
