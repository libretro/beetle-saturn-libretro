/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_d3d9.c - the Direct3D 9 renderer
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
** Direct3D 9 on the frontend's device. Its shaders have no integers, so it
** does not mix: it shows the software renderer's frames, as the lower tiers
** of OpenGL do.
**
** Where the device has shader model 3.0 the picture goes through a pixel
** shader, whose bytecode (rhi/shaders/d3d9.h) tools/rhi/d3d9_asm.c
** assembled: no HLSL and no compiler. An older device draws the same quad
** with the fixed-function stage. Either way a target pixel is one texel
** of the picture, unfiltered.
**
** The device is the frontend's as well: every use of it, making and
** releasing what is made included, is between lock_context and
** unlock_context, and the picture is a texture of our own for each sync
** index.
*/

#define COBJMACROS
#include <stdlib.h>
#include <string.h>

#include "rhi.h"

#include <libretro_d3d9.h>

#include "shaders/d3d9.h"

#define D3D9_SYNC_INDICES 32

typedef struct
{
   IDirect3DTexture9 *texture;
   uint32_t size;
} d3d9_target_t;

typedef struct
{
   float x, y, z, rhw;
   float u, v;
} d3d9_vertex_t;

static struct retro_hw_render_callback d3d9_hw;
static const struct retro_hw_render_interface_d3d9 *d3d9_interface;
static retro_log_printf_t d3d9_log;
static IDirect3DDevice9 *d3d9_device;
static bool d3d9_ready;
static IDirect3DTexture9 *d3d9_picture;
static bool d3d9_picture_dynamic;
static IDirect3DPixelShader9 *d3d9_blit;
static d3d9_target_t d3d9_targets[D3D9_SYNC_INDICES];

static void d3d9_destroy(void)
{
   unsigned i;

   if (d3d9_interface)
   {
      d3d9_interface->lock_context(d3d9_interface->handle);
      /* The frontend may still have the last picture */
      if (d3d9_ready)
         d3d9_interface->set_texture(d3d9_interface->handle, NULL);
      for (i = 0; i < D3D9_SYNC_INDICES; i++)
      {
         if (d3d9_targets[i].texture)
            IDirect3DTexture9_Release(d3d9_targets[i].texture);
         d3d9_targets[i].texture = NULL;
         d3d9_targets[i].size    = 0;
      }
      if (d3d9_blit)
         IDirect3DPixelShader9_Release(d3d9_blit);
      if (d3d9_picture)
         IDirect3DTexture9_Release(d3d9_picture);
      d3d9_interface->unlock_context(d3d9_interface->handle);
   }
   d3d9_blit      = NULL;
   d3d9_picture   = NULL;
   d3d9_ready     = false;
   d3d9_interface = NULL;
   d3d9_device    = NULL;
}

