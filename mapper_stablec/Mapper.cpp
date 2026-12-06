/*
 * SPDX-FileCopyrightText: Copyright 2026 Valentin Liu (LIU, YUANCHEN) <valentinliu@icloud.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "GrallocGenericMapperV6"
#include <log.h>

#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidl/android/hardware/graphics/common/StandardMetadataType.h>
#include <android-base/unique_fd.h>
#include <drm/android/gralloc_handle.h>
#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <android/hardware/graphics/mapper/utils/IMapperProvider.h>
#include <cutils/native_handle.h>
#include <errno.h>
#include <sync/sync.h>
#include <unistd.h>

#include "backend/MapperDmaBuf.hpp"
#include "backend/MapperGrallocGbm.hpp"
#include "MapperBackendImpl.hpp"

#define CHECK_BACKEND(backend)	\
	do {		\
		if ((backend) == nullptr) {	\
			LOG_E("Invalid backend pointer");			\
			return AIMAPPER_ERROR_NO_RESOURCES;		\
		}	\
		if (!(backend)->isReady()) {	\
			if ((backend)->init()) {	\
				LOG_E("Backend initialization failed");	\
				return AIMAPPER_ERROR_NO_RESOURCES;	\
			}	\
		}	\
	} while (0)

using namespace ::android::hardware::graphics::mapper;
using ::aidl::android::hardware::graphics::allocator::BufferDescriptorInfo;
using ::android::base::unique_fd;
using ::gralloc_generic::MapperBackendImpl;

constexpr const char* STANDARD_METADATA_NAME =
        "android.hardware.graphics.common.StandardMetadataType";

inline bool is_standard_metadata(const AIMapper_MetadataType type)
{
	return (strcmp(STANDARD_METADATA_NAME, type.name) == 0);
}

inline bool is_native_handle_valid(const native_handle_t *handle)
{
	if (!handle)
		return false;

	if (gralloc_handle_is_multiview(handle))
		return true;

	if (handle->numFds < GRALLOC_HANDLE_NUM_FDS ||
	    handle->numInts < GRALLOC_HANDLE_NUM_INTS) {
		return false;
	}

	const auto *ghandle = reinterpret_cast<const gralloc_handle_t *>(handle);
	return ghandle->magic == GRALLOC_HANDLE_MAGIC &&
	       ghandle->version == GRALLOC_HANDLE_VERSION;
}

/* Fill a single-view handle description for view @index of @handle. */
static inline bool get_multiview_view_handle(const native_handle_t *handle, uint32_t index,
					     gralloc_handle_t *out)
{
	const auto *meta = gralloc_handle_get_multiview_meta_const(handle);

	if (!meta || index >= meta->view_count || !out)
		return false;

	gralloc_multiview_fill_view(handle, handle->data[index], out);
	return true;
}

/* Release a buffer_metadata_t allocated for setStandardMetadata(). */
static void free_buffer_metadata(buffer_metadata_t *data)
{
	if (!data)
		return;
	free(data->smpte2086);
	free(data->cta861_3);
	free(data->smpte2094_50);
	free(data);
}

/* Wait for the producer fence and always close it. */
static AIMapper_Error consume_acquire_fence(int fence)
{
	if (fence < 0)
		return AIMAPPER_ERROR_NONE;

	const int err = sync_wait(fence, 3000);
	if (err < 0)
		LOG_W("sync_wait() failed for fence %d: %s", fence, strerror(-err));
	close(fence);

	return (err < 0) ? AIMAPPER_ERROR_NO_RESOURCES : AIMAPPER_ERROR_NONE;
}

/* Convert a backend -errno into the stable-C error space. */
static AIMapper_Error backend_error_to_aimapper(int ret)
{
	if (ret >= 0)
		return AIMAPPER_ERROR_NONE;

	switch (-ret) {
	case EINVAL:
	case EACCES:
		return AIMAPPER_ERROR_BAD_VALUE;
	case EBADF:
		return AIMAPPER_ERROR_BAD_BUFFER;
	case EOPNOTSUPP:
		return AIMAPPER_ERROR_UNSUPPORTED;
	case ENOMEM:
	case ENOSPC:
	case ENODEV:
	case EAGAIN:
	default:
		return AIMAPPER_ERROR_NO_RESOURCES;
	}
}

class GrallocGenericMapperV6 final : public vendor::mapper::IMapperV6Impl {
public:
	static const auto version = AIMAPPER_VERSION_6;

	explicit GrallocGenericMapperV6() = default;
	~GrallocGenericMapperV6() = default;

	AIMapper_Error importBuffer(const native_handle_t* _Nonnull handle,
				buffer_handle_t _Nullable* _Nonnull outBufferHandle) override;

	AIMapper_Error freeBuffer(buffer_handle_t _Nonnull buffer) override;

