/*
 * Copyright © 2021 Google
 *
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdbool.h>

#include "nir/nir_builder.h"
#include "radv_cs.h"
#include "radv_meta.h"
#include "sid.h"
#include "vk_format.h"

static VkPipeline
radv_get_etc_decode_pipeline(struct radv_cmd_buffer *cmd_buffer, bool indirect)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   struct radv_meta_state *state = &device->meta_state;
   VkResult ret;

   ret = vk_texcompress_etc2_late_init(&device->vk, indirect, &state->etc_decode);
   if (ret != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd_buffer->vk, ret);
      return VK_NULL_HANDLE;
   }

   return indirect ? state->etc_decode.indirect_pipeline : state->etc_decode.pipeline;
}

static void
decode_etc(struct radv_cmd_buffer *cmd_buffer, struct radv_image_view *src_iview, struct radv_image_view *dst_iview,
           const VkOffset3D *offset, const VkExtent3D *extent)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   VkPipeline pipeline = radv_get_etc_decode_pipeline(cmd_buffer, false);

   radv_meta_bind_descriptors(cmd_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, device->meta_state.etc_decode.pipeline_layout,
                              2,
                              (VkDescriptorGetInfoEXT[]){{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                                          .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                          .data.pSampledImage =
                                                             (VkDescriptorImageInfo[]){
                                                                {.sampler = VK_NULL_HANDLE,
                                                                 .imageView = radv_image_view_to_handle(src_iview),
                                                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                                             }},
                                                         {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                                          .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                          .data.pStorageImage = (VkDescriptorImageInfo[]){
                                                             {
                                                                .sampler = VK_NULL_HANDLE,
                                                                .imageView = radv_image_view_to_handle(dst_iview),
                                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                             },
                                                          }}});

   radv_meta_bind_compute_pipeline(cmd_buffer, pipeline);

   /* The source can be a linear copy of the blocks (see decode_etc_layers),
    * the destination is always plane 1 of the ETC2 image.
    */
   unsigned push_constants[5] = {
      offset->x, offset->y, offset->z, dst_iview->image->vk.format, dst_iview->image->vk.image_type,
   };

   radv_meta_push_constants(cmd_buffer, device->meta_state.etc_decode.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                            sizeof(push_constants), push_constants);

   radv_unaligned_dispatch(cmd_buffer, extent->width, extent->height, extent->depth);
}

/* One view of the compressed plane and one of the decoded plane 1. The
 * copy writes each layer of a 2D image through a single layer view, and on
 * GFX10+ only a single layer view gets the non-BC view (nbc_view) on the
 * small mip levels. A view of several layers is clamped to the level 0
 * pitch, so it can miss the last blocks of those levels and, for the upper
 * layers, read another place than the copy wrote. Callers pass one layer of
 * a 2D image, or layer 0 of a 3D image.
 *
 * src_copy is a linear copy of the blocks of the level from
 * radv_meta_gfx9_copy_decode_source, or VK_NULL_HANDLE to read the
 * compressed plane in place.
 */
static void
init_etc_views(struct radv_device *device, struct radv_image *image, VkImage src_copy, uint32_t mip_level,
               uint32_t base_layer, uint32_t layer_count, struct radv_image_view *src_iview,
               struct radv_image_view *dst_iview)
{
   VkFormat load_format = vk_texcompress_etc2_load_format(image->vk.format);
   const bool from_copy = src_copy != VK_NULL_HANDLE;

   const VkImageViewUsageCreateInfo src_iview_usage_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
   };

   radv_image_view_init(
      src_iview, device,
      &(VkImageViewCreateInfo){
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .pNext = &src_iview_usage_info,
         .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
         .image = from_copy ? src_copy : radv_image_to_handle(image),
         .viewType = vk_texcompress_etc2_image_view_type(image->vk.image_type),
         .format = load_format,
         .subresourceRange =
            {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
               .baseMipLevel = from_copy ? 0 : mip_level,
               .levelCount = 1,
               .baseArrayLayer = from_copy ? 0 : base_layer,
               .layerCount = from_copy ? 1 : layer_count,
            },
      },
      NULL);

   VkFormat store_format = vk_texcompress_etc2_store_format(image->vk.format);

   const VkImageViewUsageCreateInfo dst_iview_usage_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = VK_IMAGE_USAGE_STORAGE_BIT,
   };

   radv_image_view_init(
      dst_iview, device,
      &(VkImageViewCreateInfo){
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .pNext = &dst_iview_usage_info,
         .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
         .image = radv_image_to_handle(image),
         .viewType = vk_texcompress_etc2_image_view_type(image->vk.image_type),
         .format = store_format,
         .subresourceRange =
            {
               .aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT,
               .baseMipLevel = mip_level,
               .levelCount = 1,
               .baseArrayLayer = base_layer,
               .layerCount = layer_count,
            },
      },
      NULL);
}

