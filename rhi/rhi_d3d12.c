/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_d3d12.c - the Direct3D 12 renderer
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
** Direct3D 12 on the frontend's device and queue, feature level 11.0.
**
** The shaders are DXIL containers (rhi/shaders/dxil.h) that rslc made of the
** GLSL the other renderers have: there is no HLSL and no compiler. A sampler
** at binding n is the texture of register t<n>, the push block is the
** constants of register b1, all in register space 0.
**
** The lent frame is an upload buffer that stays mapped: the render thread
** writes the layers' dots where the GPU copies them from. There is one such
** buffer and one command list, so a frame waits for the one before it to
** have left the queue (d3d12_idle) before the buffer is written again.
**
** Version 2 of the frontend's interface is needed: the picture is a texture
** of our own for each sync index, handed over with the fence of the commands
** that draw it. Version 1 says nothing of when a texture may be drawn into
** again.
**
** Nothing of d3d12.dll is linked: its one function used here is looked up
** in the library the frontend's device came from.
*/

#define COBJMACROS
#include <stdlib.h>
#include <string.h>

#include "rhi.h"

#include <libretro_d3d12.h>

#include "shaders/dxil.h"

#define D3D12_SYNC_INDICES 32

/* The upload buffer: the layers, the lines as the frame has them, the lines
 * in rows a copy can start at, the software renderer's pixels */
#define D3D12_LAYER_BYTES    ((UINT64)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint64_t))
#define D3D12_LINES_BYTES    ((UINT64)RHI_FRAME_H * RHI_LINE_WORDS * sizeof(uint32_t))
#define D3D12_LINES_OFFSET   (D3D12_LAYER_BYTES * RHI_LAYERS)
#define D3D12_ROWS_PITCH     ((UINT64)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * 2)
#define D3D12_ROWS_OFFSET    (D3D12_LINES_OFFSET + D3D12_LINES_BYTES)
#define D3D12_ROWS_BYTES     (D3D12_ROWS_PITCH * RHI_FRAME_H)
#define D3D12_PICTURE_OFFSET (D3D12_ROWS_OFFSET + D3D12_ROWS_BYTES)
#define D3D12_PICTURE_BYTES  ((UINT64)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint32_t))
#define D3D12_UPLOAD_BYTES   (D3D12_PICTURE_OFFSET + D3D12_PICTURE_BYTES)

/* How long a frame waits for the one before it */
#define D3D12_IDLE_TIMEOUT_MS 2000

/* The C form of a method that returns a struct is not the one the library
 * has: it is called as what it is */
typedef void (STDMETHODCALLTYPE *d3d12_cpu_start_t)(ID3D12DescriptorHeap*, D3D12_CPU_DESCRIPTOR_HANDLE*);
typedef void (STDMETHODCALLTYPE *d3d12_gpu_start_t)(ID3D12DescriptorHeap*, D3D12_GPU_DESCRIPTOR_HANDLE*);
typedef HRESULT (WINAPI *d3d12_serialize_t)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

typedef struct
{
   ID3D12Resource *texture;
   uint32_t size;
} d3d12_target_t;

static struct retro_hw_render_callback d3d12_hw;
static const struct retro_hw_render_interface_d3d12 *d3d12_interface;
static retro_log_printf_t d3d12_log;
static ID3D12Device *d3d12_device;
static ID3D12CommandQueue *d3d12_queue;
static bool d3d12_ready;

static ID3D12CommandAllocator *d3d12_allocator;
static ID3D12GraphicsCommandList *d3d12_list;
static ID3D12Fence *d3d12_fence;
static UINT64 d3d12_fence_value;
static HANDLE d3d12_event;
static ID3D12RootSignature *d3d12_root;
static ID3D12PipelineState *d3d12_mix, *d3d12_blit;
static ID3D12DescriptorHeap *d3d12_views, *d3d12_target_views;
static D3D12_CPU_DESCRIPTOR_HANDLE d3d12_views_cpu, d3d12_target_views_cpu;
static D3D12_GPU_DESCRIPTOR_HANDLE d3d12_views_gpu;
static unsigned d3d12_views_step, d3d12_target_views_step;
static ID3D12Resource *d3d12_layers, *d3d12_lines, *d3d12_picture;
static ID3D12Resource *d3d12_upload;
static uint8_t *d3d12_upload_map;
static d3d12_target_t d3d12_targets[D3D12_SYNC_INDICES];
static rhi_frame_t d3d12_frame;

