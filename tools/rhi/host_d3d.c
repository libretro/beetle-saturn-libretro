/* host.h for Direct3D, on Windows: "d3d9", "d3d9ff" (the same on a device
 * that is told to have no shader model 3: DXVK's d3d9.shaderModel, which
 * test_d3d.sh sets), "d3d11" (version 2 of the frontend's render
 * interface), "d3d11v1" (version 1 of it) and "d3d12" (version 2, the only
 * one the renderer takes). tools/rhi/test_d3d.sh runs it under
 * wine, on DXVK and vkd3d-proton over a Vulkan driver, so a test needs
 * neither Windows nor a GPU.
 *
 * It is a frontend that uses the context as one would: after each picture
 * it has read, the Direct3D 11 context's state is cleared (a Direct3D 9
 * device's is set to what a renderer must not rely on) and the next
 * lock_context says so, and the sync index is the other one. What a
 * frontend relies on and a renderer can get wrong is counted, and fails the
 * test when the host closes: a picture without a texture, a texture handed
 * over without the lock or without wait_sync_index before it,
 * wait_sync_index called with the lock held, a lock still held when the
 * picture is shown, a Direct3D 12 fence that does not arrive.
 */
#define COBJMACROS
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <boolean.h>
#include <libretro.h>
#include <libretro_d3d9.h>
#include <libretro_d3d11.h>
#include <libretro_d3d12.h>

#include "host.h"

static int api;   /* 9, 11 or 12 */
static unsigned offered = 2, negotiated = 1;
static struct retro_hw_render_callback hw;
static unsigned sync_index;
static bool waited;
static int lock_depth;
static bool context_used;
static unsigned breaches;
static uint32_t *picture;

static IDirect3D9 *direct9;
static IDirect3DDevice9 *device9;
static struct retro_hw_render_interface_d3d9 interface9;
static IDirect3DTexture9 *texture9;

static ID3D11Device *device11;
static ID3D11DeviceContext *context11;
static struct retro_hw_render_interface_d3d11 interface11;
static ID3D11Texture2D *texture11;

static ID3D12Device *device12;
static ID3D12CommandQueue *queue12;
static ID3D12CommandAllocator *allocator12;
static ID3D12GraphicsCommandList *list12;
static ID3D12Fence *fence12;
static UINT64 fence12_value;
static HANDLE event12;
static struct retro_hw_render_interface_d3d12 interface12;
static ID3D12Resource *texture12;
static ID3D12Fence *frame_fence;
static UINT64 frame_fence_value;

void host_log(enum retro_log_level level, const char *fmt, ...)
{
   va_list args;

   if (level < RETRO_LOG_WARN && !getenv("RHI_TEST_VERBOSE"))
      return;
   va_start(args, fmt);
   vfprintf(stderr, fmt, args);
   va_end(args);
}

static void breach(const char *what)
{
   fprintf(stderr, "host: %s\n", what);
   breaches++;
}

/* ---- Direct3D 11 ---- */

static bool lock11(void *handle)
{
   const bool used = context_used;

   (void)handle;
   lock_depth++;
   context_used = false;
   return used;
}

static void unlock11(void *handle)
{
   (void)handle;
   if (lock_depth > 0)
      lock_depth--;
   else
      breach("unlock_context without the lock");
}

static void set_texture11(void *handle, ID3D11Texture2D *texture)
{
   (void)handle;
   if (!lock_depth)
      breach("set_texture without the lock");
   if (texture && !waited)
      breach("set_texture without wait_sync_index before it");
   if (texture)
      ID3D11Texture2D_AddRef(texture);
   if (texture11)
      ID3D11Texture2D_Release(texture11);
   texture11 = texture;
}

static unsigned get_sync_index(void *handle)
{
   (void)handle;
   return sync_index;
}

static unsigned get_sync_index_mask(void *handle)
{
   (void)handle;
   return 3;
}

/* (a picture is read before the next frame is run: nothing to wait for) */
static void wait_sync_index(void *handle)
{
   (void)handle;
   if (lock_depth)
      breach("wait_sync_index with the lock held");
   waited = true;
}