	AIMapper_Error getTransportSize(buffer_handle_t _Nonnull buffer, uint32_t* _Nonnull outNumFds,
					uint32_t* _Nonnull outNumInts) override;

	AIMapper_Error lock(buffer_handle_t _Nonnull buffer, uint64_t cpuUsage, ARect accessRegion,
			int acquireFence, void* _Nullable* _Nonnull outData) override;

	AIMapper_Error unlock(buffer_handle_t _Nonnull buffer, int* _Nonnull releaseFence) override;

	AIMapper_Error flushLockedBuffer(buffer_handle_t _Nonnull buffer) override;

	AIMapper_Error rereadLockedBuffer(buffer_handle_t _Nonnull buffer) override;

	int32_t getMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
			void* _Nonnull outData, size_t outDataSize) override;

	int32_t getStandardMetadata(buffer_handle_t _Nonnull buffer, int64_t standardMetadataType,
				void* _Nonnull outData, size_t outDataSize) override;

	AIMapper_Error setMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
				   const void* _Nonnull metadata, size_t metadataSize) override;

	AIMapper_Error setStandardMetadata(buffer_handle_t _Nonnull buffer,
					   int64_t standardMetadataType, const void* _Nonnull metadata,
					   size_t metadataSize) override;

	AIMapper_Error listSupportedMetadataTypes(
		const AIMapper_MetadataTypeDescription* _Nullable* _Nonnull outDescriptionList,
		size_t* _Nonnull outNumberOfDescriptions) override;

	AIMapper_Error dumpBuffer(buffer_handle_t _Nonnull bufferHandle,
				  AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
				  void* _Null_unspecified context) override;

	AIMapper_Error dumpAllBuffers(AIMapper_BeginDumpBufferCallback _Nonnull beginDumpBufferCallback,
				  AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
				  void* _Null_unspecified context) override;

	AIMapper_Error getReservedRegion(buffer_handle_t _Nonnull buffer,
					 void* _Nullable* _Nonnull outReservedRegion,
					 uint64_t* _Nonnull outReservedSize) override;

	AIMapper_Error getMultiViewInfo(buffer_handle_t _Nonnull buffer,
					const uint32_t* _Nullable* _Nonnull outViewList,
					size_t* _Nonnull outNumberOfViews) override;

	AIMapper_Error getBaseView(buffer_handle_t _Nonnull buffer,
				   uint32_t* _Nonnull outViewIndex) override;

	AIMapper_Error importViewBuffer(buffer_handle_t _Nonnull multiViewHandle,
					uint32_t viewIndex,
					buffer_handle_t _Nullable* _Nonnull outBufferHandle) override;
private:
	AIMapper_Error importMultiView(const native_handle_t* _Nonnull handle,
				       buffer_handle_t _Nullable* _Nonnull outBufferHandle);
	AIMapper_Error freeMultiView(buffer_handle_t _Nonnull buffer);

	/// returns the process-wide Gralloc GBM backend
	MapperBackendImpl *fetchBackendGrallocGbm();
	MapperBackendImpl *fetchBackendDmaBuf();

	MapperBackendImpl *selectBackendByType(const MapperBackendType type);
	/**
	 * Return the backend responsible for the buffer handle, or nullptr when
	 * the handle is invalid. The backend is not cached in the mapper
	 * instance because it is shared by several threads.
	 */
	MapperBackendImpl *selectBackend(buffer_handle_t _Nonnull buffer);
};

MapperBackendImpl *GrallocGenericMapperV6::fetchBackendDmaBuf()
{
	static MapperBackendDmaBuf backend;
	return &backend;
}

MapperBackendImpl *GrallocGenericMapperV6::fetchBackendGrallocGbm()
{
	static MapperBackendGrallocGbm backend;
	return &backend;
}

MapperBackendImpl *GrallocGenericMapperV6::selectBackendByType(const MapperBackendType type)
{
	MapperBackendImpl *backend;
	switch (type) {
	case MapperBackendType::MAPPER_GRALLOC_DMABUF:
		backend = fetchBackendDmaBuf();
		break;
	case MapperBackendType::MAPPER_GRALLOC_GBM:
	default:
		backend = fetchBackendGrallocGbm();
	}
	assert((backend != nullptr));
	return backend;
}

inline bool shouldUseDrmBackend(buffer_handle_t _Nonnull buffer)
{
	const gralloc_handle_t *handle = gralloc_handle(buffer);

	/* Prefer the backend recorded at allocation time. */
	if (handle->data_owner == GRALLOC_GENERIC_BACKEND_DMABUF)
		return true;
	if (handle->data_owner == GRALLOC_GENERIC_BACKEND_GBM)
		return false;

	/*
	 * Linear buffers (1D) should use DMA-BUF.
	 */
	if (handle->format == HAL_PIXEL_FORMAT_BLOB && handle->height == 1)
		return true;

	/*
	 * We currently allocate DMA-BUF buffers for encoders.
	 */
	if (handle->usage & (GRALLOC_USAGE_HW_VIDEO_ENCODER | GRALLOC_USAGE_HW_IMAGE_ENCODER))
		return true;

	return false;
}

