/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_vulkan.c - the Vulkan renderer
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

/*
** Vulkan 1.0 with nothing optional: every frame can be mixed.
**
** The lent frame is one buffer of host memory that stays mapped, so the
** render thread writes the layers' dots where the GPU copies them from. A
** frame is one command buffer: the copies into the textures, and one
** triangle into the picture the frontend is handed (set_image). The buffer
** is written again only after that command buffer is done (vk_idle).
**
** The frontend shows as much of the picture as the frame is large, so a
** picture is kept for each size a game has shown (vk_targets).
**
** The shaders are SPIR-V made ahead of the build (rhi/shaders/spirv.h), and
** the pipelines are built when the context comes. The functions are the
** frontend's device's, looked up by name: nothing of Vulkan is linked.
*/

#include <string.h>

/* The functions are pointers of the same names here */
#define VK_NO_PROTOTYPES
#include <libretro_vulkan.h>

#include "rhi.h"
#include "shaders/spirv.h"

#define VK_FUNCS_INSTANCE(X) \
   X(GetPhysicalDeviceMemoryProperties) \
   X(GetPhysicalDeviceFormatProperties)

#define VK_FUNCS_DEVICE(X) \
   X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
   X(CreateImageView) X(DestroyImageView) \
   X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
   X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(FlushMappedMemoryRanges) \
   X(CreateSampler) X(DestroySampler) \
   X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
   X(CreatePipelineLayout) X(DestroyPipelineLayout) \
   X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
   X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
   X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) \
   X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
   X(BeginCommandBuffer) X(EndCommandBuffer) \
   X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CmdBeginRenderPass) X(CmdEndRenderPass) \
   X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) \
   X(QueueSubmit) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(DeviceWaitIdle)

#define VK_DECLARE(name) static PFN_vk##name vk##name;
VK_FUNCS_INSTANCE(VK_DECLARE)
VK_FUNCS_DEVICE(VK_DECLARE)

/* The pictures kept, and how many frames one is kept unused */
#define VK_TARGETS 6

#define VK_LAYER_BYTES   ((VkDeviceSize)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint64_t))
#define VK_LINES_BYTES   ((VkDeviceSize)RHI_FRAME_H * RHI_LINE_WORDS * sizeof(uint32_t))
#define VK_PICTURE_BYTES ((VkDeviceSize)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint32_t))
#define VK_LINES_OFFSET   (VK_LAYER_BYTES * RHI_LAYERS)
#define VK_PICTURE_OFFSET (VK_LINES_OFFSET + VK_LINES_BYTES)
#define VK_STAGING_BYTES  (VK_PICTURE_OFFSET + VK_PICTURE_BYTES)

/* How long the command buffer of the frame before is waited for before a
 * frame goes without its picture: it is done long before, unless the device
 * is lost */
#define VK_IDLE_TIMEOUT_NS 2000000000u

typedef struct vk_texture
{
   VkImage image;
   VkImageView view;
   VkDeviceMemory memory;
} vk_texture_t;

typedef struct vk_target
{
   vk_texture_t texture;
   VkFramebuffer framebuffer;
   uint32_t size;               /* RHI_PACK, 0 for none */
   uint32_t used;               /* the frame it was last drawn in */
   struct retro_vulkan_image handed;
} vk_target_t;

static struct retro_hw_render_callback vk_hw;
static const struct retro_hw_render_interface_vulkan *vk_interface;
static retro_log_printf_t vk_log;
static VkDevice vk_device;
static bool vk_ready;

static VkPhysicalDeviceMemoryProperties vk_memory;
static vk_texture_t vk_layers, vk_lines, vk_picture;
static vk_target_t vk_targets[VK_TARGETS];
static VkBuffer vk_staging;
static VkDeviceMemory vk_staging_memory;
static uint8_t *vk_staging_map;
static bool vk_staging_flush;   /* its memory is not coherent */
static VkSampler vk_sampler;
static VkDescriptorSetLayout vk_set_layout;
static VkPipelineLayout vk_pipeline_layout;
static VkDescriptorPool vk_descriptor_pool;
static VkDescriptorSet vk_mix_set, vk_blit_set;
static VkRenderPass vk_render_pass;
static VkPipeline vk_mix_pipeline, vk_blit_pipeline;
static VkCommandPool vk_command_pool;
static VkCommandBuffer vk_command;
static VkFence vk_fence;
static bool vk_pending;         /* vk_command is with the device */
static uint32_t vk_frame_count;
static rhi_frame_t vk_frame;

static bool vk_load(void)
{
   bool ok = true;

#define VK_LOAD_INSTANCE(name) \
   vk##name = (PFN_vk##name)vk_interface->get_instance_proc_addr(vk_interface->instance, "vk" #name); \
   ok = ok && vk##name;
#define VK_LOAD_DEVICE(name) \
   vk##name = (PFN_vk##name)vk_interface->get_device_proc_addr(vk_device, "vk" #name); \
   ok = ok && vk##name;
   VK_FUNCS_INSTANCE(VK_LOAD_INSTANCE)
   VK_FUNCS_DEVICE(VK_LOAD_DEVICE)
#undef VK_LOAD_INSTANCE
#undef VK_LOAD_DEVICE
   return ok;
}

