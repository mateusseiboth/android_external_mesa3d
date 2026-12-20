/*
 * Mesa 3-D graphics library
 *
 * Copyright © 2017, Google Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "nvk_private.h"

#include "nvk_android.h"
#include "nvk_device.h"
#include "nvk_device_memory.h"
#include "nvk_entrypoints.h"
#include "nvk_format.h"
#include "nvk_image.h"
#include "nvk_physical_device.h"
#include "nvkmd/nvkmd.h"
#include "vk_android.h"

#include "drm-uapi/drm_fourcc.h"
#include "vk_device.h"
#include "vk_enum_to_str.h"
#include "vk_format.h"
#include "vk_queue.h"

#include <inttypes.h>

#if ANDROID_API_LEVEL >= 26
#include <vndk/hardware_buffer.h>
#endif

VKAPI_ATTR VkResult VKAPI_CALL
nvk_QueueSignalReleaseImageANDROID(VkQueue _queue,
                                   uint32_t waitSemaphoreCount,
                                   const VkSemaphore *pWaitSemaphores,
                                   VkImage image,
                                   int *pNativeFenceFd)
{
   VK_FROM_HANDLE(vk_queue, queue, _queue);
   struct vk_device *device = queue->base.device;

   /* This is to workaround nouveau not supporting native_fence_fd cap. On
    * Android, the platform SurfaceFlinger RenderEngine has required
    * EGL_ANDROID_native_fence_sync to import the sync file presented along
    * with the wsi image when the sync fd is not -1.
    *
    * Can drop this if EGL is provided by layering (ANGLE or Zink) on top of
    * Vulkan SYNC_FD and AHB support, or SurfaceFlinger RenderEngine backend
    * is configured to use skiavk so that NVK is used for client composition.
    */
   device->dispatch_table.QueueWaitIdle(_queue);

   *pNativeFenceFd = -1;

   return VK_SUCCESS;
}

#if ANDROID_API_LEVEL >= 26
/* NVK takes a modifier on a single plane 2D color image only, the same
 * images VK_EXT_image_drm_format_modifier takes.
 */
static bool
nvk_android_ahb_image_is_supported(const struct nvk_image *img)
{
   return vk_format_get_ycbcr_info(img->vk.format) == NULL &&
          !vk_format_is_depth_or_stencil(img->vk.format) &&
          img->vk.image_type == VK_IMAGE_TYPE_2D &&
          img->vk.mip_levels == 1 &&
          img->vk.array_layers == 1 &&
          img->vk.samples == VK_SAMPLE_COUNT_1_BIT;
}

/* Lays out an AHardwareBuffer image with the modifier and pitch gralloc
 * gives for the buffer. Called once the buffer is known, when the memory is
 * imported from it or exported to it.
 */
VkResult
nvk_android_ahb_image_init(struct nvk_device *dev,
                           struct nvk_image *img,
                           struct AHardwareBuffer *ahb)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   VkResult result;

   assert(nvk_image_is_ahb_deferred(img));

   if (!nvk_android_ahb_image_is_supported(img)) {
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "AHardwareBuffer image of format %s is not supported",
                       vk_Format_to_str(img->vk.format));
   }

   VkImageDrmFormatModifierExplicitCreateInfoEXT eci;
   VkSubresourceLayout layouts[NVK_MAX_IMAGE_PLANES];
   result = vk_android_get_ahb_layout(ahb, &eci, layouts,
                                      NVK_MAX_IMAGE_PLANES);
   if (result != VK_SUCCESS) {
      return vk_errorf(dev, result,
                       "Could not read the AHardwareBuffer layout");
   }

   if (eci.drmFormatModifierPlaneCount != 1 || layouts[0].offset != 0) {
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "AHardwareBuffer with %u planes and offset %" PRIu64
                       " is not supported",
                       eci.drmFormatModifierPlaneCount, layouts[0].offset);
   }

   /* nil aborts on a modifier it does not know, so check it first. A buffer
    * gralloc gives no modifier for has no layout NVK can read.
    */
   const uint64_t modifier = eci.drmFormatModifier;
   const enum pipe_format p_format = nvk_format_to_pipe_format(img->vk.format);
   if (modifier == DRM_FORMAT_MOD_INVALID || p_format == PIPE_FORMAT_NONE ||
       nil_select_best_drm_format_mod(&pdev->info, nil_format(p_format),
                                      1, &modifier) != modifier) {
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "AHardwareBuffer modifier 0x%" PRIx64
                       " is not supported for %s",
                       modifier, vk_Format_to_str(img->vk.format));
   }

   /* Texture headers take a linear pitch in units of 32 bytes */
   if (modifier == DRM_FORMAT_MOD_LINEAR &&
       (layouts[0].rowPitch == 0 || layouts[0].rowPitch % 32 != 0 ||
        layouts[0].rowPitch > UINT32_MAX)) {
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "AHardwareBuffer linear pitch %" PRIu64
                       " is not supported", layouts[0].rowPitch);
   }

   /* Chain the layout on a copy, so the stored create info keeps no pointer
    * into this stack frame.
    */
   VkImageCreateInfo create_info = *img->vk.android_deferred_create_info;
   eci.pNext = create_info.pNext;
   create_info.pNext = &eci;

   return nvk_image_init_ahb_layout(dev, img, &create_info);
}

VkResult
nvk_android_import_ahb_memory(struct nvk_device *dev,
                              struct nvk_device_memory *mem)
{
   const native_handle_t *handle =
      AHardwareBuffer_getNativeHandle(mem->vk.ahardware_buffer);
   if (handle == NULL || handle->numFds < 1)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   /* The import takes its own reference, the descriptor stays with the
    * AHardwareBuffer.
    */
   VkResult result = nvkmd_dev_import_dma_buf(dev->nvkmd, &dev->vk.base,
                                              handle->data[0], &mem->mem);
   if (result != VK_SUCCESS)
      return result;

   /* Memory exported to a new AHardwareBuffer for an image is allocated
    * with allocationSize 0: it is as big as the buffer.
    */
   if (mem->vk.size == 0)
      mem->vk.size = mem->mem->size_B;

   return VK_SUCCESS;
}
#endif
