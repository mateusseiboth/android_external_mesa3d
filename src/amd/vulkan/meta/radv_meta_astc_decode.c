/* Copyright (c) 2017-2023 Hans-Kristian Arntzen
 *
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdbool.h>

#include "radv_meta.h"
#include "sid.h"
#include "vk_format.h"

static void
decode_astc(struct radv_cmd_buffer *cmd_buffer, struct radv_image_view *src_iview, struct radv_image_view *dst_iview,
            VkImageLayout layout, const VkOffset3D *offset, const VkExtent3D *extent)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   struct radv_meta_state *state = &device->meta_state;
   struct vk_texcompress_astc_write_descriptor_buffer desc_buffer;
   struct radv_cmd_stream *cs = cmd_buffer->cs;
   /* The source can be a linear copy of the blocks (see decode_astc_layers),
    * the destination is always plane 1 of the ASTC image.
    */
   VkFormat format = dst_iview->image->vk.format;
   int blk_w = vk_format_get_blockwidth(format);
   int blk_h = vk_format_get_blockheight(format);

   vk_texcompress_astc_fill_write_descriptor_buffer(&device->vk, state->astc_decode, &desc_buffer,
                                                    radv_image_view_to_handle(src_iview), layout,
                                                    radv_image_view_to_handle(dst_iview), format);

   VK_FROM_HANDLE(radv_buffer, luts_buf, state->astc_decode->luts_buf);
   radv_cs_add_buffer(device->ws, cs->b, luts_buf->bo);

   radv_meta_bind_descriptors(cmd_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, state->astc_decode->p_layout,
                              VK_TEXCOMPRESS_ASTC_WRITE_DESC_SET_COUNT, desc_buffer.descriptors);

   VkPipeline pipeline =
      vk_texcompress_astc_get_decode_pipeline(&device->vk, &state->alloc, state->astc_decode, state->cache, format);
   if (pipeline == VK_NULL_HANDLE)
      return;

   radv_meta_bind_compute_pipeline(cmd_buffer, pipeline);

   bool is_3Dimage = (dst_iview->image->vk.image_type == VK_IMAGE_TYPE_3D) ? true : false;
   int push_constants[5] = {offset->x / blk_w, offset->y / blk_h, extent->width + offset->x, extent->height + offset->y,
                            is_3Dimage};

   radv_meta_push_constants(cmd_buffer, device->meta_state.astc_decode->p_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                            sizeof(push_constants), push_constants);

   radv_CmdDispatchBase(radv_cmd_buffer_to_handle(cmd_buffer), 0, 0, offset->z, DIV_ROUND_UP(extent->width, blk_w * 2),
                        DIV_ROUND_UP(extent->height, blk_h * 2), extent->depth);
}

static VkImageViewType
get_view_type(const struct radv_image *image)
{
   switch (image->vk.image_type) {
   case VK_IMAGE_TYPE_2D:
      return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
   case VK_IMAGE_TYPE_3D:
      return VK_IMAGE_VIEW_TYPE_3D;
   default:
      UNREACHABLE("bad VkImageViewType");
   }
}

static void
image_view_init(struct radv_device *device, struct radv_image *image, VkFormat format, VkImageAspectFlags aspectMask,
                VkImageUsageFlags usage, uint32_t baseMipLevel, uint32_t baseArrayLayer, uint32_t layerCount,
                struct radv_image_view *iview)
{
   const VkImageViewUsageCreateInfo iview_usage_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = usage,
   };

   VkImageViewCreateInfo iview_create_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = &iview_usage_info,
      .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
      .image = radv_image_to_handle(image),
      .viewType = get_view_type(image),
      .format = format,
      .subresourceRange =
         {
            .aspectMask = aspectMask,
            .baseMipLevel = baseMipLevel,
            .levelCount = 1,
            .baseArrayLayer = baseArrayLayer,
            .layerCount = layerCount,
         },
   };

   radv_image_view_init(iview, device, &iview_create_info, NULL);
}

static void
decode_astc_layers(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, VkImageLayout layout,
                   uint32_t mip_level, uint32_t base_layer, uint32_t layer_count, const VkOffset3D *offset,
                   const VkExtent3D *extent)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   struct radv_image_view src_iview, dst_iview;

   /* On GFX9 the view of a small level can miss its last column or row of
    * blocks, the decode then reads them from a linear copy of the level.
    */
   VkImage src_copy = radv_meta_gfx9_copy_decode_source(cmd_buffer, image, layout, VK_FORMAT_R32G32B32A32_UINT,
                                                        mip_level, base_layer, offset, extent);

   if (src_copy != VK_NULL_HANDLE) {
      image_view_init(device, radv_image_from_handle(src_copy), VK_FORMAT_R32G32B32A32_UINT,
                      VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, 0, 0, 1, &src_iview);
   } else {
      image_view_init(device, image, VK_FORMAT_R32G32B32A32_UINT, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_USAGE_SAMPLED_BIT, mip_level, base_layer, layer_count, &src_iview);
   }
   image_view_init(device, image, VK_FORMAT_R8G8B8A8_UINT, VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_USAGE_STORAGE_BIT,
                   mip_level, base_layer, layer_count, &dst_iview);

   decode_astc(cmd_buffer, &src_iview, &dst_iview, layout, offset, extent);

   radv_image_view_finish(&src_iview);
   radv_image_view_finish(&dst_iview);
   radv_meta_gfx9_finish_decode_source(device, src_copy);
}

void
radv_meta_decode_astc(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, VkImageLayout layout,
                      const VkImageSubresourceLayers *subresource, VkOffset3D offset, VkExtent3D extent)
{
   extent = vk_image_sanitize_extent(&image->vk, extent);
   offset = vk_image_sanitize_offset(&image->vk, offset);

   /* A 3D image has one layer, the shader walks its depth slices. */
   if (image->vk.image_type == VK_IMAGE_TYPE_3D) {
      decode_astc_layers(cmd_buffer, image, layout, subresource->mipLevel, 0, 1, &offset, &extent);
      return;
   }

   /* Decode a 2D image one layer at a time, with the same single layer view
    * as the copy that wrote the blocks. Only a single layer view gets the
    * non-BC view (nbc_view) on the small mip levels. A view of several layers
    * is clamped to the level 0 pitch instead, so with ASTC 5x5 to 12x12 the
    * last column and row of blocks of those levels fell outside the view, and
    * for the upper layers it did not address what the copy wrote. Those
    * blocks read as zero and decoded to the magenta error color.
    */
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, subresource);
   const VkOffset3D layer_offset = {offset.x, offset.y, 0};
   const VkExtent3D layer_extent = {extent.width, extent.height, 1};

   for (uint32_t i = 0; i < layer_count; i++) {
      decode_astc_layers(cmd_buffer, image, layout, subresource->mipLevel, subresource->baseArrayLayer + i, 1,
                         &layer_offset, &layer_extent);
   }
}
