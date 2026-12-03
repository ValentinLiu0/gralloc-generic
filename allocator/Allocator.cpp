/*
 * SPDX-FileCopyrightText: Copyright 2026 Valentin Liu (LIU, YUANCHEN) <valentinliu@icloud.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android-base/logging.h>
#include <android/binder_ibinder_platform.h>
#include <gralloctypes/Gralloc4.h>
#include <hardware/gralloc.h>

#include "backend/AllocatorDmaBuf.hpp"
#include "backend/AllocatorGrallocGbm.hpp"
#include "Allocator.h"

#define LOG_TAG "GrallocGenericAllocatorV2"
#include <log.h>

#define CHECK_BACKEND(backend)	\
	do {		\
		if ((backend) == nullptr) {	\
			LOG_E("Invalid backend pointer");			\
			return ToBinderStatus(AllocationError::NO_RESOURCES);		\
		}	\
		if (!(backend)->isReady()) {	\
			if ((backend)->init()) {	\
				LOG_E("Backend initialization failed");	\
				return ToBinderStatus(AllocationError::NO_RESOURCES);	\
			}	\
		}	\
	} while (0)

using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::graphics::common::ExtendableType;
using BufferDescriptorInfoV4 = android::hardware::graphics::mapper::V4_0::IMapper::BufferDescriptorInfo;

static const std::string STANDARD_METADATA_DATASPACE = "android.hardware.graphics.common.Dataspace";

int AllocatorBackendImpl::generateGrallocGenericDesc(const BufferDescriptorInfo& info, allocator_desc_t* outResult)
{
	LOG_TRACE();
	LOG_V("Descriptor: %s", info.toString().c_str());

	if (!outResult) {
		LOG_E("Invalid out pointer.");
		return -EINVAL;
	}

	if (info.width <= 0 || info.height <= 0) {
		LOG_E("Invalid buffer descriptor: width or height is not positive (width=%d, height=%d)",
		      info.width, info.height);
		return -EINVAL;
	}

	outResult->width = static_cast<uint32_t>(info.width);
	outResult->height = static_cast<uint32_t>(info.height);

	if (info.layerCount != 1) {
		LOG_E("Failed to convert descriptor. Unsupported layerCount: %d", info.layerCount);
		return -EINVAL;
	}

	outResult->format = static_cast<uint32_t>(info.format);
	outResult->usage = static_cast<uint32_t>(info.usage);
	outResult->reserved_size = static_cast<uint32_t>(info.reservedSize);
	outResult->layer_count = static_cast<uint32_t>(info.layerCount);

	outResult->name = (unsigned char *) calloc((info.name.size() + 1), sizeof(unsigned char));
	if (!outResult->name) {
		LOG_E("No memory for the buffer name.");
		return -ENOMEM;
	}
	memcpy(outResult->name, info.name.data(), info.name.size());

	LOG_V("Generated: %s", allocator_desc_to_string(outResult));

	return 0;
}

namespace aidl::android::hardware::graphics::allocator::impl {

std::shared_ptr<AllocatorBackendImpl> GrallocGenericAllocatorV2::fetchBackendDmaBuf()
{
	static std::mutex mutex;
	static std::weak_ptr<AllocatorBackendImpl> dmaBufBackend;
	std::lock_guard<std::mutex> lock(mutex);
	std::shared_ptr<AllocatorBackendImpl> backend = dmaBufBackend.lock();
	if (backend == nullptr) {
		backend = std::make_shared<AllocatorBackendDmaBuf>();
		dmaBufBackend = backend;
	}
	return backend;
}

std::shared_ptr<AllocatorBackendImpl> GrallocGenericAllocatorV2::fetchBackendGrallocGbm()
{
	static std::mutex mutex;
	static std::weak_ptr<AllocatorBackendImpl> gbmBackend;
	std::lock_guard<std::mutex> lock(mutex);
	std::shared_ptr<AllocatorBackendImpl> backend = gbmBackend.lock();
	if (backend == nullptr) {
		backend = std::make_shared<AllocatorBackendGrallocGbm>();
		gbmBackend = backend;
	}
	return backend;
}

std::shared_ptr<AllocatorBackendImpl> GrallocGenericAllocatorV2::selectBackendByType(const AllocatorBackendType type)
{
	std::shared_ptr<AllocatorBackendImpl> backend;
	switch (type) {
	case AllocatorBackendType::ALLOCATOR_GRALLOC_DMABUF:
		backend = fetchBackendDmaBuf();
		break;
	case AllocatorBackendType::ALLOCATOR_GRALLOC_GBM:
	default:
		backend = fetchBackendGrallocGbm();
	}
	assert((backend != nullptr));
	return backend;
}

std::shared_ptr<AllocatorBackendImpl> GrallocGenericAllocatorV2::selectBackend(const BufferDescriptorInfo& descriptor)
{
	LOG_TRACE();

	/*
	 * Encoder buffers must be allocated from the DMA-BUF backend: they are
	 * consumed by hardware video/image encoders, and the Gralloc GBM backend
	 * may report a format as supported while still failing to create a BO for
	 * it (e.g. NV12 with a linear layout on some GPUs). Try the preferred
	 * backend first and keep the other one as a fallback.
	 */
	const uint32_t usage = static_cast<uint32_t>(descriptor.usage);
	const bool prefer_dma_buf =
		(usage & (GRALLOC_USAGE_HW_VIDEO_ENCODER | GRALLOC_USAGE_HW_IMAGE_ENCODER));

	const AllocatorBackendType order[2] = {
		prefer_dma_buf ? AllocatorBackendType::ALLOCATOR_GRALLOC_DMABUF
			       : AllocatorBackendType::ALLOCATOR_GRALLOC_GBM,
		prefer_dma_buf ? AllocatorBackendType::ALLOCATOR_GRALLOC_GBM
			       : AllocatorBackendType::ALLOCATOR_GRALLOC_DMABUF,
	};

	for (const AllocatorBackendType type : order) {
		const bool is_gbm = (type == AllocatorBackendType::ALLOCATOR_GRALLOC_GBM);
		std::shared_ptr<AllocatorBackendImpl> backend = selectBackendByType(type);

		if (!backend->isReady() && backend->init()) {
			LOG_W("Skipping unavailable %s backend.",
			      is_gbm ? "Gralloc GBM" : "DMA-BUF");
			continue;
		}

		bool supported = false;

		backend->isSupported(descriptor, &supported);
		LOG_V("%s backend supported=%d.", is_gbm ? "Gralloc GBM" : "DMA-BUF", supported);
		if (supported) {
			LOG_D("Selected %s backend for desc: %s.",
			      is_gbm ? "Gralloc GBM" : "DMA-BUF", descriptor.toString().c_str());
			return backend;
		}
	}

	LOG_E("No backend supports the descriptor: %s.", descriptor.toString().c_str());
	return nullptr;
}