/* The index of a memory type of @types with all of @flags, or -1 */
static int vk_memory_type(uint32_t types, VkMemoryPropertyFlags flags)
{
   uint32_t i;

   for (i = 0; i < vk_memory.memoryTypeCount; i++)
   {
      if ((types & (1u << i)) && (vk_memory.memoryTypes[i].propertyFlags & flags) == flags)
         return (int)i;
   }
   return -1;
}

static void vk_texture_destroy(vk_texture_t *texture)
{
   if (texture->view)
      vkDestroyImageView(vk_device, texture->view, NULL);
   if (texture->image)
      vkDestroyImage(vk_device, texture->image, NULL);
   if (texture->memory)
      vkFreeMemory(vk_device, texture->memory, NULL);
   texture->view   = VK_NULL_HANDLE;
   texture->image  = VK_NULL_HANDLE;
   texture->memory = VK_NULL_HANDLE;
}

/* A texture of one level. @view_info, if not NULL, is filled with what the
 * view was made of. */
static bool vk_texture_create(vk_texture_t *texture, VkFormat format, unsigned width, unsigned height, unsigned layers,
      VkImageUsageFlags usage, VkImageViewCreateInfo *view_info)
{
   VkImageCreateInfo info;
   VkImageViewCreateInfo view;
   VkMemoryAllocateInfo alloc;
   VkMemoryRequirements requirements;
   int type;

   info.sType                 = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.pNext                 = NULL;
   info.flags                 = 0;
   info.imageType             = VK_IMAGE_TYPE_2D;
   info.format                = format;
   info.extent.width          = width;
   info.extent.height         = height;
   info.extent.depth          = 1;
   info.mipLevels             = 1;
   info.arrayLayers           = layers;
   info.samples               = VK_SAMPLE_COUNT_1_BIT;
   info.tiling                = VK_IMAGE_TILING_OPTIMAL;
   info.usage                 = usage;
   info.sharingMode           = VK_SHARING_MODE_EXCLUSIVE;
   info.queueFamilyIndexCount = 0;
   info.pQueueFamilyIndices   = NULL;
   info.initialLayout         = VK_IMAGE_LAYOUT_UNDEFINED;
   if (vkCreateImage(vk_device, &info, NULL, &texture->image) != VK_SUCCESS)
      return false;

   vkGetImageMemoryRequirements(vk_device, texture->image, &requirements);
   type = vk_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (type < 0)
      type = vk_memory_type(requirements.memoryTypeBits, 0);
   alloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   alloc.pNext           = NULL;
   alloc.allocationSize  = requirements.size;
   alloc.memoryTypeIndex = (uint32_t)type;
   if (     type < 0
         || vkAllocateMemory(vk_device, &alloc, NULL, &texture->memory) != VK_SUCCESS
         || vkBindImageMemory(vk_device, texture->image, texture->memory, 0) != VK_SUCCESS)
      return false;

   view.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   view.pNext                           = NULL;
   view.flags                           = 0;
   view.image                           = texture->image;
   view.viewType                        = (layers > 1) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
   view.format                          = format;
   view.components.r                    = VK_COMPONENT_SWIZZLE_R;
   view.components.g                    = VK_COMPONENT_SWIZZLE_G;
   view.components.b                    = VK_COMPONENT_SWIZZLE_B;
   view.components.a                    = VK_COMPONENT_SWIZZLE_A;
   view.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
   view.subresourceRange.baseMipLevel   = 0;
   view.subresourceRange.levelCount     = 1;
   view.subresourceRange.baseArrayLayer = 0;
   view.subresourceRange.layerCount     = layers;
   if (view_info)
      *view_info = view;
   return vkCreateImageView(vk_device, &view, NULL, &texture->view) == VK_SUCCESS;
}

static void vk_barrier(VkImage image, unsigned layers, VkImageLayout from, VkImageLayout to,
      VkAccessFlags from_access, VkAccessFlags to_access, VkPipelineStageFlags from_stage, VkPipelineStageFlags to_stage)
{
   VkImageMemoryBarrier barrier;

   barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
   barrier.pNext                           = NULL;
   barrier.srcAccessMask                   = from_access;
   barrier.dstAccessMask                   = to_access;
   barrier.oldLayout                       = from;
   barrier.newLayout                       = to;
   barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
   barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
   barrier.image                           = image;
   barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
   barrier.subresourceRange.baseMipLevel   = 0;
   barrier.subresourceRange.levelCount     = 1;
   barrier.subresourceRange.baseArrayLayer = 0;
   barrier.subresourceRange.layerCount     = layers;
   vkCmdPipelineBarrier(vk_command, from_stage, to_stage, 0, 0, NULL, 0, NULL, 1, &barrier);
}