#define D3D12_RELEASE(type, object) do { if (object) { type##_Release(object); (object) = NULL; } } while (0)

/* The commands given to the queue have left it */
static bool d3d12_idle(void)
{
   if (ID3D12Fence_GetCompletedValue(d3d12_fence) >= d3d12_fence_value)
      return true;
   if (FAILED(ID3D12Fence_SetEventOnCompletion(d3d12_fence, d3d12_fence_value, d3d12_event)))
      return false;
   return WaitForSingleObject(d3d12_event, D3D12_IDLE_TIMEOUT_MS) == WAIT_OBJECT_0;
}

static void d3d12_destroy(void)
{
   unsigned i;

   if (d3d12_ready)
   {
      /* Nothing that is released below may still be in the queue. The
       * frontend has its own reference to a picture it still shows. */
      d3d12_idle();
   }
   d3d12_ready = false;

   for (i = 0; i < D3D12_SYNC_INDICES; i++)
   {
      D3D12_RELEASE(ID3D12Resource, d3d12_targets[i].texture);
      d3d12_targets[i].size = 0;
   }
   if (d3d12_upload && d3d12_upload_map)
      ID3D12Resource_Unmap(d3d12_upload, 0, NULL);
   d3d12_upload_map = NULL;
   D3D12_RELEASE(ID3D12Resource, d3d12_upload);
   D3D12_RELEASE(ID3D12Resource, d3d12_picture);
   D3D12_RELEASE(ID3D12Resource, d3d12_lines);
   D3D12_RELEASE(ID3D12Resource, d3d12_layers);
   D3D12_RELEASE(ID3D12DescriptorHeap, d3d12_target_views);
   D3D12_RELEASE(ID3D12DescriptorHeap, d3d12_views);
   D3D12_RELEASE(ID3D12PipelineState, d3d12_blit);
   D3D12_RELEASE(ID3D12PipelineState, d3d12_mix);
   D3D12_RELEASE(ID3D12RootSignature, d3d12_root);
   D3D12_RELEASE(ID3D12GraphicsCommandList, d3d12_list);
   D3D12_RELEASE(ID3D12CommandAllocator, d3d12_allocator);
   D3D12_RELEASE(ID3D12Fence, d3d12_fence);
   if (d3d12_event)
      CloseHandle(d3d12_event);
   d3d12_event       = NULL;
   d3d12_fence_value = 0;
   d3d12_interface   = NULL;
   d3d12_device      = NULL;
   d3d12_queue       = NULL;
   memset(&d3d12_frame, 0, sizeof(d3d12_frame));
}

static void d3d12_barrier(ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
   D3D12_RESOURCE_BARRIER barrier;

   if (from == to)
      return;
   memset(&barrier, 0, sizeof(barrier));
   barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition.pResource   = resource;
   barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   barrier.Transition.StateBefore = from;
   barrier.Transition.StateAfter  = to;
   ID3D12GraphicsCommandList_ResourceBarrier(d3d12_list, 1, &barrier);
}

/* Rows of the upload buffer into a texture that is a copy's destination */
static void d3d12_copy(ID3D12Resource *texture, DXGI_FORMAT format, UINT64 offset, unsigned pitch, unsigned layer,
      unsigned y, unsigned width, unsigned height)
{
   D3D12_TEXTURE_COPY_LOCATION from, to;

   memset(&from, 0, sizeof(from));
   from.pResource                          = d3d12_upload;
   from.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   from.PlacedFootprint.Offset             = offset;
   from.PlacedFootprint.Footprint.Format   = format;
   from.PlacedFootprint.Footprint.Width    = width;
   from.PlacedFootprint.Footprint.Height   = height;
   from.PlacedFootprint.Footprint.Depth    = 1;
   from.PlacedFootprint.Footprint.RowPitch = pitch;
   memset(&to, 0, sizeof(to));
   to.pResource        = texture;
   to.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   to.SubresourceIndex = layer;
   ID3D12GraphicsCommandList_CopyTextureRegion(d3d12_list, &to, 0, y, 0, &from, NULL);
}