MapperBackendImpl *GrallocGenericMapperV6::selectBackend(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();

	if (!is_native_handle_valid(buffer)) {
		LOG_E("invalid buffer handle (%p).", buffer);
		return nullptr;
	}

	if (gralloc_handle_is_multiview(buffer)) {
		const auto *meta = gralloc_handle_get_multiview_meta_const(buffer);
		const MapperBackendType type =
			(meta->data_owner == GRALLOC_GENERIC_BACKEND_DMABUF)
				? MapperBackendType::MAPPER_GRALLOC_DMABUF
				: MapperBackendType::MAPPER_GRALLOC_GBM;

		LOG_V("Selected %s backend for multi-view handle %p (%u views).",
		      type == MapperBackendType::MAPPER_GRALLOC_DMABUF ? "DMA-BUF" : "Gralloc GBM",
		      buffer, meta->view_count);
		return selectBackendByType(type);
	}

	const gralloc_handle_t *handle = gralloc_handle(buffer);
	MapperBackendImpl *backend;

	if (shouldUseDrmBackend(buffer)) {
		LOG_V("Selected DMA-BUF backend for handle %p (fd=%d, format=0x%x, usage=0x%x).",
		      buffer, handle->prime_fd, handle->format, handle->usage);
		backend = selectBackendByType(MapperBackendType::MAPPER_GRALLOC_DMABUF);
	} else {
		/*
		 * The Gralloc GBM backend needs the vendor GBM/DRM driver. Not every
		 * process can load it: system processes such as mediaserver and
		 * media.swcodec have no /vendor/lib64 in their linker namespace, so
		 * gbm_create_device() fails there and every import of a GBM-allocated
		 * buffer is rejected. Linear buffers only need their dma-buf fd, so
		 * map them through the DMA-BUF backend in that case instead of
		 * failing. Tiled buffers cannot be described by it and keep using the
		 * GBM backend.
		 */
		MapperBackendImpl *gbm = selectBackendByType(MapperBackendType::MAPPER_GRALLOC_GBM);
		if (!gbm->isReady() && gbm->init() != 0 && handle->modifier == 0 /* linear */) {
			LOG_W("Gralloc GBM backend is unavailable; mapping handle %p "
			      "(fd=%d, format=0x%x, usage=0x%x) through the DMA-BUF backend.",
			      buffer, handle->prime_fd, handle->format, handle->usage);
			backend = selectBackendByType(MapperBackendType::MAPPER_GRALLOC_DMABUF);
		} else {
			LOG_V("Selected Gralloc GBM backend for handle %p (fd=%d, format=0x%x, usage=0x%x).",
			      buffer, handle->prime_fd, handle->format, handle->usage);
			backend = gbm;
		}
	}

	return backend;
}