int GrallocGenericAllocatorV2::init(void)
{
	LOG_TRACE();

	const int dmaBufResult =
		selectBackendByType(AllocatorBackendType::ALLOCATOR_GRALLOC_DMABUF)->init();
	const int gbmResult =
		selectBackendByType(AllocatorBackendType::ALLOCATOR_GRALLOC_GBM)->init();

	LOG_I("Backend initialization: DMA-BUF=%d, Gralloc GBM=%d.",
	      dmaBufResult, gbmResult);

	/*
	 * The service is still useful when only one backend is available: the
	 * other one is rejected per descriptor and retried lazily.
	 */
	if (dmaBufResult != 0 && gbmResult != 0) {
		LOG_E("No allocator backend could be initialized.");
		return -ENODEV;
	}

	return 0;
}

ndk::ScopedAStatus GrallocGenericAllocatorV2::allocate(const std::vector<uint8_t>& encodedDescriptor, int32_t count,
						       allocator::AllocationResult* outResult)
{
	LOG_TRACE();
	LOG_V("count=%d, encoded descriptor size=%zu.", count, encodedDescriptor.size());

	if (count <= 0 || !outResult) {
		LOG_E("Invalid allocation request: count=%d.", count);
		return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
	}

	BufferDescriptorInfoV4 mapperV4Descriptor;
	int ret = ::android::gralloc4::decodeBufferDescriptorInfo(encodedDescriptor, &mapperV4Descriptor);
	if (ret) {
		LOG_E("Cannot decode the buffer descriptor, ret=%d.", ret);
		return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
	}

	LOG_D("count=%d, desc {w=%u, h=%u, layers=%u, format=%d, usage=0x%llx}.",
	      count,
	      static_cast<uint32_t>(mapperV4Descriptor.width),
	      static_cast<uint32_t>(mapperV4Descriptor.height),
	      static_cast<uint32_t>(mapperV4Descriptor.layerCount),
	      static_cast<int32_t>(mapperV4Descriptor.format),
	      static_cast<unsigned long long>(mapperV4Descriptor.usage));

	const BufferDescriptorInfo info = {
		.name = {"auto_generated"},
		.width = static_cast<int32_t>(mapperV4Descriptor.width),
		.height = static_cast<int32_t>(mapperV4Descriptor.height),
		.layerCount = static_cast<int32_t>(mapperV4Descriptor.layerCount),
		.format = (PixelFormat) mapperV4Descriptor.format,
		.usage = (BufferUsage) mapperV4Descriptor.usage,
		.reservedSize = static_cast<int64_t>(mapperV4Descriptor.reservedSize),
	};

	return allocate2(info, count, outResult);
}

