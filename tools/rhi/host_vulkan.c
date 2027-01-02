/* host.h for Vulkan: a device of the system's Vulkan library (Mesa's lavapipe
 * where there is no GPU) and the frontend's render interface over it. With
 * RHI_TEST_VALIDATION=1 the validation layer is asked for, and what it says
 * fails the test. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro_vulkan.h>

#include "host.h"

#define HOST_W 704
#define HOST_H 576

static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkQueue queue;
static uint32_t queue_family;
static VkCommandPool pool;
static VkCommandBuffer command;
static VkBuffer buffer;
static VkDeviceMemory memory;
static uint8_t *map;
static uint32_t *picture;
static VkDebugReportCallbackEXT report;
static struct retro_hw_render_interface_vulkan interface_vulkan;
static struct retro_vulkan_image image;
static bool image_set;
static unsigned complaints;

static VKAPI_ATTR VkBool32 VKAPI_CALL host_report(VkDebugReportFlagsEXT flags, VkDebugReportObjectTypeEXT type, uint64_t object,
      size_t location, int32_t code, const char *prefix, const char *message, void *user)
{
   (void)flags; (void)type; (void)object; (void)location; (void)code; (void)prefix; (void)user;
   fprintf(stderr, "Vulkan validation: %s\n", message);
   complaints++;
   return VK_FALSE;
}

static void host_set_image(void *handle, const struct retro_vulkan_image *handed, uint32_t num_semaphores,
      const VkSemaphore *semaphores, uint32_t src_queue_family)
{
   (void)handle; (void)num_semaphores; (void)semaphores; (void)src_queue_family;
   image     = *handed;
   image_set = true;
}

static uint32_t host_sync_index(void *handle)
{
   (void)handle;
   return 0;
}

static uint32_t host_sync_mask(void *handle)
{
   (void)handle;
   return 1;
}

static void host_set_command_buffers(void *handle, uint32_t count, const VkCommandBuffer *buffers)
{
   (void)handle; (void)count; (void)buffers;
}

static void host_nothing(void *handle)
{
   (void)handle;
}

static void host_set_semaphore(void *handle, VkSemaphore semaphore)
{
   (void)handle; (void)semaphore;
}

void host_vulkan_close(void)
{
   if (device)
   {
      vkDeviceWaitIdle(device);
      if (map)
         vkUnmapMemory(device, memory);
      if (buffer)
         vkDestroyBuffer(device, buffer, NULL);
      if (memory)
         vkFreeMemory(device, memory, NULL);
      if (pool)
         vkDestroyCommandPool(device, pool, NULL);
      vkDestroyDevice(device, NULL);
   }
   if (instance)
   {
      if (report)
      {
         PFN_vkDestroyDebugReportCallbackEXT destroy =
            (PFN_vkDestroyDebugReportCallbackEXT)vkGetInstanceProcAddr(instance, "vkDestroyDebugReportCallbackEXT");
         if (destroy)
            destroy(instance, report, NULL);
      }
      vkDestroyInstance(instance, NULL);
   }
   free(picture);
   device   = VK_NULL_HANDLE;
   instance = VK_NULL_HANDLE;
   buffer   = VK_NULL_HANDLE;
   memory   = VK_NULL_HANDLE;
   pool     = VK_NULL_HANDLE;
   report   = VK_NULL_HANDLE;
   map      = NULL;
   picture  = NULL;
   if (complaints)
   {
      fprintf(stderr, "host_vulkan: the validation layer complained %u times\n", complaints);
      exit(1);
   }
}

bool host_vulkan_open(void)
{
   static const char *const layers[1] = { "VK_LAYER_KHRONOS_validation" };
   static const char *const extensions[1] = { "VK_EXT_debug_report" };
   const bool validate = getenv("RHI_TEST_VALIDATION") != NULL;
   VkApplicationInfo app;
   VkInstanceCreateInfo instance_info;
   VkDeviceQueueCreateInfo queue_info;
   VkDeviceCreateInfo device_info;
   VkCommandPoolCreateInfo pool_info;
   VkCommandBufferAllocateInfo command_info;
   VkBufferCreateInfo buffer_info;
   VkMemoryAllocateInfo alloc;
   VkMemoryRequirements requirements;
   VkPhysicalDeviceMemoryProperties memory_properties;
   VkPhysicalDevice gpus[8];
   VkQueueFamilyProperties families[16];
   uint32_t count = 8, family_count = 16, i;
   float priority = 1.0f;
   void *mapped = NULL;

   memset(&app, 0, sizeof(app));
   app.sType      = VK_STRUCTURE_TYPE_APPLICATION_INFO;
   app.apiVersion = VK_MAKE_VERSION(1, 0, 0);
   memset(&instance_info, 0, sizeof(instance_info));
   instance_info.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
   instance_info.pApplicationInfo = &app;
   if (validate)
   {
      instance_info.enabledLayerCount       = 1;
      instance_info.ppEnabledLayerNames     = layers;
      instance_info.enabledExtensionCount   = 1;
      instance_info.ppEnabledExtensionNames = extensions;
   }
   if (vkCreateInstance(&instance_info, NULL, &instance) != VK_SUCCESS)
   {
      instance = VK_NULL_HANDLE;
      return false;
   }
   if (validate)
   {
      PFN_vkCreateDebugReportCallbackEXT create =
         (PFN_vkCreateDebugReportCallbackEXT)vkGetInstanceProcAddr(instance, "vkCreateDebugReportCallbackEXT");
      VkDebugReportCallbackCreateInfoEXT report_info;

      memset(&report_info, 0, sizeof(report_info));
      report_info.sType       = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT;
      report_info.flags       = VK_DEBUG_REPORT_ERROR_BIT_EXT | VK_DEBUG_REPORT_WARNING_BIT_EXT | VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT;
      report_info.pfnCallback = host_report;
      if (!create || create(instance, &report_info, NULL, &report) != VK_SUCCESS)
         return false;
   }

   if (vkEnumeratePhysicalDevices(instance, &count, gpus) < 0 || !count)
      return false;
   gpu = gpus[0];
   vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, families);
   for (i = 0; i < family_count; i++)
   {
      if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
         break;
   }
   if (i == family_count)
      return false;
   queue_family = i;

   memset(&queue_info, 0, sizeof(queue_info));
   queue_info.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
   queue_info.queueFamilyIndex = queue_family;
   queue_info.queueCount       = 1;
   queue_info.pQueuePriorities = &priority;
   memset(&device_info, 0, sizeof(device_info));
   device_info.sType                = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
   device_info.queueCreateInfoCount = 1;
   device_info.pQueueCreateInfos    = &queue_info;
   if (vkCreateDevice(gpu, &device_info, NULL, &device) != VK_SUCCESS)
   {
      device = VK_NULL_HANDLE;
      return false;
   }
   vkGetDeviceQueue(device, queue_family, 0, &queue);

   memset(&pool_info, 0, sizeof(pool_info));
   pool_info.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
   pool_info.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   pool_info.queueFamilyIndex = queue_family;
   memset(&command_info, 0, sizeof(command_info));
   command_info.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
   command_info.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   command_info.commandBufferCount = 1;
   if (vkCreateCommandPool(device, &pool_info, NULL, &pool) != VK_SUCCESS)
      return false;
   command_info.commandPool = pool;
   if (vkAllocateCommandBuffers(device, &command_info, &command) != VK_SUCCESS)
      return false;

   memset(&buffer_info, 0, sizeof(buffer_info));
   buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   buffer_info.size  = HOST_W * HOST_H * 4;
   buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   if (vkCreateBuffer(device, &buffer_info, NULL, &buffer) != VK_SUCCESS)
      return false;
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   vkGetPhysicalDeviceMemoryProperties(gpu, &memory_properties);
   for (i = 0; i < memory_properties.memoryTypeCount; i++)
   {
      const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

      if ((requirements.memoryTypeBits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & wanted) == wanted)
         break;
   }
   if (i == memory_properties.memoryTypeCount)
      return false;
   memset(&alloc, 0, sizeof(alloc));
   alloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   alloc.allocationSize  = requirements.size;
   alloc.memoryTypeIndex = i;
   if (     vkAllocateMemory(device, &alloc, NULL, &memory) != VK_SUCCESS
         || vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS
         || vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
      return false;
   map     = (uint8_t*)mapped;
   picture = (uint32_t*)calloc(HOST_W * HOST_H, 4);
   if (!picture)
      return false;

   memset(&interface_vulkan, 0, sizeof(interface_vulkan));
   interface_vulkan.interface_type         = RETRO_HW_RENDER_INTERFACE_VULKAN;
   interface_vulkan.interface_version      = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
   interface_vulkan.instance               = instance;
   interface_vulkan.gpu                    = gpu;
   interface_vulkan.device                 = device;
   interface_vulkan.get_device_proc_addr   = vkGetDeviceProcAddr;
   interface_vulkan.get_instance_proc_addr = vkGetInstanceProcAddr;
   interface_vulkan.queue                  = queue;
   interface_vulkan.queue_index            = queue_family;
   interface_vulkan.set_image              = host_set_image;
   interface_vulkan.get_sync_index         = host_sync_index;
   interface_vulkan.get_sync_index_mask    = host_sync_mask;
   interface_vulkan.set_command_buffers    = host_set_command_buffers;
   interface_vulkan.wait_sync_index        = host_nothing;
   interface_vulkan.lock_queue             = host_nothing;
   interface_vulkan.unlock_queue           = host_nothing;
   interface_vulkan.set_signal_semaphore   = host_set_semaphore;
   image_set = false;
   return true;
}

bool host_vulkan_environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         return device && ((struct retro_hw_render_callback*)data)->context_type == RETRO_HW_CONTEXT_VULKAN;
      case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
         *(const struct retro_hw_render_interface_vulkan**)data = &interface_vulkan;
         return device != VK_NULL_HANDLE;
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = RETRO_HW_CONTEXT_VULKAN;
         return true;
   }
   return false;
}

static void host_barrier(VkImageLayout from, VkImageLayout to)
{
   VkImageMemoryBarrier barrier;

   memset(&barrier, 0, sizeof(barrier));
   barrier.sType                       = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
   barrier.srcAccessMask               = (from == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT;
   barrier.dstAccessMask               = (to == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT;
   barrier.oldLayout                   = from;
   barrier.newLayout                   = to;
   barrier.srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
   barrier.dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
   barrier.image                       = image.create_info.image;
   barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   barrier.subresourceRange.levelCount = 1;
   barrier.subresourceRange.layerCount = 1;
   vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
}

const uint32_t *host_vulkan_read(unsigned width, unsigned height)
{
   VkCommandBufferBeginInfo begin;
   VkBufferImageCopy region;
   VkSubmitInfo submit;
   unsigned i;

   if (!image_set || width > HOST_W || height > HOST_H || image.create_info.format != VK_FORMAT_R8G8B8A8_UNORM)
      return NULL;

   memset(&begin, 0, sizeof(begin));
   begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   vkBeginCommandBuffer(command, &begin);
   host_barrier(image.image_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   memset(&region, 0, sizeof(region));
   region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   region.imageSubresource.layerCount = 1;
   region.imageExtent.width           = width;
   region.imageExtent.height          = height;
   region.imageExtent.depth           = 1;
   vkCmdCopyImageToBuffer(command, image.create_info.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
   host_barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image_layout);
   vkEndCommandBuffer(command);

   memset(&submit, 0, sizeof(submit));
   submit.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
   submit.commandBufferCount = 1;
   submit.pCommandBuffers    = &command;
   if (vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(queue) != VK_SUCCESS)
      return NULL;

   for (i = 0; i < width * height; i++)
      picture[i] = ((uint32_t)map[i * 4] << 16) | ((uint32_t)map[i * 4 + 1] << 8) | map[i * 4 + 2];
   return picture;
}