static void
decode_etc_layers(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, VkImageLayout layout,
                  uint32_t mip_level, uint32_t base_layer, uint32_t layer_count, const VkOffset3D *offset,
                  const VkExtent3D *extent)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   struct radv_image_view src_iview, dst_iview;

   /* On GFX9 the view of a small level can miss its last column or row of
    * blocks, the decode then reads them from a linear copy of the level.
    */
   VkImage src_copy =
      radv_meta_gfx9_copy_decode_source(cmd_buffer, image, layout, vk_texcompress_etc2_load_format(image->vk.format),
                                        mip_level, base_layer, offset, extent);

   init_etc_views(device, image, src_copy, mip_level, base_layer, layer_count, &src_iview, &dst_iview);

   decode_etc(cmd_buffer, &src_iview, &dst_iview, offset, extent);

   radv_image_view_finish(&src_iview);
   radv_image_view_finish(&dst_iview);
   radv_meta_gfx9_finish_decode_source(device, src_copy);
}

void
radv_meta_decode_etc(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, VkImageLayout layout,
                     const VkImageSubresourceLayers *subresource, VkOffset3D offset, VkExtent3D extent)
{
   extent = vk_image_sanitize_extent(&image->vk, extent);
   offset = vk_image_sanitize_offset(&image->vk, offset);

   /* A 3D image has one layer, the shader walks its depth slices. */
   if (image->vk.image_type == VK_IMAGE_TYPE_3D) {
      decode_etc_layers(cmd_buffer, image, layout, subresource->mipLevel, 0, 1, &offset, &extent);
      return;
   }

   /* One layer at a time with the same single layer view as the copy, see
    * init_etc_views().
    */
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, subresource);
   const VkOffset3D layer_offset = {offset.x, offset.y, 0};
   const VkExtent3D layer_extent = {extent.width, extent.height, 1};

   for (uint32_t i = 0; i < layer_count; i++) {
      decode_etc_layers(cmd_buffer, image, layout, subresource->mipLevel, subresource->baseArrayLayer + i, 1,
                        &layer_offset, &layer_extent);
   }
}

void
radv_meta_decode_etc_indirect(struct radv_cmd_buffer *cmd_buffer,
                              const VkCopyMemoryToImageIndirectInfoKHR *pCopyMemoryToImageIndirectInfo)
{
   VK_FROM_HANDLE(radv_image, image, pCopyMemoryToImageIndirectInfo->dstImage);
   const uint32_t copy_count = pCopyMemoryToImageIndirectInfo->copyCount;
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   VkPipeline pipeline;

   pipeline = radv_get_etc_decode_pipeline(cmd_buffer, true);
   if (!pipeline) {
      vk_command_buffer_set_error(&cmd_buffer->vk, VK_ERROR_UNKNOWN);
      return;
   }

   radv_meta_bind_compute_pipeline(cmd_buffer, pipeline);

   for (uint32_t i = 0; i < copy_count; i++) {
      const VkImageSubresourceLayers *imageSubresource = &pCopyMemoryToImageIndirectInfo->pImageSubresources[i];

      const uint64_t copy_addr = pCopyMemoryToImageIndirectInfo->copyAddressRange.address +
                                 i * pCopyMemoryToImageIndirectInfo->copyAddressRange.stride;

      const uint32_t constants[4] = {copy_addr, copy_addr >> 32, image->vk.format, image->vk.image_type};

      const uint64_t extent_addr = copy_addr + offsetof(VkCopyMemoryToImageIndirectCommandKHR, imageExtent);

      const struct radv_dispatch_info info = {
         .indirect_va = extent_addr,
         .unaligned = true,
      };

      /* One layer per dispatch with the same single layer view as the copy,
       * see init_etc_views(). The command in memory holds the offset and
       * extent of one layer of a 2D image (depth 1), so the shader addresses
       * layer 0 of the view. A 3D image keeps one view of layer 0 and the
       * shader walks its depth from the command.
       */
      const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
      const uint32_t base_layer = is_3d ? 0 : imageSubresource->baseArrayLayer;
      const uint32_t layer_count = is_3d ? 1 : vk_image_subresource_layer_count(&image->vk, imageSubresource);

      for (uint32_t layer = 0; layer < layer_count; layer++) {
         struct radv_image_view src_iview, dst_iview;

         /* The region is in GPU memory here, so the GFX9 copy of the
          * blocks outside the view (radv_meta_gfx9_copy_decode_source)
          * cannot be sized on the CPU.
          */
         init_etc_views(device, image, VK_NULL_HANDLE, imageSubresource->mipLevel, base_layer + layer, 1, &src_iview,
                        &dst_iview);

         radv_meta_bind_descriptors(cmd_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    device->meta_state.etc_decode.pipeline_layout, 2,
                                    (VkDescriptorGetInfoEXT[]){{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                                                .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                                .data.pSampledImage =
                                                                   (VkDescriptorImageInfo[]){
                                                                      {.sampler = VK_NULL_HANDLE,
                                                                       .imageView = radv_image_view_to_handle(&src_iview),
                                                                       .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                                                   }},
                                                               {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                                                .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                                .data.pStorageImage = (VkDescriptorImageInfo[]){
                                                                   {
                                                                      .sampler = VK_NULL_HANDLE,
                                                                      .imageView = radv_image_view_to_handle(&dst_iview),
                                                                      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                                   },
                                                                }}});

         radv_meta_push_constants(cmd_buffer, device->meta_state.etc_decode.pipeline_layout,
                                  VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants);

         radv_compute_dispatch(cmd_buffer, &info);

         radv_image_view_finish(&src_iview);
         radv_image_view_finish(&dst_iview);
      }
   }
}