static const uint32_t *read11(unsigned width, unsigned height)
{
   D3D11_TEXTURE2D_DESC desc;
   D3D11_MAPPED_SUBRESOURCE map;
   ID3D11Texture2D *texture = texture11, *staging = NULL;
   ID3D11ShaderResourceView *view = NULL;
   unsigned y;

   if (interface11.interface_version < RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2)
   {
      /* Version 1: the view at pixel shader register 0 */
      ID3D11Resource *resource = NULL;

      ID3D11DeviceContext_PSGetShaderResources(context11, 0, 1, &view);
      if (view)
         ID3D11ShaderResourceView_GetResource(view, &resource);
      texture = (ID3D11Texture2D*)resource;
   }
   if (!texture)
   {
      breach("a picture without a texture");
      return NULL;
   }

   ID3D11Texture2D_GetDesc(texture, &desc);
   if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.Width < width || desc.Height < height)
   {
      breach("a picture of another format or size than was said");
      return NULL;
   }
   desc.Usage          = D3D11_USAGE_STAGING;
   desc.BindFlags      = 0;
   desc.MiscFlags      = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   if (FAILED(ID3D11Device_CreateTexture2D(device11, &desc, NULL, &staging)))
      return NULL;
   ID3D11DeviceContext_CopyResource(context11, (ID3D11Resource*)staging, (ID3D11Resource*)texture);
   if (FAILED(ID3D11DeviceContext_Map(context11, (ID3D11Resource*)staging, 0, D3D11_MAP_READ, 0, &map)))
   {
      ID3D11Texture2D_Release(staging);
      return NULL;
   }
   for (y = 0; y < height; y++)
   {
      const uint8_t *row = (const uint8_t*)map.pData + (size_t)y * map.RowPitch;
      unsigned x;

      for (x = 0; x < width; x++)
         picture[y * width + x] = ((uint32_t)row[x * 4] << 16) | ((uint32_t)row[x * 4 + 1] << 8) | row[x * 4 + 2];
   }
   ID3D11DeviceContext_Unmap(context11, (ID3D11Resource*)staging, 0);
   ID3D11Texture2D_Release(staging);
   if (view)
   {
      ID3D11ShaderResourceView_Release(view);
      ID3D11Texture2D_Release(texture);
   }

   /* The frontend draws its own frame with the context */
   ID3D11DeviceContext_ClearState(context11);
   context_used = true;
   return picture;
}

/* ---- Direct3D 9 ---- */

static void set_texture9(void *handle, IDirect3DTexture9 *texture)
{
   (void)handle;
   if (!lock_depth)
      breach("set_texture without the lock");
   if (texture && !waited)
      breach("set_texture without wait_sync_index before it");
   if (texture)
      IDirect3DTexture9_AddRef(texture);
   if (texture9)
      IDirect3DTexture9_Release(texture9);
   texture9 = texture;
}

static bool open9(void)
{
   D3DPRESENT_PARAMETERS present;
   WNDCLASSA window_class;
   HWND window;

   memset(&window_class, 0, sizeof(window_class));
   window_class.lpfnWndProc   = DefWindowProcA;
   window_class.hInstance     = GetModuleHandleA(NULL);
   window_class.lpszClassName = "rhi_host";
   RegisterClassA(&window_class);
   window  = CreateWindowA("rhi_host", "rhi_host", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, NULL, NULL, window_class.hInstance, NULL);
   direct9 = Direct3DCreate9(D3D_SDK_VERSION);
   if (!window || !direct9)
      return false;
   memset(&present, 0, sizeof(present));
   present.Windowed         = TRUE;
   present.SwapEffect       = D3DSWAPEFFECT_DISCARD;
   present.BackBufferFormat = D3DFMT_X8R8G8B8;
   present.BackBufferWidth  = 640;
   present.BackBufferHeight = 480;
   present.hDeviceWindow    = window;
   return SUCCEEDED(IDirect3D9_CreateDevice(direct9, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
            D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, &device9));
}