static bool d3d9_reset(retro_environment_t env, retro_log_printf_t log)
{
   const struct retro_hw_render_interface_d3d9 *iface = NULL;
   D3DCAPS9 caps;

   d3d9_destroy();
   d3d9_log = log;

   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D9
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D9_VERSION
         || !iface->device)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 9: the frontend has no render interface.\n");
      return false;
   }
   d3d9_interface = iface;
   d3d9_device    = iface->device;

   iface->lock_context(iface->handle);
   memset(&caps, 0, sizeof(caps));
   IDirect3DDevice9_GetDeviceCaps(d3d9_device, &caps);

   /* A dynamic texture is written without a copy of the driver's own; a
    * device without them has a managed one */
   d3d9_picture_dynamic = (caps.Caps2 & D3DCAPS2_DYNAMICTEXTURES) != 0;
   if (     !d3d9_picture_dynamic
         || FAILED(IDirect3DDevice9_CreateTexture(d3d9_device, RHI_FRAME_W, RHI_FRAME_H, 1, D3DUSAGE_DYNAMIC, D3DFMT_X8R8G8B8,
               D3DPOOL_DEFAULT, &d3d9_picture, NULL)))
   {
      d3d9_picture_dynamic = false;
      d3d9_picture         = NULL;
      if (FAILED(IDirect3DDevice9_CreateTexture(d3d9_device, RHI_FRAME_W, RHI_FRAME_H, 1, 0, D3DFMT_X8R8G8B8,
                  D3DPOOL_MANAGED, &d3d9_picture, NULL)))
         d3d9_picture = NULL;
   }

   /* (without the shader the fixed-function stage draws) */
   if (     caps.PixelShaderVersion < D3DPS_VERSION(3, 0)
         || FAILED(IDirect3DDevice9_CreatePixelShader(d3d9_device, rhi_d3d9_code_blit, &d3d9_blit)))
      d3d9_blit = NULL;
   iface->unlock_context(iface->handle);

   if (!d3d9_picture)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 9: the renderer cannot be made on this device.\n");
      d3d9_destroy();
      return false;
   }
   if (log)
      log(RETRO_LOG_INFO, "[RHI] Direct3D 9: shows the software renderer's frames%s.\n", d3d9_blit ? " with a shader" : "");
   d3d9_ready = true;
   return true;
}

static unsigned d3d9_caps(void)
{
   return 0;
}

static const rhi_frame_t *d3d9_frame_begin(void)
{
   return NULL;
}

/* The texture the picture of a sync index is drawn into (the device held) */
static d3d9_target_t *d3d9_target(unsigned index, uint32_t size)
{
   d3d9_target_t *target = &d3d9_targets[index];

   if (target->size == size)
      return target;
   /* (the frontend has its own reference to one it still shows) */
   if (target->texture)
      IDirect3DTexture9_Release(target->texture);
   target->texture = NULL;
   target->size    = 0;
   if (FAILED(IDirect3DDevice9_CreateTexture(d3d9_device, RHI_X(size), RHI_Y(size), 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8,
               D3DPOOL_DEFAULT, &target->texture, NULL)))
   {
      target->texture = NULL;
      return NULL;
   }
   target->size = size;
   return target;
}