/* A texture the shaders read is in that layout between the frames */
static void vk_to_copy(const vk_texture_t *texture, unsigned layers)
{
   vk_barrier(texture->image, layers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
}

static void vk_to_read(const vk_texture_t *texture, unsigned layers)
{
   vk_barrier(texture->image, layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

/* Rows of the mapped buffer into a texture: @width texels of each, in rows
 * RHI_FRAME_W (or @pitch) texels apart */
static void vk_copy(const vk_texture_t *texture, VkDeviceSize offset, unsigned pitch, unsigned layer,
      unsigned y, unsigned width, unsigned height)
{
   VkBufferImageCopy region;

   region.bufferOffset                    = offset;
   region.bufferRowLength                 = pitch;
   region.bufferImageHeight               = 0;
   region.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
   region.imageSubresource.mipLevel       = 0;
   region.imageSubresource.baseArrayLayer = layer;
   region.imageSubresource.layerCount     = 1;
   region.imageOffset.x                   = 0;
   region.imageOffset.y                   = (int32_t)y;
   region.imageOffset.z                   = 0;
   region.imageExtent.width               = width;
   region.imageExtent.height              = height;
   region.imageExtent.depth               = 1;
   vkCmdCopyBufferToImage(vk_command, vk_staging, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

static bool vk_begin(void)
{
   VkCommandBufferBeginInfo begin;

   begin.sType            = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   begin.pNext            = NULL;
   begin.flags            = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   begin.pInheritanceInfo = NULL;
   return vkBeginCommandBuffer(vk_command, &begin) == VK_SUCCESS;
}

static bool vk_submit(void)
{
   VkSubmitInfo submit;
   VkResult result;

   if (vkEndCommandBuffer(vk_command) != VK_SUCCESS)
      return false;

   submit.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
   submit.pNext                = NULL;
   submit.waitSemaphoreCount   = 0;
   submit.pWaitSemaphores      = NULL;
   submit.pWaitDstStageMask    = NULL;
   submit.commandBufferCount   = 1;
   submit.pCommandBuffers      = &vk_command;
   submit.signalSemaphoreCount = 0;
   submit.pSignalSemaphores    = NULL;

   vk_interface->lock_queue(vk_interface->handle);
   result = vkQueueSubmit(vk_interface->queue, 1, &submit, vk_fence);
   vk_interface->unlock_queue(vk_interface->handle);
   vk_pending = (result == VK_SUCCESS);
   return vk_pending;
}

/* Whether the frame before is done with the buffer and the command buffer */
static bool vk_idle(void)
{
   if (vk_pending)
   {
      if (vkWaitForFences(vk_device, 1, &vk_fence, VK_TRUE, VK_IDLE_TIMEOUT_NS) != VK_SUCCESS)
         return false;
      vkResetFences(vk_device, 1, &vk_fence);
      vk_pending = false;
   }
   return true;
}

static void vk_target_destroy(vk_target_t *target)
{
   if (target->framebuffer)
      vkDestroyFramebuffer(vk_device, target->framebuffer, NULL);
   target->framebuffer = VK_NULL_HANDLE;
   vk_texture_destroy(&target->texture);
   target->size = 0;
}

/* The picture of a size: one of those kept, or a new one in place of the one
 * that went unused the longest. Sizes change when a game changes its screen
 * mode, not in play. */
static vk_target_t *vk_target(uint32_t size)
{
   vk_target_t *target = &vk_targets[0];
   VkFramebufferCreateInfo info;
   unsigned i;

   for (i = 0; i < VK_TARGETS; i++)
   {
      if (vk_targets[i].size == size)
         return &vk_targets[i];
      if (!vk_targets[i].size || (target->size && (vk_frame_count - vk_targets[i].used) > (vk_frame_count - target->used)))
         target = &vk_targets[i];
   }

   /* The frontend can still be showing the one that goes */
   if (target->size)
   {
      vkDeviceWaitIdle(vk_device);
      vk_target_destroy(target);
   }

   if (!vk_texture_create(&target->texture, VK_FORMAT_R8G8B8A8_UNORM, RHI_X(size), RHI_Y(size), 1,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            &target->handed.create_info))
   {
      vk_target_destroy(target);
      return NULL;
   }
   target->handed.image_view   = target->texture.view;
   target->handed.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

   info.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
   info.pNext           = NULL;
   info.flags           = 0;
   info.renderPass      = vk_render_pass;
   info.attachmentCount = 1;
   info.pAttachments    = &target->texture.view;
   info.width           = RHI_X(size);
   info.height          = RHI_Y(size);
   info.layers          = 1;
   if (vkCreateFramebuffer(vk_device, &info, NULL, &target->framebuffer) != VK_SUCCESS)
   {
      vk_target_destroy(target);
      return NULL;
   }
   target->size = size;
   return target;
}

static VkPipeline vk_pipeline(VkShaderModule vertex, VkShaderModule fragment)
{
   static const VkDynamicState dynamic_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
   VkPipelineShaderStageCreateInfo stages[2];
   VkPipelineVertexInputStateCreateInfo vertex_input;
   VkPipelineInputAssemblyStateCreateInfo assembly;
   VkPipelineViewportStateCreateInfo viewport;
   VkPipelineRasterizationStateCreateInfo raster;
   VkPipelineMultisampleStateCreateInfo multisample;
   VkPipelineColorBlendAttachmentState attachment;
   VkPipelineColorBlendStateCreateInfo blend;
   VkPipelineDynamicStateCreateInfo dynamic;
   VkGraphicsPipelineCreateInfo info;
   VkPipeline pipeline = VK_NULL_HANDLE;
   unsigned i;

   for (i = 0; i < 2; i++)
   {
      stages[i].sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].pNext               = NULL;
      stages[i].flags               = 0;
      stages[i].stage               = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
      stages[i].module              = i ? fragment : vertex;
      stages[i].pName               = "main";
      stages[i].pSpecializationInfo = NULL;
   }

   vertex_input.sType                           = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
   vertex_input.pNext                           = NULL;
   vertex_input.flags                           = 0;
   vertex_input.vertexBindingDescriptionCount   = 0;
   vertex_input.pVertexBindingDescriptions      = NULL;
   vertex_input.vertexAttributeDescriptionCount = 0;
   vertex_input.pVertexAttributeDescriptions    = NULL;

   assembly.sType                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
   assembly.pNext                  = NULL;
   assembly.flags                  = 0;
   assembly.topology               = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   assembly.primitiveRestartEnable = VK_FALSE;

   viewport.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
   viewport.pNext         = NULL;
   viewport.flags         = 0;
   viewport.viewportCount = 1;
   viewport.pViewports    = NULL;
   viewport.scissorCount  = 1;
   viewport.pScissors     = NULL;

   raster.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   raster.pNext                   = NULL;
   raster.flags                   = 0;
   raster.depthClampEnable        = VK_FALSE;
   raster.rasterizerDiscardEnable = VK_FALSE;
   raster.polygonMode             = VK_POLYGON_MODE_FILL;
   raster.cullMode                = VK_CULL_MODE_NONE;
   raster.frontFace               = VK_FRONT_FACE_COUNTER_CLOCKWISE;
   raster.depthBiasEnable         = VK_FALSE;
   raster.depthBiasConstantFactor = 0.0f;
   raster.depthBiasClamp          = 0.0f;
   raster.depthBiasSlopeFactor    = 0.0f;
   raster.lineWidth               = 1.0f;

   multisample.sType                 = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
   multisample.pNext                 = NULL;
   multisample.flags                 = 0;
   multisample.rasterizationSamples  = VK_SAMPLE_COUNT_1_BIT;
   multisample.sampleShadingEnable   = VK_FALSE;
   multisample.minSampleShading      = 0.0f;
   multisample.pSampleMask           = NULL;
   multisample.alphaToCoverageEnable = VK_FALSE;
   multisample.alphaToOneEnable      = VK_FALSE;

   attachment.blendEnable         = VK_FALSE;
   attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
   attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
   attachment.colorBlendOp        = VK_BLEND_OP_ADD;
   attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
   attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
   attachment.alphaBlendOp        = VK_BLEND_OP_ADD;
   attachment.colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

   blend.sType             = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
   blend.pNext             = NULL;
   blend.flags             = 0;
   blend.logicOpEnable     = VK_FALSE;
   blend.logicOp           = VK_LOGIC_OP_COPY;
   blend.attachmentCount   = 1;
   blend.pAttachments      = &attachment;
   blend.blendConstants[0] = 0.0f;
   blend.blendConstants[1] = 0.0f;
   blend.blendConstants[2] = 0.0f;
   blend.blendConstants[3] = 0.0f;

   dynamic.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
   dynamic.pNext             = NULL;
   dynamic.flags             = 0;
   dynamic.dynamicStateCount = 2;
   dynamic.pDynamicStates    = dynamic_states;

   info.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
   info.pNext               = NULL;
   info.flags               = 0;
   info.stageCount          = 2;
   info.pStages             = stages;
   info.pVertexInputState   = &vertex_input;
   info.pInputAssemblyState = &assembly;
   info.pTessellationState  = NULL;
   info.pViewportState      = &viewport;
   info.pRasterizationState = &raster;
   info.pMultisampleState   = &multisample;
   info.pDepthStencilState  = NULL;
   info.pColorBlendState    = &blend;
   info.pDynamicState       = &dynamic;
   info.layout              = vk_pipeline_layout;
   info.renderPass          = vk_render_pass;
   info.subpass             = 0;
   info.basePipelineHandle  = VK_NULL_HANDLE;
   info.basePipelineIndex   = -1;
   if (vkCreateGraphicsPipelines(vk_device, VK_NULL_HANDLE, 1, &info, NULL, &pipeline) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return pipeline;
}

static VkShaderModule vk_shader(const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo info;
   VkShaderModule module = VK_NULL_HANDLE;

   info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
   info.pNext    = NULL;
   info.flags    = 0;
   info.codeSize = size;
   info.pCode    = code;
   if (vkCreateShaderModule(vk_device, &info, NULL, &module) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return module;
}

static void vk_destroy(void)
{
   unsigned i;

   if (vk_device && vkDeviceWaitIdle)
   {
      vkDeviceWaitIdle(vk_device);

      for (i = 0; i < VK_TARGETS; i++)
         vk_target_destroy(&vk_targets[i]);
      vk_texture_destroy(&vk_layers);
      vk_texture_destroy(&vk_lines);
      vk_texture_destroy(&vk_picture);
      if (vk_mix_pipeline)
         vkDestroyPipeline(vk_device, vk_mix_pipeline, NULL);
      if (vk_blit_pipeline)
         vkDestroyPipeline(vk_device, vk_blit_pipeline, NULL);
      if (vk_render_pass)
         vkDestroyRenderPass(vk_device, vk_render_pass, NULL);
      if (vk_descriptor_pool)
         vkDestroyDescriptorPool(vk_device, vk_descriptor_pool, NULL);
      if (vk_pipeline_layout)
         vkDestroyPipelineLayout(vk_device, vk_pipeline_layout, NULL);
      if (vk_set_layout)
         vkDestroyDescriptorSetLayout(vk_device, vk_set_layout, NULL);
      if (vk_sampler)
         vkDestroySampler(vk_device, vk_sampler, NULL);
      if (vk_fence)
         vkDestroyFence(vk_device, vk_fence, NULL);
      if (vk_command_pool)
         vkDestroyCommandPool(vk_device, vk_command_pool, NULL);
      if (vk_staging_map)
         vkUnmapMemory(vk_device, vk_staging_memory);
      if (vk_staging)
         vkDestroyBuffer(vk_device, vk_staging, NULL);
      if (vk_staging_memory)
         vkFreeMemory(vk_device, vk_staging_memory, NULL);
   }

   vk_mix_pipeline    = VK_NULL_HANDLE;
   vk_blit_pipeline   = VK_NULL_HANDLE;
   vk_render_pass     = VK_NULL_HANDLE;
   vk_descriptor_pool = VK_NULL_HANDLE;
   vk_pipeline_layout = VK_NULL_HANDLE;
   vk_set_layout      = VK_NULL_HANDLE;
   vk_sampler         = VK_NULL_HANDLE;
   vk_fence           = VK_NULL_HANDLE;
   vk_command_pool    = VK_NULL_HANDLE;
   vk_command         = VK_NULL_HANDLE;
   vk_staging         = VK_NULL_HANDLE;
   vk_staging_memory  = VK_NULL_HANDLE;
   vk_staging_map     = NULL;
   vk_device          = VK_NULL_HANDLE;
   vk_interface       = NULL;
   vk_pending         = false;
   vk_ready           = false;
   memset(&vk_frame, 0, sizeof(vk_frame));
}

static bool vk_create(void)
{
   static const VkFormat formats[3] = { VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R8G8B8A8_UNORM };
   VkShaderModule quad, mix, blit;
   unsigned i;

   vkGetPhysicalDeviceMemoryProperties(vk_interface->gpu, &vk_memory);
   for (i = 0; i < 3; i++)
   {
      VkFormatProperties properties;

      vkGetPhysicalDeviceFormatProperties(vk_interface->gpu, formats[i], &properties);
      if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
         return false;
   }

   /* The lent frame's memory, and the software renderer's pixels after it */
   {
      VkBufferCreateInfo info;
      VkMemoryAllocateInfo alloc;
      VkMemoryRequirements requirements;
      void *map = NULL;
      int type;

      info.sType                 = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
      info.pNext                 = NULL;
      info.flags                 = 0;
      info.size                  = VK_STAGING_BYTES;
      info.usage                 = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      info.sharingMode           = VK_SHARING_MODE_EXCLUSIVE;
      info.queueFamilyIndexCount = 0;
      info.pQueueFamilyIndices   = NULL;
      if (vkCreateBuffer(vk_device, &info, NULL, &vk_staging) != VK_SUCCESS)
         return false;

      vkGetBufferMemoryRequirements(vk_device, vk_staging, &requirements);
      type = vk_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      vk_staging_flush = (type < 0);
      if (type < 0)
         type = vk_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
      alloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      alloc.pNext           = NULL;
      alloc.allocationSize  = requirements.size;
      alloc.memoryTypeIndex = (uint32_t)type;
      if (     type < 0
            || vkAllocateMemory(vk_device, &alloc, NULL, &vk_staging_memory) != VK_SUCCESS
            || vkBindBufferMemory(vk_device, vk_staging, vk_staging_memory, 0) != VK_SUCCESS
            || vkMapMemory(vk_device, vk_staging_memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS)
         return false;
      vk_staging_map = (uint8_t*)map;
      /* A row of a frame before the first has no line */
      memset(vk_staging_map, 0, (size_t)VK_STAGING_BYTES);
      for (i = 0; i < RHI_LAYERS; i++)
         vk_frame.layer[i] = (uint64_t*)(vk_staging_map + VK_LAYER_BYTES * i);
      vk_frame.lines = (uint32_t*)(vk_staging_map + VK_LINES_OFFSET);
   }

   if (     !vk_texture_create(&vk_layers, VK_FORMAT_R32G32_UINT, RHI_FRAME_W, RHI_FRAME_H, RHI_LAYERS,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL)
         || !vk_texture_create(&vk_lines, VK_FORMAT_R32G32B32A32_UINT, RHI_LINE_WORDS / 4, RHI_FRAME_H, 1,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL)
         || !vk_texture_create(&vk_picture, VK_FORMAT_R8G8B8A8_UNORM, RHI_FRAME_W, RHI_FRAME_H, 1,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL))
      return false;

   {
      VkSamplerCreateInfo info;

      info.sType                   = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
      info.pNext                   = NULL;
      info.flags                   = 0;
      info.magFilter               = VK_FILTER_NEAREST;
      info.minFilter               = VK_FILTER_NEAREST;
      info.mipmapMode              = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      info.addressModeU            = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      info.addressModeV            = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      info.addressModeW            = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      info.mipLodBias              = 0.0f;
      info.anisotropyEnable        = VK_FALSE;
      info.maxAnisotropy           = 1.0f;
      info.compareEnable           = VK_FALSE;
      info.compareOp               = VK_COMPARE_OP_ALWAYS;
      info.minLod                  = 0.0f;
      info.maxLod                  = 0.0f;
      info.borderColor             = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
      info.unnormalizedCoordinates = VK_FALSE;
      if (vkCreateSampler(vk_device, &info, NULL, &vk_sampler) != VK_SUCCESS)
         return false;
   }

   /* One layout for both programs: the mix reads both bindings, the blit the
    * first */
   {
      VkDescriptorSetLayoutBinding bindings[2];
      VkDescriptorSetLayoutCreateInfo info;
      VkPushConstantRange range;
      VkPipelineLayoutCreateInfo layout;
      VkDescriptorPoolSize size;
      VkDescriptorPoolCreateInfo pool;
      VkDescriptorSetAllocateInfo alloc;
      VkDescriptorSetLayout layouts[2];
      VkDescriptorSet sets[2];
      VkDescriptorImageInfo images[4];
      VkWriteDescriptorSet writes[4];

      for (i = 0; i < 2; i++)
      {
         bindings[i].binding            = i;
         bindings[i].descriptorType     = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         bindings[i].descriptorCount    = 1;
         bindings[i].stageFlags         = VK_SHADER_STAGE_FRAGMENT_BIT;
         bindings[i].pImmutableSamplers = NULL;
      }
      info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      info.pNext        = NULL;
      info.flags        = 0;
      info.bindingCount = 2;
      info.pBindings    = bindings;
      if (vkCreateDescriptorSetLayout(vk_device, &info, NULL, &vk_set_layout) != VK_SUCCESS)
         return false;

      range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      range.offset     = 0;
      range.size       = 4 * sizeof(int32_t);
      layout.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
      layout.pNext                  = NULL;
      layout.flags                  = 0;
      layout.setLayoutCount         = 1;
      layout.pSetLayouts            = &vk_set_layout;
      layout.pushConstantRangeCount = 1;
      layout.pPushConstantRanges    = &range;
      if (vkCreatePipelineLayout(vk_device, &layout, NULL, &vk_pipeline_layout) != VK_SUCCESS)
         return false;

      size.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      size.descriptorCount = 4;
      pool.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
      pool.pNext         = NULL;
      pool.flags         = 0;
      pool.maxSets       = 2;
      pool.poolSizeCount = 1;
      pool.pPoolSizes    = &size;
      if (vkCreateDescriptorPool(vk_device, &pool, NULL, &vk_descriptor_pool) != VK_SUCCESS)
         return false;

      layouts[0] = layouts[1] = vk_set_layout;
      alloc.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      alloc.pNext              = NULL;
      alloc.descriptorPool     = vk_descriptor_pool;
      alloc.descriptorSetCount = 2;
      alloc.pSetLayouts        = layouts;
      if (vkAllocateDescriptorSets(vk_device, &alloc, sets) != VK_SUCCESS)
         return false;
      vk_mix_set  = sets[0];
      vk_blit_set = sets[1];

      /* mix: layers, lines. blit: picture, and lines for the binding it
       * does not read. */
      images[0].imageView = vk_layers.view;
      images[1].imageView = vk_lines.view;
      images[2].imageView = vk_picture.view;
      images[3].imageView = vk_lines.view;
      for (i = 0; i < 4; i++)
      {
         images[i].sampler     = vk_sampler;
         images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

         writes[i].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
         writes[i].pNext            = NULL;
         writes[i].dstSet           = sets[i >> 1];
         writes[i].dstBinding       = i & 1;
         writes[i].dstArrayElement  = 0;
         writes[i].descriptorCount  = 1;
         writes[i].descriptorType   = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         writes[i].pImageInfo       = &images[i];
         writes[i].pBufferInfo      = NULL;
         writes[i].pTexelBufferView = NULL;
      }
      vkUpdateDescriptorSets(vk_device, 4, writes, 0, NULL);
   }

   /* The picture: nothing of it is kept, and it is read by the frontend */
   {
      VkAttachmentDescription attachment;
      VkAttachmentReference reference;
      VkSubpassDescription subpass;
      VkRenderPassCreateInfo info;

      attachment.flags          = 0;
      attachment.format         = VK_FORMAT_R8G8B8A8_UNORM;
      attachment.samples        = VK_SAMPLE_COUNT_1_BIT;
      attachment.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      attachment.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
      attachment.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      attachment.initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
      attachment.finalLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      reference.attachment = 0;
      reference.layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

      subpass.flags                   = 0;
      subpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
      subpass.inputAttachmentCount    = 0;
      subpass.pInputAttachments       = NULL;
      subpass.colorAttachmentCount    = 1;
      subpass.pColorAttachments       = &reference;
      subpass.pResolveAttachments     = NULL;
      subpass.pDepthStencilAttachment = NULL;
      subpass.preserveAttachmentCount = 0;
      subpass.pPreserveAttachments    = NULL;

      info.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
      info.pNext           = NULL;
      info.flags           = 0;
      info.attachmentCount = 1;
      info.pAttachments    = &attachment;
      info.subpassCount    = 1;
      info.pSubpasses      = &subpass;
      info.dependencyCount = 0;
      info.pDependencies   = NULL;
      if (vkCreateRenderPass(vk_device, &info, NULL, &vk_render_pass) != VK_SUCCESS)
         return false;
   }

   quad = vk_shader(rhi_spirv_quad_vert, sizeof(rhi_spirv_quad_vert));
   mix  = vk_shader(rhi_spirv_mix_frag, sizeof(rhi_spirv_mix_frag));
   blit = vk_shader(rhi_spirv_blit_frag, sizeof(rhi_spirv_blit_frag));
   if (quad && mix && blit)
   {
      vk_mix_pipeline  = vk_pipeline(quad, mix);
      vk_blit_pipeline = vk_pipeline(quad, blit);
   }
   if (quad)
      vkDestroyShaderModule(vk_device, quad, NULL);
   if (mix)
      vkDestroyShaderModule(vk_device, mix, NULL);
   if (blit)
      vkDestroyShaderModule(vk_device, blit, NULL);
   if (!vk_mix_pipeline || !vk_blit_pipeline)
      return false;

   {
      VkCommandPoolCreateInfo pool;
      VkCommandBufferAllocateInfo alloc;
      VkFenceCreateInfo fence;

      pool.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
      pool.pNext            = NULL;
      pool.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pool.queueFamilyIndex = vk_interface->queue_index;
      if (vkCreateCommandPool(vk_device, &pool, NULL, &vk_command_pool) != VK_SUCCESS)
         return false;

      alloc.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      alloc.pNext              = NULL;
      alloc.commandPool        = vk_command_pool;
      alloc.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      alloc.commandBufferCount = 1;
      if (vkAllocateCommandBuffers(vk_device, &alloc, &vk_command) != VK_SUCCESS)
         return false;

      fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      fence.pNext = NULL;
      fence.flags = 0;
      if (vkCreateFence(vk_device, &fence, NULL, &vk_fence) != VK_SUCCESS)
         return false;
   }

   /* The textures the shaders read, to the layout they are in between frames */
   if (!vk_begin())
      return false;
   vk_barrier(vk_layers.image, RHI_LAYERS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   vk_barrier(vk_lines.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   vk_barrier(vk_picture.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   return vk_submit();
}

static bool vk_reset(retro_environment_t env, retro_log_printf_t log)
{
   const struct retro_hw_render_interface_vulkan *iface = NULL;

   vk_destroy();
   vk_log = log;

   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN
         || iface->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Vulkan: the frontend has no render interface of version %u.\n", RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION);
      return false;
   }
   vk_interface = iface;
   vk_device    = iface->device;

   if (!vk_load() || !vk_create())
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Vulkan: the renderer cannot be made on this device.\n");
      vk_destroy();
      return false;
   }
   vk_ready = true;
   return true;
}

static unsigned vk_caps(void)
{
   return vk_ready ? RHI_CAP_MIX : 0;
}

static const rhi_frame_t *vk_frame_begin(void)
{
   return (vk_ready && vk_idle()) ? &vk_frame : NULL;
}

static void vk_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);
   VkRenderPassBeginInfo pass;
   VkViewport viewport;
   VkRect2D scissor;
   vk_target_t *target;
   int32_t crop[4];

   if (!vk_ready || !w || !h || !vk_idle())
      return;
   target = vk_target(present->size);
   if (!target || !vk_begin())
      return;
   vk_frame_count++;
   target->used = vk_frame_count;

   if (present->pixels)
   {
      memcpy(vk_staging_map + VK_PICTURE_OFFSET + (size_t)y * RHI_FRAME_W * sizeof(uint32_t),
            present->pixels + (size_t)y * RHI_FRAME_W, (size_t)h * RHI_FRAME_W * sizeof(uint32_t));
      vk_to_copy(&vk_picture, 1);
      vk_copy(&vk_picture, VK_PICTURE_OFFSET + (VkDeviceSize)y * RHI_FRAME_W * sizeof(uint32_t), RHI_FRAME_W, 0, y, RHI_FRAME_W, h);
      vk_to_read(&vk_picture, 1);
   }
   else
   {
      const uint32_t *line = vk_frame.lines + (y * RHI_LINE_WORDS);
      unsigned layers = 0, width = 0, first = y, last = y, layer, row;

      /* A row can show the dots of one that is not shown itself */
      for (row = 0; row < h; row++, line += RHI_LINE_WORDS)
      {
         if (!(line[RHI_LINE_FLAGS] & RHI_FLAG_VALID) || line[RHI_LINE_ROW] >= RHI_FRAME_H)
            continue;
         layers |= line[RHI_LINE_FLAGS] >> RHI_FLAG_LAYER_SHIFT;
         if (RHI_Y(line[RHI_LINE_SPAN]) > width)
            width = RHI_Y(line[RHI_LINE_SPAN]);
         if (line[RHI_LINE_ROW] < first)
            first = line[RHI_LINE_ROW];
         if (line[RHI_LINE_ROW] > last)
            last = line[RHI_LINE_ROW];
      }

      vk_to_copy(&vk_lines, 1);
      vk_copy(&vk_lines, VK_LINES_OFFSET + (VkDeviceSize)y * RHI_LINE_WORDS * sizeof(uint32_t), RHI_LINE_WORDS / 4, 0, y, RHI_LINE_WORDS / 4, h);
      vk_to_read(&vk_lines, 1);
      if (width)
      {
         vk_to_copy(&vk_layers, RHI_LAYERS);
         for (layer = 0; layer < RHI_LAYERS; layer++)
         {
            if ((layers >> layer) & 1)
               vk_copy(&vk_layers, VK_LAYER_BYTES * layer + (VkDeviceSize)first * RHI_FRAME_W * sizeof(uint64_t), RHI_FRAME_W,
                     layer, first, width, last + 1 - first);
         }
         vk_to_read(&vk_layers, RHI_LAYERS);
      }
   }

   if (vk_staging_flush)
   {
      VkMappedMemoryRange range;

      range.sType  = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
      range.pNext  = NULL;
      range.memory = vk_staging_memory;
      range.offset = 0;
      range.size   = VK_WHOLE_SIZE;
      vkFlushMappedMemoryRanges(vk_device, 1, &range);
   }

   pass.sType                    = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   pass.pNext                    = NULL;
   pass.renderPass               = vk_render_pass;
   pass.framebuffer              = target->framebuffer;
   pass.renderArea.offset.x      = 0;
   pass.renderArea.offset.y      = 0;
   pass.renderArea.extent.width  = w;
   pass.renderArea.extent.height = h;
   pass.clearValueCount          = 0;
   pass.pClearValues             = NULL;
   vkCmdBeginRenderPass(vk_command, &pass, VK_SUBPASS_CONTENTS_INLINE);

   viewport.x        = 0.0f;
   viewport.y        = 0.0f;
   viewport.width    = (float)w;
   viewport.height   = (float)h;
   viewport.minDepth = 0.0f;
   viewport.maxDepth = 1.0f;
   scissor.offset.x      = 0;
   scissor.offset.y      = 0;
   scissor.extent.width  = w;
   scissor.extent.height = h;
   vkCmdSetViewport(vk_command, 0, 1, &viewport);
   vkCmdSetScissor(vk_command, 0, 1, &scissor);

   /* The target's first row is the top one */
   crop[0] = (int32_t)x;
   crop[1] = (int32_t)y;
   crop[2] = 1;
   crop[3] = 0;
   vkCmdBindPipeline(vk_command, VK_PIPELINE_BIND_POINT_GRAPHICS, present->pixels ? vk_blit_pipeline : vk_mix_pipeline);
   vkCmdBindDescriptorSets(vk_command, VK_PIPELINE_BIND_POINT_GRAPHICS, vk_pipeline_layout, 0, 1,
         present->pixels ? &vk_blit_set : &vk_mix_set, 0, NULL);
   vkCmdPushConstants(vk_command, vk_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(crop), crop);
   vkCmdDraw(vk_command, 3, 1, 0, 0);
   vkCmdEndRenderPass(vk_command);

   if (vk_submit())
      vk_interface->set_image(vk_interface->handle, &target->handed, 0, NULL, VK_QUEUE_FAMILY_IGNORED);
}

static bool vk_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   memset(&vk_hw, 0, sizeof(vk_hw));
   vk_hw.context_type    = RETRO_HW_CONTEXT_VULKAN;
   vk_hw.version_major   = VK_MAKE_VERSION(1, 0, 18);
   vk_hw.version_minor   = 0;
   vk_hw.context_reset   = reset;
   vk_hw.context_destroy = destroy;
   return env(RETRO_ENVIRONMENT_SET_HW_RENDER, &vk_hw);
}

const rhi_backend_t rhi_backend_vulkan =
{
   "vulkan",
   RETRO_HW_CONTEXT_VULKAN,
   vk_setup,
   vk_reset,
   vk_destroy,
   vk_caps,
   vk_frame_begin,
   vk_present
};