static const uint32_t *read9(unsigned width, unsigned height)
{
   static const RECT corner = { 0, 0, 1, 1 };
   IDirect3DSurface9 *level = NULL, *copy = NULL;
   D3DSURFACE_DESC desc;
   D3DLOCKED_RECT locked;
   const uint32_t *result = NULL;
   unsigned y;

   if (!texture9)
   {
      breach("a picture without a texture");
      return NULL;
   }
   if (     FAILED(IDirect3DTexture9_GetLevelDesc(texture9, 0, &desc))
         || desc.Format != D3DFMT_X8R8G8B8
         || !(desc.Usage & D3DUSAGE_RENDERTARGET)
         || desc.Width < width
         || desc.Height < height)
   {
      breach("a picture that is no render target, or of another format or size than was said");
      return NULL;
   }
   if (     SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(texture9, 0, &level))
         && SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(device9, desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy, NULL))
         && SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(device9, level, copy))
         && SUCCEEDED(IDirect3DSurface9_LockRect(copy, &locked, NULL, D3DLOCK_READONLY)))
   {
      for (y = 0; y < height; y++)
      {
         const uint32_t *row = (const uint32_t*)((const uint8_t*)locked.pBits + (size_t)y * locked.Pitch);
         unsigned x;

         for (x = 0; x < width; x++)
            picture[y * width + x] = row[x] & 0xFFFFFFu;
      }
      IDirect3DSurface9_UnlockRect(copy);
      result = picture;
   }
   if (copy)
      IDirect3DSurface9_Release(copy);
   if (level)
      IDirect3DSurface9_Release(level);

   /* The frontend draws its own frame with the device, and leaves it as
    * that needed it */
   IDirect3DDevice9_SetRenderState(device9, D3DRS_ZENABLE, D3DZB_TRUE);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_ZFUNC, D3DCMP_NEVER);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_ALPHABLENDENABLE, TRUE);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_SRCBLEND, D3DBLEND_ZERO);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_DESTBLEND, D3DBLEND_ONE);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_ALPHATESTENABLE, TRUE);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_ALPHAFUNC, D3DCMP_NEVER);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_CULLMODE, D3DCULL_CW);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_SCISSORTESTENABLE, TRUE);
   IDirect3DDevice9_SetScissorRect(device9, &corner);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_COLORWRITEENABLE, 0);
   IDirect3DDevice9_SetRenderState(device9, D3DRS_SRGBWRITEENABLE, TRUE);
   IDirect3DDevice9_SetSamplerState(device9, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
   IDirect3DDevice9_SetSamplerState(device9, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
   IDirect3DDevice9_SetSamplerState(device9, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
   IDirect3DDevice9_SetSamplerState(device9, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
   IDirect3DDevice9_SetSamplerState(device9, 0, D3DSAMP_SRGBTEXTURE, TRUE);
   IDirect3DDevice9_SetTextureStageState(device9, 0, D3DTSS_COLOROP, D3DTOP_DISABLE);
   IDirect3DDevice9_SetFVF(device9, D3DFVF_XYZ);
   context_used = true;
   return result;
}

/* ---- Direct3D 12 ---- */

static void wait12(void)
{
   fence12_value++;
   ID3D12CommandQueue_Signal(queue12, fence12, fence12_value);
   if (ID3D12Fence_GetCompletedValue(fence12) < fence12_value)
   {
      ID3D12Fence_SetEventOnCompletion(fence12, fence12_value, event12);
      WaitForSingleObject(event12, INFINITE);
   }
}

static void set_texture12(void *handle, ID3D12Resource *texture, DXGI_FORMAT format)
{
   (void)handle; (void)texture; (void)format;
   breach("set_texture of version 1 on a version 2 interface");
}

static void set_texture_fenced12(void *handle, ID3D12Resource *texture, DXGI_FORMAT format, ID3D12Fence *fence, UINT64 value)
{
   (void)handle;
   if (!waited)
      breach("set_texture_fenced without wait_sync_index before it");
   if (format != DXGI_FORMAT_R8G8B8A8_UNORM)
      breach("a picture of another format than the host reads");
   if (texture)
      ID3D12Resource_AddRef(texture);
   if (texture12)
      ID3D12Resource_Release(texture12);
   texture12         = texture;
   frame_fence       = fence;
   frame_fence_value = value;
}

static const uint32_t *read12(unsigned width, unsigned height)
{
   typedef void (STDMETHODCALLTYPE *get_desc_t)(ID3D12Resource*, D3D12_RESOURCE_DESC*);
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
   D3D12_HEAP_PROPERTIES properties;
   D3D12_RESOURCE_DESC desc, buffer_desc;
   D3D12_RESOURCE_BARRIER barrier;
   D3D12_TEXTURE_COPY_LOCATION from, to;
   D3D12_RANGE range;
   ID3D12Resource *buffer = NULL;
   ID3D12CommandList *lists[1];
   UINT64 total = 0, row_size = 0;
   UINT rows = 0;
   uint8_t *map = NULL;
   unsigned y;

   if (!texture12)
   {
      breach("a picture without a texture");
      return NULL;
   }
   if (frame_fence && ID3D12Fence_GetCompletedValue(frame_fence) < frame_fence_value)
   {
      HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);

      ID3D12Fence_SetEventOnCompletion(frame_fence, frame_fence_value, event);
      if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0)
         breach("the picture's fence did not arrive");
      CloseHandle(event);
   }

   ((get_desc_t)(void*)texture12->lpVtbl->GetDesc)(texture12, &desc);
   if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.Width < width || desc.Height < height)
   {
      breach("a picture of another format or size than was said");
      return NULL;
   }
   ID3D12Device_GetCopyableFootprints(device12, &desc, 0, 1, 0, &footprint, &rows, &row_size, &total);

   memset(&properties, 0, sizeof(properties));
   properties.Type = D3D12_HEAP_TYPE_READBACK;
   memset(&buffer_desc, 0, sizeof(buffer_desc));
   buffer_desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
   buffer_desc.Width            = total;
   buffer_desc.Height           = 1;
   buffer_desc.DepthOrArraySize = 1;
   buffer_desc.MipLevels        = 1;
   buffer_desc.SampleDesc.Count = 1;
   buffer_desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   if (FAILED(ID3D12Device_CreateCommittedResource(device12, &properties, D3D12_HEAP_FLAG_NONE, &buffer_desc,
               D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&buffer)))
      return NULL;

   /* The texture is in the state the interface asks for: a wrong one shows
    * under the validation layer as an image in the wrong layout */
   ID3D12CommandAllocator_Reset(allocator12);
   ID3D12GraphicsCommandList_Reset(list12, allocator12, NULL);
   memset(&barrier, 0, sizeof(barrier));
   barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition.pResource   = texture12;
   barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   barrier.Transition.StateBefore = interface12.required_state;
   barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
   ID3D12GraphicsCommandList_ResourceBarrier(list12, 1, &barrier);
   memset(&from, 0, sizeof(from));
   memset(&to, 0, sizeof(to));
   from.pResource     = texture12;
   from.Type          = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   to.pResource       = buffer;
   to.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   to.PlacedFootprint = footprint;
   ID3D12GraphicsCommandList_CopyTextureRegion(list12, &to, 0, 0, 0, &from, NULL);
   barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
   barrier.Transition.StateAfter  = interface12.required_state;
   ID3D12GraphicsCommandList_ResourceBarrier(list12, 1, &barrier);
   ID3D12GraphicsCommandList_Close(list12);
   lists[0] = (ID3D12CommandList*)list12;
   ID3D12CommandQueue_ExecuteCommandLists(queue12, 1, lists);
   wait12();

   range.Begin = 0;
   range.End   = (SIZE_T)total;
   if (FAILED(ID3D12Resource_Map(buffer, 0, &range, (void**)&map)) || !map)
   {
      ID3D12Resource_Release(buffer);
      return NULL;
   }
   for (y = 0; y < height; y++)
   {
      const uint8_t *row = map + footprint.Offset + (size_t)y * footprint.Footprint.RowPitch;
      unsigned x;

      for (x = 0; x < width; x++)
         picture[y * width + x] = ((uint32_t)row[x * 4] << 16) | ((uint32_t)row[x * 4 + 1] << 8) | row[x * 4 + 2];
   }
   range.End = 0;
   ID3D12Resource_Unmap(buffer, 0, &range);
   ID3D12Resource_Release(buffer);
   return picture;
}