static void d3d9_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);
   IDirect3DSurface9 *surface = NULL, *before = NULL;
   d3d9_target_t *target;
   d3d9_vertex_t quad[4];
   D3DLOCKED_RECT locked;
   D3DVIEWPORT9 viewport;
   unsigned index, row, i;

   if (!d3d9_ready || !present->pixels || !w || !h)
      return;

   /* The texture of this sync index is the frontend's until it says so */
   index = d3d9_interface->get_sync_index(d3d9_interface->handle);
   if (index >= D3D9_SYNC_INDICES)
      return;
   d3d9_interface->wait_sync_index(d3d9_interface->handle);
   d3d9_interface->lock_context(d3d9_interface->handle);

   target = d3d9_target(index, present->size);
   if (     !target
         || FAILED(IDirect3DTexture9_GetSurfaceLevel(target->texture, 0, &surface))
         || FAILED(IDirect3DTexture9_LockRect(d3d9_picture, 0, &locked, NULL, d3d9_picture_dynamic ? D3DLOCK_DISCARD : 0)))
   {
      if (surface)
         IDirect3DSurface9_Release(surface);
      d3d9_interface->unlock_context(d3d9_interface->handle);
      return;
   }
   /* Only the rows that are shown: the others are not read */
   for (row = y; row < y + h; row++)
      memcpy((uint8_t*)locked.pBits + (size_t)row * locked.Pitch, present->pixels + (size_t)row * RHI_FRAME_W,
            RHI_FRAME_W * sizeof(uint32_t));
   IDirect3DTexture9_UnlockRect(d3d9_picture, 0);

   /* The quad in the target's pixels, whose centres are half a pixel in:
    * a target pixel's centre is a texel's */
   for (i = 0; i < 4; i++)
   {
      const float right = (i & 1) ? 1.0f : 0.0f, down = (i & 2) ? 1.0f : 0.0f;

      quad[i].x   = right * (float)w - 0.5f;
      quad[i].y   = down * (float)h - 0.5f;
      quad[i].z   = 0.0f;
      quad[i].rhw = 1.0f;
      quad[i].u   = ((float)x + right * (float)w) / (float)RHI_FRAME_W;
      quad[i].v   = ((float)y + down * (float)h) / (float)RHI_FRAME_H;
   }
   viewport.X      = 0;
   viewport.Y      = 0;
   viewport.Width  = w;
   viewport.Height = h;
   viewport.MinZ   = 0.0f;
   viewport.MaxZ   = 1.0f;

   /* All of it, every frame: the device is the frontend's as well */
   IDirect3DDevice9_GetRenderTarget(d3d9_device, 0, &before);
   IDirect3DDevice9_SetRenderTarget(d3d9_device, 0, surface);
   IDirect3DDevice9_SetDepthStencilSurface(d3d9_device, NULL);
   IDirect3DDevice9_SetViewport(d3d9_device, &viewport);
   if (SUCCEEDED(IDirect3DDevice9_BeginScene(d3d9_device)))
   {
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_ZENABLE, D3DZB_FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_ZWRITEENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_STENCILENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_ALPHABLENDENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_ALPHATESTENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_SCISSORTESTENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_CULLMODE, D3DCULL_NONE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_FILLMODE, D3DFILL_SOLID);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_LIGHTING, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_FOGENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_CLIPPING, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_SRGBWRITEENABLE, FALSE);
      IDirect3DDevice9_SetRenderState(d3d9_device, D3DRS_COLORWRITEENABLE,
            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
      IDirect3DDevice9_SetSamplerState(d3d9_device, 0, D3DSAMP_SRGBTEXTURE, FALSE);
      IDirect3DDevice9_SetTexture(d3d9_device, 0, (IDirect3DBaseTexture9*)d3d9_picture);
      IDirect3DDevice9_SetVertexShader(d3d9_device, NULL);
      IDirect3DDevice9_SetPixelShader(d3d9_device, d3d9_blit);
      if (!d3d9_blit)
      {
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_TEXCOORDINDEX, 0);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
         IDirect3DDevice9_SetTextureStageState(d3d9_device, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
      }
      IDirect3DDevice9_SetFVF(d3d9_device, D3DFVF_XYZRHW | D3DFVF_TEX1);
      IDirect3DDevice9_DrawPrimitiveUP(d3d9_device, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
      IDirect3DDevice9_EndScene(d3d9_device);
   }
   /* The picture is not left the device's target, nor its input */
   IDirect3DDevice9_SetTexture(d3d9_device, 0, NULL);
   IDirect3DDevice9_SetPixelShader(d3d9_device, NULL);
   if (before)
   {
      IDirect3DDevice9_SetRenderTarget(d3d9_device, 0, before);
      IDirect3DSurface9_Release(before);
   }
   IDirect3DSurface9_Release(surface);

   d3d9_interface->set_texture(d3d9_interface->handle, target->texture);
   d3d9_interface->unlock_context(d3d9_interface->handle);
}

static bool d3d9_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   memset(&d3d9_hw, 0, sizeof(d3d9_hw));
   d3d9_hw.context_type    = RETRO_HW_CONTEXT_D3D9;
   d3d9_hw.version_major   = 9;
   d3d9_hw.version_minor   = 0;
   d3d9_hw.context_reset   = reset;
   d3d9_hw.context_destroy = destroy;
   return env(RETRO_ENVIRONMENT_SET_HW_RENDER, &d3d9_hw);
}

const rhi_backend_t rhi_backend_d3d9 =
{
   "d3d9",
   RETRO_HW_CONTEXT_D3D9,
   d3d9_setup,
   d3d9_reset,
   d3d9_destroy,
   d3d9_caps,
   d3d9_frame_begin,
   d3d9_present
};
