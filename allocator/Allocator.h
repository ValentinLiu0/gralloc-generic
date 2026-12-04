/*
 * SPDX-FileCopyrightText: Copyright 2026 Valentin Liu (LIU, YUANCHEN) <valentinliu@icloud.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BnAllocator.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/hardware/graphics/common/1.2/types.h>
#include <drm/android/gralloc_handle.h>

#include <gralloc_generic.h>

using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::graphics::allocator::AllocationError;
using aidl::android::hardware::graphics::allocator::AllocationResult;
using aidl::android::hardware::graphics::allocator::BufferDescriptorInfo;
using aidl::android::hardware::graphics::common::PixelFormat;
using aidl::android::hardware::graphics::common::BufferUsage;

enum AllocatorBackendType : uint8_t {
	ALLOCATOR_GRALLOC_GBM = 0,
	ALLOCATOR_GRALLOC_DMABUF,
	ALLOCATOR_GRALLOC_UNKNOWN = UINT8_MAX
};

namespace gralloc_generic {

class AllocatorBackendImplV2 {
public:
	explicit AllocatorBackendImplV2() = default;
	virtual ~AllocatorBackendImplV2() = default;

	virtual bool isReady() const = 0;
	virtual int init() = 0;
	virtual ndk::ScopedAStatus allocate2(const BufferDescriptorInfo& in_descriptor, int32_t in_count, AllocationResult* _aidl_return) = 0;
	virtual ndk::ScopedAStatus isSupported(const BufferDescriptorInfo& in_descriptor, bool* _aidl_return) = 0;

protected:
	ndk::ScopedAStatus ToBinderStatus(AllocationError error) {
		return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(error));
	}

	int generateGrallocGenericDesc(const BufferDescriptorInfo& info, allocator_desc_t* outResult);
};

using AllocatorBackendImpl = AllocatorBackendImplV2;

} // namespace gralloc_generic

using gralloc_generic::AllocatorBackendImpl;

namespace gralloc_generic {

/**
 * Validate an IAllocator V3 multi-view request.
 *
 * Every view must describe the same buffer geometry so that all views can be
 * backed by a regular single-view buffer; only the requested name may differ.
 */
inline bool isMultiViewRequestValid(const std::vector<BufferDescriptorInfo>& descriptors,
				    int32_t baseViewIndex)
{
	if (descriptors.size() < 2 ||
	    descriptors.size() > GRALLOC_MULTIVIEW_MAX_VIEWS ||
	    baseViewIndex < 0 ||
	    baseViewIndex >= static_cast<int32_t>(descriptors.size()))
		return false;

	const BufferDescriptorInfo& first = descriptors.front();

	for (const BufferDescriptorInfo& descriptor : descriptors) {
		if (descriptor.width != first.width || descriptor.height != first.height ||
		    descriptor.layerCount != first.layerCount ||
		    descriptor.format != first.format || descriptor.usage != first.usage ||
		    descriptor.reservedSize != first.reservedSize ||
		    descriptor.additionalOptions != first.additionalOptions)
			return false;
	}

	return true;
}

} // namespace gralloc_generic

namespace aidl::android::hardware::graphics::allocator::impl {

class GrallocGenericAllocator : public BnAllocator {
public:
	GrallocGenericAllocator() = default;
	~GrallocGenericAllocator() = default;

	ndk::ScopedAStatus allocate(const std::vector<uint8_t>& descriptor, int32_t count,
				    allocator::AllocationResult* outResult) override;

	ndk::ScopedAStatus allocate2(const BufferDescriptorInfo& descriptor, int32_t count,
				     allocator::AllocationResult* outResult) override;

	ndk::ScopedAStatus isSupported(const BufferDescriptorInfo& descriptor,
				       bool* outResult) override;

	ndk::ScopedAStatus isMultiViewSupported(
		const std::vector<BufferDescriptorInfo>& descriptors, int32_t baseViewIndex,
		bool* outResult) override;

	ndk::ScopedAStatus allocateMultiView(
		const std::vector<BufferDescriptorInfo>& descriptors, int32_t baseViewIndex,
		allocator::AllocationResult* outResult) override;

	ndk::ScopedAStatus getIMapperLibrarySuffix(std::string* outResult) override;

	int init(void);

protected:
	ndk::SpAIBinder createBinder() override;protected:
	ndk::ScopedAStatus ToBinderStatus(AllocationError error) {
		return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(error));
	}

private:
	/// returns a shared-singleton Gralloc GBM backend
	AllocatorBackendImpl *fetchBackendGrallocGbm();
	/// returns a shared-singleton DMA-BUF backend
	AllocatorBackendImpl *fetchBackendDmaBuf();

	AllocatorBackendImpl *selectBackendByType(const AllocatorBackendType type);
	/**
	 * Select a backend for the descriptor.
	 *
	 * Returns nullptr when no backend supports the descriptor. The selected
	 * backend is returned to the caller instead of being cached in the
	 * service instance, which is shared by all binder threads.
	 */
	AllocatorBackendImpl *selectBackend(const BufferDescriptorInfo& descriptor);
};

} // namespace aidl::android::hardware::graphics::allocator::impl


#endif /* ALLOCATOR_H */