AIMapper_Error GrallocGenericMapperV6::importBuffer(const native_handle_t* _Nonnull handle,
						buffer_handle_t _Nullable* _Nonnull outBufferHandle)
{
	LOG_TRACE();
	if (!::is_native_handle_valid(handle)) {
		LOG_E("invalid handle (%p).", handle);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("handle=%p (numFds=%d, numInts=%d).",
	      handle, handle->numFds, handle->numInts);

	if (gralloc_handle_is_multiview(handle))
		return importMultiView(handle, outBufferHandle);

	auto backend = selectBackend(handle);
	CHECK_BACKEND(backend);

	native_handle_t *importedBufferHandle = native_handle_clone(handle);
	if (!importedBufferHandle) {
		LOG_E("native_handle_clone() failed for handle %p.", handle);
		return AIMAPPER_ERROR_NO_RESOURCES;
	}
	LOG_D("Copy handle from %p to %p.", handle, importedBufferHandle);

	const int importResult =
		backend->importBuffer((buffer_handle_t) importedBufferHandle);
	if (importResult != 0) {
		LOG_E("Backend operation failed for handle %p (%d).",
		      importedBufferHandle, importResult);
		native_handle_close(importedBufferHandle);
		native_handle_delete(importedBufferHandle);
		return backend_error_to_aimapper(importResult);
	}

	*outBufferHandle = (buffer_handle_t) importedBufferHandle;
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::freeBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("buffer=%p.", buffer);

	if (gralloc_handle_is_multiview(buffer))
		return freeMultiView(buffer);

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	AIMapper_Error ret = AIMAPPER_ERROR_NONE;
	const int freeResult = backend->freeBuffer(buffer);
	if (freeResult != 0) {
		LOG_E("Backend operation failed for buffer %p (%d).", buffer, freeResult);
		ret = backend_error_to_aimapper(freeResult);
	}

	/*
	 * importBuffer() returns a native_handle_clone() of the caller's handle,
	 * so the clone and its duplicated file descriptors are owned here.
	 */
	native_handle_t *clonedHandle = const_cast<native_handle_t *>(buffer);
	native_handle_close(clonedHandle);
	native_handle_delete(clonedHandle);

	return ret;
}

AIMapper_Error GrallocGenericMapperV6::importMultiView(const native_handle_t* _Nonnull handle,
						      buffer_handle_t _Nullable* _Nonnull outBufferHandle)
{
	const auto *meta = gralloc_handle_get_multiview_meta_const(handle);
	LOG_V("multi-view handle=%p, views=%u.", handle, meta->view_count);

	auto backend = selectBackend(handle);
	CHECK_BACKEND(backend);

	native_handle_t *clonedHandle = native_handle_clone(handle);
	if (!clonedHandle) {
		LOG_E("native_handle_clone() failed for multi-view handle %p.", handle);
		return AIMAPPER_ERROR_NO_RESOURCES;
	}

	for (uint32_t i = 0; i < meta->view_count; i++) {
		gralloc_handle_t view;

		if (!get_multiview_view_handle(clonedHandle, i, &view)) {
			LOG_E("Failed to describe view #%u of handle %p.", i, handle);
			goto fail;
		}

		const int importResult = backend->importBuffer((const native_handle_t *)&view);
		if (importResult != 0) {
			LOG_E("Backend failed to import view #%u of handle %p (%d).",
			      i, handle, importResult);

			while (i > 0) {
				i--;
				if (get_multiview_view_handle(clonedHandle, i, &view))
					backend->freeBuffer((buffer_handle_t)&view);
			}
			goto fail;
		}
	}

	*outBufferHandle = (buffer_handle_t) clonedHandle;
	return AIMAPPER_ERROR_NONE;

fail:
	native_handle_close(clonedHandle);
	native_handle_delete(clonedHandle);
	return AIMAPPER_ERROR_NO_RESOURCES;
}

AIMapper_Error GrallocGenericMapperV6::freeMultiView(buffer_handle_t _Nonnull buffer)
{
	const auto *meta = gralloc_handle_get_multiview_meta_const(buffer);

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	AIMapper_Error ret = AIMAPPER_ERROR_NONE;

	for (uint32_t i = 0; i < meta->view_count; i++) {
		gralloc_handle_t view;

		if (!get_multiview_view_handle(buffer, i, &view)) {
			ret = AIMAPPER_ERROR_BAD_BUFFER;
			break;
		}

		const int freeResult = backend->freeBuffer((buffer_handle_t)&view);
		if (freeResult != 0 && ret == AIMAPPER_ERROR_NONE)
			ret = backend_error_to_aimapper(freeResult);
	}

	native_handle_t *clonedHandle = const_cast<native_handle_t *>(buffer);
	native_handle_close(clonedHandle);
	native_handle_delete(clonedHandle);

	return ret;
}

AIMapper_Error GrallocGenericMapperV6::getTransportSize(buffer_handle_t _Nonnull buffer,
						    uint32_t* _Nonnull outNumFds,
						    uint32_t* _Nonnull outNumInts)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	*outNumFds = buffer->numFds;
	*outNumInts = buffer->numInts;
	LOG_V("buffer=%p, numFds=%u, numInts=%u.",
	      buffer, *outNumFds, *outNumInts);
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::lock(buffer_handle_t _Nonnull buffer, uint64_t cpuUsage, ARect accessRegion,
					int acquireFence, void* _Nullable* _Nonnull outData)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	if (gralloc_handle_is_multiview(buffer)) {
		if (acquireFence >= 0)
			close(acquireFence);
		LOG_D("locking a multi-view handle is unsupported; import a view first.");
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	const AIMapper_Error fenceError = consume_acquire_fence(acquireFence);

	if (cpuUsage == 0) {
		LOG_E("invalid usage.");
		return AIMAPPER_ERROR_BAD_VALUE;
	}
	LOG_V("buffer=%p, cpuUsage=0x%llx, region=[%d,%d,%d,%d], acquireFence=%d.",
	      buffer, (unsigned long long) cpuUsage,
	      accessRegion.left, accessRegion.top, accessRegion.right, accessRegion.bottom,
	      acquireFence);

	if (fenceError != AIMAPPER_ERROR_NONE) {
		return fenceError;
	}

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	const int lockResult = backend->lock(buffer, cpuUsage, accessRegion, -1, outData);
	if (lockResult != 0) {
		LOG_E("Backend operation failed for buffer %p (%d).", buffer, lockResult);
		return backend_error_to_aimapper(lockResult);
	}
	LOG_V("buffer=%p mapped at %p.", buffer, *outData);

	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::unlock(buffer_handle_t _Nonnull buffer, int* _Nonnull releaseFence)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("buffer=%p.", buffer);

	if (gralloc_handle_is_multiview(buffer)) {
		*releaseFence = -1;
		LOG_D("unlocking a multi-view handle is unsupported; import a view first.");
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	/* No backend currently produces a fence; report "no fence" to the caller. */
	*releaseFence = -1;
	const int unlockResult = backend->unlock(buffer, releaseFence);
	if (unlockResult != 0) {
		LOG_E("Backend operation failed for buffer %p (%d).", buffer, unlockResult);
		return backend_error_to_aimapper(unlockResult);
	}

	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::flushLockedBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();
	LOG_V("buffer=%p.", buffer);

	if (gralloc_handle_is_multiview(buffer))
		return AIMAPPER_ERROR_UNSUPPORTED;

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	const int result = backend->flushLockedBuffer(buffer);
	if (result != 0) {
		LOG_E("Backend operation failed for buffer %p (%d).", buffer, result);
		return backend_error_to_aimapper(result);
	}
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::rereadLockedBuffer(buffer_handle_t _Nonnull buffer)
{
	LOG_TRACE();
	LOG_V("buffer=%p.", buffer);

	if (gralloc_handle_is_multiview(buffer))
		return AIMAPPER_ERROR_UNSUPPORTED;

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	const int result = backend->rereadLockedBuffer(buffer);
	if (result != 0) {
		LOG_E("Backend operation failed for buffer %p (%d).", buffer, result);
		return backend_error_to_aimapper(result);
	}
	return AIMAPPER_ERROR_NONE;
}

constexpr AIMapper_MetadataTypeDescription newStandardMetadata(StandardMetadataType type,
							       bool isGettable, bool isSettable)
{
	return {
		{STANDARD_METADATA_NAME, static_cast<int64_t>(type)},
		nullptr,
		isGettable,
		isSettable,
		{0}
	};
}

int32_t GrallocGenericMapperV6::getMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
					void* _Nonnull outData, size_t outDataSize)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("buffer=%p, type=%s, data size=%zu.",
	      buffer, metadataType.name, outDataSize);

	if (gralloc_handle_is_multiview(buffer))
		return -AIMAPPER_ERROR_UNSUPPORTED;

	if (is_standard_metadata(metadataType))
		return getStandardMetadata(buffer, metadataType.value, outData, outDataSize);

	LOG_D("Non-standard metadata (%s) is unsupported.", metadataType.name);
	return AIMAPPER_ERROR_UNSUPPORTED;
}

int32_t GrallocGenericMapperV6::getStandardMetadata(buffer_handle_t _Nonnull buffer, int64_t standardMetadataType,
						    void* _Nonnull outData, size_t outDataSize)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("buffer=%p, type=%lld, data size=%zu.",
	      buffer, static_cast<long long>(standardMetadataType), outDataSize);

	if (gralloc_handle_is_multiview(buffer))
		return -AIMAPPER_ERROR_UNSUPPORTED;

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	int32_t result = backend->getStandardMetadata(buffer, standardMetadataType, outData, outDataSize);
	if (result < 0) {
		LOG_D("backend rejected metadata type %lld for buffer %p (%d).",
		      static_cast<long long>(standardMetadataType), buffer, result);
	}

	return result;
}