/* ---- host.h ---- */

bool host_open(const char *name)
{
   picture = (uint32_t*)malloc(704 * 576 * sizeof(uint32_t));
   if (!picture)
      return false;

   if (!strcmp(name, "d3d9") || !strcmp(name, "d3d9ff"))
   {
      api = 9;
      return open9();
   }
   if (!strcmp(name, "d3d11") || !strcmp(name, "d3d11v1"))
   {
      static const D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
      D3D_FEATURE_LEVEL got;

      api     = 11;
      offered = !strcmp(name, "d3d11v1") ? 1 : 2;
      return SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &want, 1, D3D11_SDK_VERSION,
               &device11, &got, &context11));
   }
   if (!strcmp(name, "d3d12"))
   {
      D3D12_COMMAND_QUEUE_DESC desc;

      api = 12;
      memset(&desc, 0, sizeof(desc));
      desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
      if (     FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&device12))
            || FAILED(ID3D12Device_CreateCommandQueue(device12, &desc, &IID_ID3D12CommandQueue, (void**)&queue12))
            || FAILED(ID3D12Device_CreateCommandAllocator(device12, D3D12_COMMAND_LIST_TYPE_DIRECT,
                     &IID_ID3D12CommandAllocator, (void**)&allocator12))
            || FAILED(ID3D12Device_CreateCommandList(device12, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator12, NULL,
                     &IID_ID3D12GraphicsCommandList, (void**)&list12))
            || FAILED(ID3D12Device_CreateFence(device12, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence12)))
         return false;
      ID3D12GraphicsCommandList_Close(list12);
      event12 = CreateEventA(NULL, FALSE, FALSE, NULL);
      return true;
   }
   return false;
}