static bool d3d12_resource_create(ID3D12Resource **resource, D3D12_HEAP_TYPE heap, DXGI_FORMAT format,
      UINT64 width, unsigned height, unsigned layers, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
   D3D12_HEAP_PROPERTIES properties;
   D3D12_RESOURCE_DESC desc;

   memset(&properties, 0, sizeof(properties));
   properties.Type = heap;
   memset(&desc, 0, sizeof(desc));
   desc.Dimension        = (format == DXGI_FORMAT_UNKNOWN) ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width            = width;
   desc.Height           = height;
   desc.DepthOrArraySize = (UINT16)layers;
   desc.MipLevels        = 1;
   desc.Format           = format;
   desc.SampleDesc.Count = 1;
   desc.Layout           = (format == DXGI_FORMAT_UNKNOWN) ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags            = flags;
   return SUCCEEDED(ID3D12Device_CreateCommittedResource(d3d12_device, &properties, D3D12_HEAP_FLAG_NONE, &desc, state,
            NULL, &IID_ID3D12Resource, (void**)resource));
}

static D3D12_CPU_DESCRIPTOR_HANDLE d3d12_target_view(unsigned index)
{
   D3D12_CPU_DESCRIPTOR_HANDLE handle = d3d12_target_views_cpu;

   handle.ptr += (SIZE_T)index * d3d12_target_views_step;
   return handle;
}

/* The texture the picture of a sync index is drawn into. Between frames it
 * is in the state the frontend reads it in. */
static d3d12_target_t *d3d12_target(unsigned index, uint32_t size)
{
   d3d12_target_t *target = &d3d12_targets[index];

   if (target->size == size)
      return target;
   /* (the frontend has its own reference for as long as it shows the old one) */
   D3D12_RELEASE(ID3D12Resource, target->texture);
   target->size = 0;

   if (!d3d12_resource_create(&target->texture, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, RHI_X(size), RHI_Y(size), 1,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, d3d12_interface->required_state))
      return NULL;
   ID3D12Device_CreateRenderTargetView(d3d12_device, target->texture, NULL, d3d12_target_view(index));
   target->size = size;
   return target;
}

static ID3D12PipelineState *d3d12_pipeline(const uint32_t *vertex, const uint32_t *pixel)
{
   D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
   ID3D12PipelineState *pipeline = NULL;

   /* (a container's own byte count is its seventh word) */
   memset(&desc, 0, sizeof(desc));
   desc.pRootSignature                        = d3d12_root;
   desc.VS.pShaderBytecode                    = vertex;
   desc.VS.BytecodeLength                     = vertex[6];
   desc.PS.pShaderBytecode                    = pixel;
   desc.PS.BytecodeLength                     = pixel[6];
   desc.BlendState.RenderTarget[0].SrcBlend              = D3D12_BLEND_ONE;
   desc.BlendState.RenderTarget[0].DestBlend             = D3D12_BLEND_ZERO;
   desc.BlendState.RenderTarget[0].BlendOp               = D3D12_BLEND_OP_ADD;
   desc.BlendState.RenderTarget[0].SrcBlendAlpha         = D3D12_BLEND_ONE;
   desc.BlendState.RenderTarget[0].DestBlendAlpha        = D3D12_BLEND_ZERO;
   desc.BlendState.RenderTarget[0].BlendOpAlpha          = D3D12_BLEND_OP_ADD;
   desc.BlendState.RenderTarget[0].LogicOp               = D3D12_LOGIC_OP_NOOP;
   desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   desc.SampleMask                            = 0xFFFFFFFFu;
   desc.RasterizerState.FillMode              = D3D12_FILL_MODE_SOLID;
   desc.RasterizerState.CullMode              = D3D12_CULL_MODE_NONE;
   desc.RasterizerState.DepthClipEnable       = TRUE;
   desc.PrimitiveTopologyType                 = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   desc.NumRenderTargets                      = 1;
   desc.RTVFormats[0]                         = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.SampleDesc.Count                      = 1;
   if (FAILED(ID3D12Device_CreateGraphicsPipelineState(d3d12_device, &desc, &IID_ID3D12PipelineState, (void**)&pipeline)))
      return NULL;
   return pipeline;
}

