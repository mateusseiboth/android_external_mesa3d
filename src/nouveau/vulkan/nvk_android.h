/*
 * Mesa 3-D graphics library
 *
 * Copyright © 2017, Google Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NVK_ANDROID_H
#define NVK_ANDROID_H

#include "util/detect_os.h"
#include "vulkan/vulkan.h"

struct AHardwareBuffer;
struct nvk_device;
struct nvk_device_memory;
struct nvk_image;

#if defined(VK_USE_PLATFORM_ANDROID_KHR) && ANDROID_API_LEVEL >= 26
VkResult nvk_android_ahb_image_init(struct nvk_device *dev,
                                    struct nvk_image *img,
                                    struct AHardwareBuffer *ahb);

VkResult nvk_android_import_ahb_memory(struct nvk_device *dev,
                                       struct nvk_device_memory *mem);
#else
static inline VkResult
nvk_android_ahb_image_init(struct nvk_device *dev,
                           struct nvk_image *img,
                           struct AHardwareBuffer *ahb)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static inline VkResult
nvk_android_import_ahb_memory(struct nvk_device *dev,
                              struct nvk_device_memory *mem)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}
#endif

#endif /* NVK_ANDROID_H */