void host_close(void)
{
   if (api == 12 && queue12)
      wait12();
   if (lock_depth)
      breach("the lock is still held at the end");
   if (breaches)
   {
      fprintf(stderr, "host: %u breaches of the render interface\n", breaches);
      exit(1);
   }
   /* (the process ends: the device goes with it) */
}

bool host_environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = (api == 12) ? RETRO_HW_CONTEXT_D3D12 : (api == 9) ? RETRO_HW_CONTEXT_D3D9 : RETRO_HW_CONTEXT_D3D11;
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         hw = *(struct retro_hw_render_callback*)data;
         return hw.context_type == ((api == 12) ? RETRO_HW_CONTEXT_D3D12 : (api == 9) ? RETRO_HW_CONTEXT_D3D9 : RETRO_HW_CONTEXT_D3D11);
      case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT:
      {
         struct retro_hw_render_context_negotiation_interface *iface = (struct retro_hw_render_context_negotiation_interface*)data;

         if (offered < 2 || api == 9)
            return false;
         if (api == 12 && iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12)
            iface->interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12_VERSION;
         else if (api == 11 && iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11)
            iface->interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11_VERSION;
         else
            return false;
         return true;
      }
      case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
      {
         const struct retro_hw_render_context_negotiation_interface *iface = (const struct retro_hw_render_context_negotiation_interface*)data;

         if (offered < 2 || !iface)
            return false;
         if (api == 12 && iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12)
            negotiated = ((const struct retro_hw_render_context_negotiation_interface_d3d12*)data)->max_render_interface_version;
         else if (api == 11 && iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11)
            negotiated = ((const struct retro_hw_render_context_negotiation_interface_d3d11*)data)->max_render_interface_version;
         else
            return false;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
         if (api == 9)
         {
            memset(&interface9, 0, sizeof(interface9));
            interface9.interface_type      = RETRO_HW_RENDER_INTERFACE_D3D9;
            interface9.interface_version   = RETRO_HW_RENDER_INTERFACE_D3D9_VERSION;
            interface9.handle              = &interface9;
            interface9.device              = device9;
            interface9.lock_context        = lock11;
            interface9.unlock_context      = unlock11;
            interface9.set_texture         = set_texture9;
            interface9.get_sync_index      = get_sync_index;
            interface9.get_sync_index_mask = get_sync_index_mask;
            interface9.wait_sync_index     = wait_sync_index;
            *(const void**)data = &interface9;
         }
         else if (api == 12)
         {
            memset(&interface12, 0, sizeof(interface12));
            interface12.interface_type    = RETRO_HW_RENDER_INTERFACE_D3D12;
            interface12.interface_version = RETRO_HW_RENDER_INTERFACE_D3D12_VERSION;
            interface12.handle            = &interface12;
            interface12.device            = device12;
            interface12.queue             = queue12;
            interface12.required_state    = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            interface12.set_texture       = set_texture12;
            if (negotiated >= 2)
            {
               interface12.interface_version   = RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2;
               interface12.get_sync_index      = get_sync_index;
               interface12.get_sync_index_mask = get_sync_index_mask;
               interface12.wait_sync_index     = wait_sync_index;
               interface12.set_texture_fenced  = set_texture_fenced12;
            }
            *(const void**)data = &interface12;
         }
         else
         {
            memset(&interface11, 0, sizeof(interface11));
            interface11.interface_type    = RETRO_HW_RENDER_INTERFACE_D3D11;
            interface11.interface_version = RETRO_HW_RENDER_INTERFACE_D3D11_VERSION;
            interface11.handle            = &interface11;
            interface11.device            = device11;
            interface11.context           = context11;
            interface11.featureLevel      = D3D_FEATURE_LEVEL_11_0;
            if (offered >= 2 && negotiated >= 2)
            {
               interface11.interface_version   = RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2;
               interface11.lock_context        = lock11;
               interface11.unlock_context      = unlock11;
               interface11.set_texture         = set_texture11;
               interface11.get_sync_index      = get_sync_index;
               interface11.get_sync_index_mask = get_sync_index_mask;
               interface11.wait_sync_index     = wait_sync_index;
            }
            *(const void**)data = &interface11;
         }
         return true;
      default:
         break;
   }
   return false;
}

const uint32_t *host_read(unsigned width, unsigned height)
{
   const uint32_t *pixels;

   if (lock_depth)
      breach("the lock is held while the picture is shown");
   pixels     = (api == 12) ? read12(width, height) : (api == 9) ? read9(width, height) : read11(width, height);
   sync_index ^= 1;
   waited     = false;
   return pixels;
}