ndk::ScopedAStatus GrallocGenericAllocatorV2::allocate2(const BufferDescriptorInfo& descriptor, int32_t count,
							allocator::AllocationResult* outResult)
{
	LOG_TRACE();
	LOG_V("count=%d, desc: %s.", count, descriptor.toString().c_str());

	if (count <= 0 || !outResult) {
		LOG_E("Invalid allocation request: count=%d.", count);
		return ToBinderStatus(AllocationError::BAD_DESCRIPTOR);
	}

	if (descriptor.layerCount != 1) {
		LOG_E("Unsupported layer count %d.", descriptor.layerCount);
		return ToBinderStatus(AllocationError::UNSUPPORTED);
	}

	if (descriptor.reservedSize != 0) {
		LOG_E("Reserved regions are not supported (reservedSize=%lld).",
		      static_cast<long long>(descriptor.reservedSize));
		return ToBinderStatus(AllocationError::UNSUPPORTED);
	}

	auto backend = selectBackend(descriptor);
	if (!backend) {
		return ToBinderStatus(AllocationError::UNSUPPORTED);
	}
	CHECK_BACKEND(backend);

	return backend->allocate2(descriptor, count, outResult);
}

ndk::ScopedAStatus GrallocGenericAllocatorV2::isSupported(const BufferDescriptorInfo& descriptor,
							  bool* outResult)
{
	LOG_TRACE();
	LOG_V("Descriptor: %s.", descriptor.toString().c_str());

	/* Deny all non-standard metadata options */
	for (const auto& option : descriptor.additionalOptions) {
		if (option.name != STANDARD_METADATA_DATASPACE) {
			LOG_D("Rejecting non-standard metadata option '%s'.", option.name.c_str());
			*outResult = false;
			return ndk::ScopedAStatus::ok();
		}
	}

	if (descriptor.layerCount != 1 || descriptor.reservedSize != 0) {
		LOG_D("Unsupported layerCount=%d, reservedSize=%lld.",
		      descriptor.layerCount, static_cast<long long>(descriptor.reservedSize));
		*outResult = false;
		return ndk::ScopedAStatus::ok();
	}

	auto backend = selectBackend(descriptor);
	if (!backend) {
		*outResult = false;
		return ndk::ScopedAStatus::ok();
	}
	CHECK_BACKEND(backend);

	ndk::ScopedAStatus status = backend->isSupported(descriptor, outResult);
	LOG_V("result=%d.", *outResult);
	return status;
}

ndk::ScopedAStatus GrallocGenericAllocatorV2::getIMapperLibrarySuffix(std::string* outResult)
{
	LOG_TRACE();
	*outResult = "generic";
	LOG_V("Returning IMapper library suffix: '%s'.", outResult->c_str());
	return ndk::ScopedAStatus::ok();
}

::ndk::SpAIBinder GrallocGenericAllocatorV2::createBinder()
{
	auto binder = BnAllocator::createBinder();
	AIBinder_setInheritRt(binder.get(), true);
	return binder;
}

}  // namespace aidl::android::hardware::graphics::allocator::impl