AIMapper_Error GrallocGenericMapperV6::setMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
					       const void* _Nonnull metadata, size_t metadataSize)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}
	LOG_V("buffer=%p, type=%s, metadata size=%zu.",
	      buffer, metadataType.name, metadataSize);

	if (gralloc_handle_is_multiview(buffer))
		return AIMAPPER_ERROR_UNSUPPORTED;

	if (is_standard_metadata(metadataType))
		return setStandardMetadata(buffer, metadataType.value, metadata, metadataSize);

	LOG_E("Non-standard metadata (%s) is unsupported!", metadataType.name);
	return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error GrallocGenericMapperV6::setStandardMetadata(buffer_handle_t _Nonnull buffer,
						       int64_t standardMetadataType, const void* _Nonnull metadata,
						       size_t metadataSize)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	if (gralloc_handle_is_multiview(buffer))
		return AIMAPPER_ERROR_UNSUPPORTED;

	auto backend = selectBackend(buffer);
	CHECK_BACKEND(backend);

	StandardMetadataType metadataTypeEnum = static_cast<StandardMetadataType>(standardMetadataType);

	LOG_V("buffer=%p, type=%lld, metadata size=%zu.",
	      buffer, static_cast<long long>(standardMetadataType), metadataSize);

	buffer_metadata_t *data = (buffer_metadata_t *) calloc(1, sizeof(buffer_metadata_t));
	if (!data) {
		LOG_E("no memory");
		return AIMAPPER_ERROR_NO_RESOURCES;
	}

	switch (metadataTypeEnum) {
        case StandardMetadataType::BUFFER_ID:
        case StandardMetadataType::NAME:
        case StandardMetadataType::WIDTH:
        case StandardMetadataType::HEIGHT:
        case StandardMetadataType::LAYER_COUNT:
        case StandardMetadataType::PIXEL_FORMAT_REQUESTED:
        case StandardMetadataType::PIXEL_FORMAT_FOURCC:
        case StandardMetadataType::PIXEL_FORMAT_MODIFIER:
        case StandardMetadataType::USAGE:
        case StandardMetadataType::STRIDE:
		LOG_E("Read-only metadata type (%lld).", static_cast<long long>(standardMetadataType));
		free_buffer_metadata(data);
		return AIMAPPER_ERROR_BAD_VALUE;
	case StandardMetadataType::DATASPACE:
		data->dataspace = static_cast<int32_t>(*(Dataspace *)metadata);
		LOG_V("set DATASPACE to %d, received %d (%s)", data->dataspace,
		      static_cast<int32_t>(*(Dataspace *)metadata),
		      toString(*(Dataspace *)metadata).c_str());
		break;
	case StandardMetadataType::BLEND_MODE:
		data->blend_mode = static_cast<int32_t>(*(BlendMode *)metadata);
		LOG_V("set BLEND_MODE to %d, received %d (%s)", data->blend_mode,
		      static_cast<int32_t>(*(BlendMode *)metadata),
		      toString(*(BlendMode *)metadata).c_str());
		break;
	case StandardMetadataType::SMPTE2086:
		{
			data->smpte2086 = (smpte2086_t *) calloc(1, sizeof(smpte2086_t));
			if (!data->smpte2086) {
				LOG_E("no memory for SMPTE2086 metadata.");
				free_buffer_metadata(data);
				return AIMAPPER_ERROR_NO_RESOURCES;
			}
			const Smpte2086 *smpte2086 = static_cast<const Smpte2086*>(metadata);
			data->smpte2086->primary_red_x = smpte2086->primaryRed.x;
			data->smpte2086->primary_red_y = smpte2086->primaryRed.y;
			data->smpte2086->primary_green_x = smpte2086->primaryGreen.x;
			data->smpte2086->primary_green_y = smpte2086->primaryGreen.y;
			data->smpte2086->primary_blue_x = smpte2086->primaryBlue.x;
			data->smpte2086->primary_blue_y = smpte2086->primaryBlue.y;
			data->smpte2086->white_point_x = smpte2086->whitePoint.x;
			data->smpte2086->white_point_y = smpte2086->whitePoint.y;
			data->smpte2086->max_luminance = smpte2086->maxLuminance;
			data->smpte2086->min_luminance = smpte2086->minLuminance;
			LOG_V("set SMPTE2086 to address %p, received %s", data->smpte2086, smpte2086->toString().c_str());
		}
		break;
	case StandardMetadataType::CTA861_3:
		{
			data->cta861_3 = (cta861_3_t *) calloc(1, sizeof(cta861_3_t));
			if (!data->cta861_3) {
				LOG_E("no memory for CTA861-3 metadata.");
				free_buffer_metadata(data);
				return AIMAPPER_ERROR_NO_RESOURCES;
			}
			const Cta861_3 *cta861_3 = static_cast<const Cta861_3*>(metadata);
			data->cta861_3->
				max_content_light_level = cta861_3->maxContentLightLevel;
			data->cta861_3->
				max_frame_average_light_level = cta861_3->maxFrameAverageLightLevel;
			LOG_V("set CTA861_3 to address %p, received %s", data->cta861_3, cta861_3->toString().c_str());
		}
		break;
	case StandardMetadataType::SMPTE2094_50:
		if (metadataSize > GRALLOC_GENERIC_SMPTE2094_50_MAX_SIZE) {
			LOG_E("Received payload is out of size limitation");
			free_buffer_metadata(data);
			return AIMAPPER_ERROR_BAD_VALUE;
		}
		{
			data->smpte2094_50 = (uint8_t *) calloc(metadataSize ? metadataSize : 1,
								sizeof(uint8_t));
			if (!data->smpte2094_50) {
				LOG_E("no memory for SMPTE2094-50 metadata.");
				free_buffer_metadata(data);
				return AIMAPPER_ERROR_NO_RESOURCES;
			}
			memcpy(data->smpte2094_50, metadata, metadataSize);
			data->smpte2094_50_size = static_cast<int32_t>(metadataSize);
			LOG_V("set SMPTE2094_50 to address %p (size: %d)", data->smpte2094_50,
			      data->smpte2094_50_size);
		}
		break;
	case StandardMetadataType::SMPTE2094_40:
	case StandardMetadataType::SMPTE2094_10:
		LOG_D("Known but not implemented metadata type (%lld).",
		      static_cast<long long>(standardMetadataType));
		free_buffer_metadata(data);
		return AIMAPPER_ERROR_UNSUPPORTED;
	default:
		LOG_D("Unsupported metadata type (%lld).", static_cast<long long>(standardMetadataType));
		free_buffer_metadata(data);
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	const int setResult = backend->setStandardMetadata(buffer, standardMetadataType, data);
	if (setResult != 0) {
		LOG_E("Backend operation failed for type %lld (%d).",
		      static_cast<long long>(standardMetadataType), setResult);
		free_buffer_metadata(data);
		return backend_error_to_aimapper(setResult);
	}
	LOG_V("type %lld applied to buffer %p.",
	      static_cast<long long>(standardMetadataType), buffer);

	/* Nested allocations are now owned by the backend. */
	free(data);
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::getMultiViewInfo(
	buffer_handle_t _Nonnull buffer, const uint32_t* _Nullable* _Nonnull outViewList,
	size_t* _Nonnull outNumberOfViews)
{
	LOG_TRACE();
	if (!buffer || !outViewList || !outNumberOfViews) {
		LOG_E("invalid argument.");
		return AIMAPPER_ERROR_BAD_VALUE;
	}

	if (!gralloc_handle_is_multiview(buffer)) {
		LOG_D("buffer %p is not a multi-view buffer.", buffer);
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	/* View IDs are the indices of the views inside the multi-view handle. */
	static const uint32_t sViewIds[GRALLOC_MULTIVIEW_MAX_VIEWS] = {0, 1, 2, 3, 4, 5, 6, 7};
	const auto *meta = gralloc_handle_get_multiview_meta_const(buffer);

	*outViewList = sViewIds;
	*outNumberOfViews = meta->view_count;
	LOG_V("buffer=%p, %zu view(s).", buffer, *outNumberOfViews);
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::getBaseView(buffer_handle_t _Nonnull buffer,
						   uint32_t* _Nonnull outViewIndex)
{
	LOG_TRACE();
	if (!buffer || !outViewIndex) {
		LOG_E("invalid argument.");
		return AIMAPPER_ERROR_BAD_VALUE;
	}

	if (!gralloc_handle_is_multiview(buffer)) {
		LOG_D("buffer %p is not a multi-view buffer.", buffer);
		return AIMAPPER_ERROR_UNSUPPORTED;
	}

	*outViewIndex = gralloc_handle_get_multiview_meta_const(buffer)->base_view;
	LOG_V("buffer=%p, base view=%u.", buffer, *outViewIndex);
	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::importViewBuffer(
	buffer_handle_t _Nonnull multiViewHandle, uint32_t viewIndex,
	buffer_handle_t _Nullable* _Nonnull outBufferHandle)
{
	LOG_TRACE();
	if (!multiViewHandle || !outBufferHandle)
		return AIMAPPER_ERROR_BAD_VALUE;

	if (!gralloc_handle_is_multiview(multiViewHandle)) {
		LOG_D("buffer %p is not a multi-view buffer.", multiViewHandle);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	const auto *meta = gralloc_handle_get_multiview_meta_const(multiViewHandle);
	if (viewIndex >= meta->view_count) {
		LOG_E("invalid view index %u (views=%u).", viewIndex, meta->view_count);
		return AIMAPPER_ERROR_BAD_VALUE;
	}

	native_handle_t *viewHandle =
		native_handle_create(GRALLOC_HANDLE_NUM_FDS, GRALLOC_HANDLE_NUM_INTS);
	if (!viewHandle) {
		LOG_E("native_handle_create() failed.");
		return AIMAPPER_ERROR_NO_RESOURCES;
	}

	const int fd = dup(multiViewHandle->data[viewIndex]);
	if (fd < 0) {
		LOG_E("dup() failed for view #%u: %s.", viewIndex, strerror(errno));
		native_handle_delete(viewHandle);
		return AIMAPPER_ERROR_NO_RESOURCES;
	}
	gralloc_multiview_fill_view(multiViewHandle, fd, gralloc_handle(viewHandle));

	auto backend = selectBackend(multiViewHandle);
	if (!backend || (!backend->isReady() && backend->init())) {
		LOG_E("backend unavailable for multi-view handle %p.", multiViewHandle);
		close(fd);
		native_handle_delete(viewHandle);
		return AIMAPPER_ERROR_NO_RESOURCES;
	}

	const int importResult = backend->importBuffer(viewHandle);
	if (importResult != 0) {
		LOG_E("Backend failed to import view #%u of handle %p (%d).",
		      viewIndex, multiViewHandle, importResult);
		close(fd);
		native_handle_delete(viewHandle);
		return backend_error_to_aimapper(importResult);
	}

	*outBufferHandle = (buffer_handle_t) viewHandle;
	LOG_V("imported view #%u of handle %p at %p.", viewIndex, multiViewHandle, viewHandle);
	return AIMAPPER_ERROR_NONE;
}

static constexpr std::array<AIMapper_MetadataTypeDescription, 22> sSupportedMetadataTypes {
	/* Read-only types */
	newStandardMetadata(StandardMetadataType::BUFFER_ID, true, false),
	newStandardMetadata(StandardMetadataType::NAME, true, false),
	newStandardMetadata(StandardMetadataType::WIDTH, true, false),
	newStandardMetadata(StandardMetadataType::HEIGHT, true, false),
	newStandardMetadata(StandardMetadataType::LAYER_COUNT, true, false),
	newStandardMetadata(StandardMetadataType::PIXEL_FORMAT_REQUESTED, true, false),
	newStandardMetadata(StandardMetadataType::PIXEL_FORMAT_FOURCC, true, false),
	newStandardMetadata(StandardMetadataType::PIXEL_FORMAT_MODIFIER, true, false),
	newStandardMetadata(StandardMetadataType::USAGE, true, false),
	newStandardMetadata(StandardMetadataType::ALLOCATION_SIZE, true, false),
	newStandardMetadata(StandardMetadataType::PROTECTED_CONTENT, false, false),
	newStandardMetadata(StandardMetadataType::STRIDE, true, false),
	newStandardMetadata(StandardMetadataType::COMPRESSION, true, false),
	newStandardMetadata(StandardMetadataType::INTERLACED, true, false),
	newStandardMetadata(StandardMetadataType::CHROMA_SITING, true, false),
	newStandardMetadata(StandardMetadataType::PLANE_LAYOUTS, true, false),
	newStandardMetadata(StandardMetadataType::CROP, true, false),
	/* Writable types */
	newStandardMetadata(StandardMetadataType::DATASPACE, true, true),
	newStandardMetadata(StandardMetadataType::BLEND_MODE, true, true),
	newStandardMetadata(StandardMetadataType::SMPTE2086, true, true),
	newStandardMetadata(StandardMetadataType::CTA861_3, true, true),
	newStandardMetadata(StandardMetadataType::SMPTE2094_50, true, true),
};

AIMapper_Error GrallocGenericMapperV6::listSupportedMetadataTypes(const AIMapper_MetadataTypeDescription* _Nullable* _Nonnull outDescriptionList,
							      size_t* _Nonnull outNumberOfDescriptions)
{
	LOG_TRACE();
	*outDescriptionList = sSupportedMetadataTypes.data();
	*outNumberOfDescriptions = sSupportedMetadataTypes.size();
	LOG_V("%zu type(s).", *outNumberOfDescriptions);

	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::dumpBuffer(buffer_handle_t _Nonnull bufferHandle,
					      AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
					      void* _Null_unspecified context)
{
	LOG_TRACE();
	if (!bufferHandle) {
		LOG_E("invalid buffer (%p).", bufferHandle);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	LOG_D("dumping is not implemented, no metadata will be reported for buffer %p.",
	      bufferHandle);

	return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GrallocGenericMapperV6::dumpAllBuffers(AIMapper_BeginDumpBufferCallback _Nonnull beginDumpBufferCallback,
				  		  AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
				  		  void* _Null_unspecified context)
{
	LOG_TRACE();

	LOG_D("dumping is not implemented, no buffers will be reported.");

	return AIMAPPER_ERROR_NONE;
}

/* Reserved regions are rejected by the allocator, so none can be exported. */
AIMapper_Error GrallocGenericMapperV6::getReservedRegion(buffer_handle_t _Nonnull buffer,
						     void* _Nullable* _Nonnull outReservedRegion,
						     uint64_t* _Nonnull outReservedSize)
{
	LOG_TRACE();
	if (!buffer) {
		LOG_E("invalid buffer (%p).", buffer);
		return AIMAPPER_ERROR_BAD_BUFFER;
	}

	*outReservedRegion = nullptr;
	*outReservedSize = 0;
	LOG_D("reserved regions are not supported, returning an empty region.");
	return AIMAPPER_ERROR_NONE;
}

extern "C" uint32_t ANDROID_HAL_MAPPER_VERSION = AIMAPPER_VERSION_6;

extern "C" AIMapper_Error AIMapper_loadIMapper(AIMapper* _Nullable* _Nonnull outImplementation) {
	LOG_TRACE();
	assert(outImplementation);
	LOG_V("Loading IMapper implementation, version=%u.", ANDROID_HAL_MAPPER_VERSION);

	static vendor::mapper::IMapperProvider<GrallocGenericMapperV6> provider;
	return provider.load(outImplementation);
}