static void d3d12_view(ID3D12Resource *texture, DXGI_FORMAT format, unsigned layers, unsigned slot)
{
   D3D12_SHADER_RESOURCE_VIEW_DESC desc;
   D3D12_CPU_DESCRIPTOR_HANDLE handle = d3d12_views_cpu;

   memset(&desc, 0, sizeof(desc));
   desc.Format                  = format;
   desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
   if (layers)
   {
      desc.ViewDimension            = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      desc.Texture2DArray.MipLevels = 1;
      desc.Texture2DArray.ArraySize = layers;
   }
   else
   {
      desc.ViewDimension       = D3D12_SRV_DIMENSION_TEXTURE2D;
      desc.Texture2D.MipLevels = 1;
   }
   handle.ptr += (SIZE_T)slot * d3d12_views_step;
   ID3D12Device_CreateShaderResourceView(d3d12_device, texture, &desc, handle);
}

static bool d3d12_create(void)
{
   D3D12_DESCRIPTOR_HEAP_DESC heap;
   unsigned i;

   if (     FAILED(ID3D12Device_CreateCommandAllocator(d3d12_device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                  &IID_ID3D12CommandAllocator, (void**)&d3d12_allocator))
         || FAILED(ID3D12Device_CreateCommandList(d3d12_device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, d3d12_allocator, NULL,
                  &IID_ID3D12GraphicsCommandList, (void**)&d3d12_list))
         || FAILED(ID3D12Device_CreateFence(d3d12_device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&d3d12_fence)))
      return false;
   ID3D12GraphicsCommandList_Close(d3d12_list);
   d3d12_event = CreateEventA(NULL, FALSE, FALSE, NULL);
   if (!d3d12_event)
      return false;

   /* The root signature: the textures of t0 and t1, the constants of b1,
    * and the samplers a stage declares beside its textures (s0 and s1),
    * which a fetch does not use */
   {
      d3d12_serialize_t serialize = (d3d12_serialize_t)(void*)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeRootSignature");
      D3D12_DESCRIPTOR_RANGE range;
      D3D12_ROOT_PARAMETER parameters[2];
      D3D12_STATIC_SAMPLER_DESC samplers[2];
      D3D12_ROOT_SIGNATURE_DESC desc;
      unsigned k;
      ID3DBlob *blob = NULL, *errors = NULL;
      HRESULT result;

      if (!serialize)
         return false;
      memset(&range, 0, sizeof(range));
      range.RangeType      = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      range.NumDescriptors = 2;
      memset(parameters, 0, sizeof(parameters));
      parameters[0].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[0].DescriptorTable.NumDescriptorRanges = 1;
      parameters[0].DescriptorTable.pDescriptorRanges   = &range;
      parameters[0].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
      parameters[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      parameters[1].Constants.ShaderRegister            = 1;
      parameters[1].Constants.Num32BitValues            = 4;
      parameters[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
      memset(samplers, 0, sizeof(samplers));
      for (k = 0; k < 2; k++)
      {
         samplers[k].Filter           = D3D12_FILTER_MIN_MAG_MIP_POINT;
         samplers[k].AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
         samplers[k].AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
         samplers[k].AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
         samplers[k].ComparisonFunc   = D3D12_COMPARISON_FUNC_NEVER;
         samplers[k].MaxLOD           = D3D12_FLOAT32_MAX;
         samplers[k].ShaderRegister   = k;
         samplers[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      }
      memset(&desc, 0, sizeof(desc));
      desc.NumParameters     = 2;
      desc.pParameters       = parameters;
      desc.NumStaticSamplers = 2;
      desc.pStaticSamplers   = samplers;
      if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &errors)) || !blob)
      {
         if (errors)
            ID3D10Blob_Release(errors);
         return false;
      }
      result = ID3D12Device_CreateRootSignature(d3d12_device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            &IID_ID3D12RootSignature, (void**)&d3d12_root);
      ID3D10Blob_Release(blob);
      if (FAILED(result))
         return false;
   }

   d3d12_mix  = d3d12_pipeline(rhi_dxil_quad_vert, rhi_dxil_mix_frag);
   d3d12_blit = d3d12_pipeline(rhi_dxil_quad_vert, rhi_dxil_blit_frag);
   if (!d3d12_mix || !d3d12_blit)
      return false;

   /* The views: the layers and the lines, then the pixels twice (a table
    * is two views long) */
   memset(&heap, 0, sizeof(heap));
   heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
   heap.NumDescriptors = 4;
   heap.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
   if (FAILED(ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap, &IID_ID3D12DescriptorHeap, (void**)&d3d12_views)))
      return false;
   heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   heap.NumDescriptors = D3D12_SYNC_INDICES;
   heap.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
   if (FAILED(ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap, &IID_ID3D12DescriptorHeap, (void**)&d3d12_target_views)))
      return false;
   ((d3d12_cpu_start_t)(void*)d3d12_views->lpVtbl->GetCPUDescriptorHandleForHeapStart)(d3d12_views, &d3d12_views_cpu);
   ((d3d12_gpu_start_t)(void*)d3d12_views->lpVtbl->GetGPUDescriptorHandleForHeapStart)(d3d12_views, &d3d12_views_gpu);
   ((d3d12_cpu_start_t)(void*)d3d12_target_views->lpVtbl->GetCPUDescriptorHandleForHeapStart)(d3d12_target_views, &d3d12_target_views_cpu);
   d3d12_views_step        = ID3D12Device_GetDescriptorHandleIncrementSize(d3d12_device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   d3d12_target_views_step = ID3D12Device_GetDescriptorHandleIncrementSize(d3d12_device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

   if (     !d3d12_resource_create(&d3d12_layers, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R32G32_UINT, RHI_FRAME_W, RHI_FRAME_H, RHI_LAYERS,
               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
         || !d3d12_resource_create(&d3d12_lines, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R32G32B32A32_UINT, RHI_LINE_WORDS / 4, RHI_FRAME_H, 1,
               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
         || !d3d12_resource_create(&d3d12_picture, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, RHI_FRAME_W, RHI_FRAME_H, 1,
               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
         || !d3d12_resource_create(&d3d12_upload, D3D12_HEAP_TYPE_UPLOAD, DXGI_FORMAT_UNKNOWN, D3D12_UPLOAD_BYTES, 1, 1,
               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ))
      return false;
   d3d12_view(d3d12_layers, DXGI_FORMAT_R32G32_UINT, RHI_LAYERS, 0);
   d3d12_view(d3d12_lines, DXGI_FORMAT_R32G32B32A32_UINT, 0, 1);
   d3d12_view(d3d12_picture, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 2);
   d3d12_view(d3d12_picture, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 3);

   {
      D3D12_RANGE none;
      void *map = NULL;

      /* (nothing of it is read) */
      none.Begin = none.End = 0;
      if (FAILED(ID3D12Resource_Map(d3d12_upload, 0, &none, &map)) || !map)
         return false;
      d3d12_upload_map = (uint8_t*)map;
   }
   memset(d3d12_upload_map, 0, (size_t)D3D12_UPLOAD_BYTES);
   for (i = 0; i < RHI_LAYERS; i++)
      d3d12_frame.layer[i] = (uint64_t*)(d3d12_upload_map + D3D12_LAYER_BYTES * i);
   d3d12_frame.lines = (uint32_t*)(d3d12_upload_map + D3D12_LINES_OFFSET);
   return true;
}

static bool d3d12_reset(retro_environment_t env, retro_log_printf_t log)
{
   const struct retro_hw_render_interface_d3d12 *iface = NULL;

   d3d12_destroy();
   d3d12_log = log;

   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D12
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2
         || !iface->device
         || !iface->queue)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 12: the frontend has no render interface of version %u.\n", RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2);
      return false;
   }
   d3d12_interface = iface;
   d3d12_device    = iface->device;
   d3d12_queue     = iface->queue;

   if (!d3d12_create())
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 12: the renderer cannot be made on this device.\n");
      d3d12_destroy();
      return false;
   }
   d3d12_ready = true;
   return true;
}

static unsigned d3d12_caps(void)
{
   return d3d12_ready ? RHI_CAP_MIX : 0;
}

static const rhi_frame_t *d3d12_frame_begin(void)
{
   return (d3d12_ready && d3d12_idle()) ? &d3d12_frame : NULL;
}

static void d3d12_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);
   D3D12_CPU_DESCRIPTOR_HANDLE target_view;
   D3D12_GPU_DESCRIPTOR_HANDLE table;
   ID3D12CommandList *lists[1];
   d3d12_target_t *target;
   D3D12_VIEWPORT viewport;
   D3D12_RECT scissor;
   unsigned index;
   int32_t crop[4];

   if (!d3d12_ready || !w || !h || !d3d12_idle())
      return;

   /* The texture of this sync index is the frontend's until it says so */
   index = d3d12_interface->get_sync_index(d3d12_interface->handle);
   if (index >= D3D12_SYNC_INDICES)
      return;
   d3d12_interface->wait_sync_index(d3d12_interface->handle);
   target = d3d12_target(index, present->size);
   if (     !target
         || FAILED(ID3D12CommandAllocator_Reset(d3d12_allocator))
         || FAILED(ID3D12GraphicsCommandList_Reset(d3d12_list, d3d12_allocator, NULL)))
      return;

   if (present->pixels)
   {
      memcpy(d3d12_upload_map + D3D12_PICTURE_OFFSET + (size_t)y * RHI_FRAME_W * sizeof(uint32_t),
            present->pixels + (size_t)y * RHI_FRAME_W, (size_t)h * RHI_FRAME_W * sizeof(uint32_t));
      d3d12_barrier(d3d12_picture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      d3d12_copy(d3d12_picture, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_PICTURE_OFFSET + (UINT64)y * RHI_FRAME_W * sizeof(uint32_t),
            RHI_FRAME_W * sizeof(uint32_t), 0, y, RHI_FRAME_W, h);
      d3d12_barrier(d3d12_picture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
   }
   else
   {
      const uint32_t *line = d3d12_frame.lines + (y * RHI_LINE_WORDS);
      unsigned layers = 0, width = 0, first = y, last = y, layer, row;

      /* A row can show the dots of one that is not shown itself. A copy
       * starts where the pitch says, which a row of lines is too short for:
       * the shown ones are set that far apart (64 bytes a row). */
      for (row = 0; row < h; row++, line += RHI_LINE_WORDS)
      {
         memcpy(d3d12_upload_map + D3D12_ROWS_OFFSET + D3D12_ROWS_PITCH * (y + row), line, RHI_LINE_WORDS * sizeof(uint32_t));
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

      d3d12_barrier(d3d12_lines, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      d3d12_copy(d3d12_lines, DXGI_FORMAT_R32G32B32A32_UINT, D3D12_ROWS_OFFSET + D3D12_ROWS_PITCH * y, (unsigned)D3D12_ROWS_PITCH,
            0, y, RHI_LINE_WORDS / 4, h);
      d3d12_barrier(d3d12_lines, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      if (width)
      {
         d3d12_barrier(d3d12_layers, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
         for (layer = 0; layer < RHI_LAYERS; layer++)
         {
            if ((layers >> layer) & 1)
               d3d12_copy(d3d12_layers, DXGI_FORMAT_R32G32_UINT, D3D12_LAYER_BYTES * layer + (UINT64)first * RHI_FRAME_W * sizeof(uint64_t),
                     RHI_FRAME_W * sizeof(uint64_t), layer, first, width, last + 1 - first);
         }
         d3d12_barrier(d3d12_layers, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
   }

   viewport.TopLeftX = 0.0f;
   viewport.TopLeftY = 0.0f;
   viewport.Width    = (float)w;
   viewport.Height   = (float)h;
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;
   scissor.left      = 0;
   scissor.top       = 0;
   scissor.right     = (LONG)w;
   scissor.bottom    = (LONG)h;

   /* The target's first row is the top one */
   crop[0] = (int32_t)x;
   crop[1] = (int32_t)y;
   crop[2] = 1;
   crop[3] = 0;

   target_view = d3d12_target_view(index);
   table       = d3d12_views_gpu;
   if (present->pixels)
      table.ptr += (UINT64)2 * d3d12_views_step;

   d3d12_barrier(target->texture, d3d12_interface->required_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
   ID3D12GraphicsCommandList_OMSetRenderTargets(d3d12_list, 1, &target_view, FALSE, NULL);
   ID3D12GraphicsCommandList_RSSetViewports(d3d12_list, 1, &viewport);
   ID3D12GraphicsCommandList_RSSetScissorRects(d3d12_list, 1, &scissor);
   ID3D12GraphicsCommandList_SetPipelineState(d3d12_list, present->pixels ? d3d12_blit : d3d12_mix);
   ID3D12GraphicsCommandList_SetGraphicsRootSignature(d3d12_list, d3d12_root);
   ID3D12GraphicsCommandList_SetDescriptorHeaps(d3d12_list, 1, &d3d12_views);
   ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(d3d12_list, 0, table);
   ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(d3d12_list, 1, 4, crop, 0);
   ID3D12GraphicsCommandList_IASetPrimitiveTopology(d3d12_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D12GraphicsCommandList_DrawInstanced(d3d12_list, 3, 1, 0, 0);
   d3d12_barrier(target->texture, D3D12_RESOURCE_STATE_RENDER_TARGET, d3d12_interface->required_state);

   if (FAILED(ID3D12GraphicsCommandList_Close(d3d12_list)))
      return;
   lists[0] = (ID3D12CommandList*)d3d12_list;
   ID3D12CommandQueue_ExecuteCommandLists(d3d12_queue, 1, lists);
   d3d12_fence_value++;
   ID3D12CommandQueue_Signal(d3d12_queue, d3d12_fence, d3d12_fence_value);
   d3d12_interface->set_texture_fenced(d3d12_interface->handle, target->texture, DXGI_FORMAT_R8G8B8A8_UNORM, d3d12_fence, d3d12_fence_value);
}

static bool d3d12_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   static const struct retro_hw_render_context_negotiation_interface_d3d12 negotiation =
   {
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12,
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12_VERSION,
      RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2
   };
   struct retro_hw_render_context_negotiation_interface support;

   /* A frontend without version 2 is asked for no context: by the time its
    * interface could be read it would be too late for another renderer */
   support.interface_type    = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12;
   support.interface_version = 0;
   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support)
         || support.interface_version < RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12_VERSION)
      return false;

   memset(&d3d12_hw, 0, sizeof(d3d12_hw));
   d3d12_hw.context_type    = RETRO_HW_CONTEXT_D3D12;
   d3d12_hw.version_major   = 11;
   d3d12_hw.version_minor   = 0;
   d3d12_hw.context_reset   = reset;
   d3d12_hw.context_destroy = destroy;
   return   env(RETRO_ENVIRONMENT_SET_HW_RENDER, &d3d12_hw)
         && env(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*)&negotiation);
}

const rhi_backend_t rhi_backend_d3d12 =
{
   "d3d12",
   RETRO_HW_CONTEXT_D3D12,
   d3d12_setup,
   d3d12_reset,
   d3d12_destroy,
   d3d12_caps,
   d3d12_frame_begin,
   d3d12_present
};
