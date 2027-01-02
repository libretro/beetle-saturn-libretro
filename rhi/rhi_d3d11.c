/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_d3d11.c - the Direct3D 11 renderer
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
** Direct3D 11 at feature level 10.0 or above, on the frontend's device.
**
** The shaders are shader model 4.0 bytecode (rhi/shaders/dxbc.h) that rslc
** made of the GLSL the other renderers have: there is no HLSL and no
** compiler. A sampler at binding n is the texture of register t<n>, the push
** block is the constant buffer of register b1.
**
** A dynamic texture cannot be an array, so the lent frame is memory of our
** own and the rows a frame has are copied into the textures when it is
** presented: one copy, as OpenGL's.
**
** Version 2 of the frontend's interface is asked for. With it the context
** is used between lock_context and unlock_context and the picture is handed
** over with set_texture, one texture for each sync index. A frontend that
** has version 1 only draws on the thread that runs the core, and is left the
** picture's view at pixel shader register 0.
*/

#define COBJMACROS
#include <stdlib.h>
#include <string.h>

#include "rhi.h"

#include <libretro_d3d11.h>

#include "shaders/dxbc.h"

#define D3D11_SYNC_INDICES 32

typedef struct
{
   ID3D11Texture2D *texture;
   ID3D11RenderTargetView *target;
   ID3D11ShaderResourceView *view;
   uint32_t size;
} d3d11_target_t;

static struct retro_hw_render_callback d3d11_hw;
static const struct retro_hw_render_interface_d3d11 *d3d11_interface;
static retro_log_printf_t d3d11_log;
static ID3D11Device *d3d11_device;
static ID3D11DeviceContext *d3d11_context;
static bool d3d11_ready;
static bool d3d11_v2;

static ID3D11Texture2D *d3d11_layers, *d3d11_lines, *d3d11_picture;
static ID3D11ShaderResourceView *d3d11_layers_view, *d3d11_lines_view, *d3d11_picture_view;
static ID3D11VertexShader *d3d11_quad;
static ID3D11PixelShader *d3d11_mix, *d3d11_blit;
static ID3D11Buffer *d3d11_push;
static ID3D11RasterizerState *d3d11_raster;
static ID3D11DepthStencilState *d3d11_depth;
static ID3D11BlendState *d3d11_blend;
static d3d11_target_t d3d11_targets[D3D11_SYNC_INDICES];
static void *d3d11_memory;
static rhi_frame_t d3d11_frame;

#define D3D11_RELEASE(type, object) do { if (object) { type##_Release(object); (object) = NULL; } } while (0)

static void d3d11_target_destroy(d3d11_target_t *target)
{
   D3D11_RELEASE(ID3D11ShaderResourceView, target->view);
   D3D11_RELEASE(ID3D11RenderTargetView, target->target);
   D3D11_RELEASE(ID3D11Texture2D, target->texture);
   target->size = 0;
}

static void d3d11_destroy(void)
{
   unsigned i;

   /* The frontend may still have the last picture */
   if (d3d11_ready && d3d11_v2)
   {
      d3d11_interface->lock_context(d3d11_interface->handle);
      d3d11_interface->set_texture(d3d11_interface->handle, NULL);
      d3d11_interface->unlock_context(d3d11_interface->handle);
   }
   d3d11_ready = false;

   for (i = 0; i < D3D11_SYNC_INDICES; i++)
      d3d11_target_destroy(&d3d11_targets[i]);
   D3D11_RELEASE(ID3D11BlendState, d3d11_blend);
   D3D11_RELEASE(ID3D11DepthStencilState, d3d11_depth);
   D3D11_RELEASE(ID3D11RasterizerState, d3d11_raster);
   D3D11_RELEASE(ID3D11Buffer, d3d11_push);
   D3D11_RELEASE(ID3D11PixelShader, d3d11_blit);
   D3D11_RELEASE(ID3D11PixelShader, d3d11_mix);
   D3D11_RELEASE(ID3D11VertexShader, d3d11_quad);
   D3D11_RELEASE(ID3D11ShaderResourceView, d3d11_picture_view);
   D3D11_RELEASE(ID3D11ShaderResourceView, d3d11_lines_view);
   D3D11_RELEASE(ID3D11ShaderResourceView, d3d11_layers_view);
   D3D11_RELEASE(ID3D11Texture2D, d3d11_picture);
   D3D11_RELEASE(ID3D11Texture2D, d3d11_lines);
   D3D11_RELEASE(ID3D11Texture2D, d3d11_layers);
   free(d3d11_memory);
   d3d11_memory    = NULL;
   d3d11_interface = NULL;
   d3d11_device    = NULL;
   d3d11_context   = NULL;
   memset(&d3d11_frame, 0, sizeof(d3d11_frame));
}

static bool d3d11_texture_create(ID3D11Texture2D **texture, ID3D11ShaderResourceView **view, DXGI_FORMAT format,
      unsigned width, unsigned height, unsigned layers)
{
   D3D11_TEXTURE2D_DESC desc;

   memset(&desc, 0, sizeof(desc));
   desc.Width            = width;
   desc.Height           = height;
   desc.MipLevels        = 1;
   desc.ArraySize        = layers;
   desc.Format           = format;
   desc.SampleDesc.Count = 1;
   desc.Usage            = D3D11_USAGE_DEFAULT;
   desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
   return SUCCEEDED(ID3D11Device_CreateTexture2D(d3d11_device, &desc, NULL, texture))
      && SUCCEEDED(ID3D11Device_CreateShaderResourceView(d3d11_device, (ID3D11Resource*)*texture, NULL, view));
}

/* The texture the picture of a sync index is drawn into */
static d3d11_target_t *d3d11_target(unsigned index, uint32_t size)
{
   d3d11_target_t *target = &d3d11_targets[index];
   D3D11_TEXTURE2D_DESC desc;

   if (target->size == size)
      return target;
   d3d11_target_destroy(target);

   memset(&desc, 0, sizeof(desc));
   desc.Width            = RHI_X(size);
   desc.Height           = RHI_Y(size);
   desc.MipLevels        = 1;
   desc.ArraySize        = 1;
   desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.SampleDesc.Count = 1;
   desc.Usage            = D3D11_USAGE_DEFAULT;
   desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
   if (     FAILED(ID3D11Device_CreateTexture2D(d3d11_device, &desc, NULL, &target->texture))
         || FAILED(ID3D11Device_CreateRenderTargetView(d3d11_device, (ID3D11Resource*)target->texture, NULL, &target->target))
         || FAILED(ID3D11Device_CreateShaderResourceView(d3d11_device, (ID3D11Resource*)target->texture, NULL, &target->view)))
   {
      d3d11_target_destroy(target);
      return NULL;
   }
   target->size = size;
   return target;
}

static bool d3d11_create(void)
{
   const size_t layer_bytes = (size_t)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint64_t);
   const size_t lines_bytes = (size_t)RHI_FRAME_H * RHI_LINE_WORDS * sizeof(uint32_t);
   D3D11_RASTERIZER_DESC raster;
   D3D11_DEPTH_STENCIL_DESC depth;
   D3D11_BLEND_DESC blend;
   D3D11_BUFFER_DESC buffer;
   unsigned i;

   /* Unsigned textures and their fetches are feature level 10.0's */
   if (d3d11_interface->featureLevel < D3D_FEATURE_LEVEL_10_0)
      return false;

   d3d11_memory = calloc(1, layer_bytes * RHI_LAYERS + lines_bytes);
   if (!d3d11_memory)
      return false;
   for (i = 0; i < RHI_LAYERS; i++)
      d3d11_frame.layer[i] = (uint64_t*)((uint8_t*)d3d11_memory + layer_bytes * i);
   d3d11_frame.lines = (uint32_t*)((uint8_t*)d3d11_memory + layer_bytes * RHI_LAYERS);

   if (     !d3d11_texture_create(&d3d11_layers, &d3d11_layers_view, DXGI_FORMAT_R32G32_UINT, RHI_FRAME_W, RHI_FRAME_H, RHI_LAYERS)
         || !d3d11_texture_create(&d3d11_lines, &d3d11_lines_view, DXGI_FORMAT_R32G32B32A32_UINT, RHI_LINE_WORDS / 4, RHI_FRAME_H, 1)
         || !d3d11_texture_create(&d3d11_picture, &d3d11_picture_view, DXGI_FORMAT_R8G8B8A8_UNORM, RHI_FRAME_W, RHI_FRAME_H, 1))
      return false;

   /* (the container's own byte count is its seventh word) */
   if (     FAILED(ID3D11Device_CreateVertexShader(d3d11_device, rhi_dxbc_quad_vert, rhi_dxbc_quad_vert[6], NULL, &d3d11_quad))
         || FAILED(ID3D11Device_CreatePixelShader(d3d11_device, rhi_dxbc_mix_frag, rhi_dxbc_mix_frag[6], NULL, &d3d11_mix))
         || FAILED(ID3D11Device_CreatePixelShader(d3d11_device, rhi_dxbc_blit_frag, rhi_dxbc_blit_frag[6], NULL, &d3d11_blit)))
      return false;

   memset(&buffer, 0, sizeof(buffer));
   buffer.ByteWidth = 16;
   buffer.Usage     = D3D11_USAGE_DEFAULT;
   buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   if (FAILED(ID3D11Device_CreateBuffer(d3d11_device, &buffer, NULL, &d3d11_push)))
      return false;

   memset(&raster, 0, sizeof(raster));
   raster.FillMode        = D3D11_FILL_SOLID;
   raster.CullMode        = D3D11_CULL_NONE;
   raster.DepthClipEnable = TRUE;
   memset(&depth, 0, sizeof(depth));
   depth.DepthWriteMask   = D3D11_DEPTH_WRITE_MASK_ZERO;
   depth.DepthFunc        = D3D11_COMPARISON_ALWAYS;
   memset(&blend, 0, sizeof(blend));
   blend.RenderTarget[0].SrcBlend              = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlend             = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   return   SUCCEEDED(ID3D11Device_CreateRasterizerState(d3d11_device, &raster, &d3d11_raster))
         && SUCCEEDED(ID3D11Device_CreateDepthStencilState(d3d11_device, &depth, &d3d11_depth))
         && SUCCEEDED(ID3D11Device_CreateBlendState(d3d11_device, &blend, &d3d11_blend));
}

static bool d3d11_reset(retro_environment_t env, retro_log_printf_t log)
{
   const struct retro_hw_render_interface_d3d11 *iface = NULL;

   d3d11_destroy();
   d3d11_log = log;

   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D11
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D11_VERSION
         || !iface->device
         || !iface->context)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 11: the frontend has no render interface.\n");
      return false;
   }
   d3d11_interface = iface;
   d3d11_device    = iface->device;
   d3d11_context   = iface->context;
   d3d11_v2        = (iface->interface_version >= RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2);

   if (!d3d11_create())
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Direct3D 11: the renderer cannot be made on this device.\n");
      d3d11_destroy();
      return false;
   }
   d3d11_ready = true;
   return true;
}

static unsigned d3d11_caps(void)
{
   return d3d11_ready ? RHI_CAP_MIX : 0;
}

static const rhi_frame_t *d3d11_frame_begin(void)
{
   return d3d11_ready ? &d3d11_frame : NULL;
}

static void d3d11_upload(ID3D11Texture2D *texture, unsigned layer, const void *data, unsigned pitch,
      unsigned y, unsigned width, unsigned height)
{
   D3D11_BOX box;

   box.left   = 0;
   box.top    = y;
   box.front  = 0;
   box.right  = width;
   box.bottom = y + height;
   box.back   = 1;
   ID3D11DeviceContext_UpdateSubresource(d3d11_context, (ID3D11Resource*)texture, layer, &box, data, pitch, 0);
}

static void d3d11_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);
   ID3D11ShaderResourceView *views[2];
   ID3D11RenderTargetView *none = NULL;
   d3d11_target_t *target;
   D3D11_VIEWPORT viewport;
   D3D11_RECT scissor;
   unsigned index = 0;
   int32_t crop[4];

   if (!d3d11_ready || !w || !h)
      return;

   if (d3d11_v2)
   {
      /* The texture of this sync index is the frontend's until it says so */
      index = d3d11_interface->get_sync_index(d3d11_interface->handle);
      if (index >= D3D11_SYNC_INDICES)
         return;
      d3d11_interface->wait_sync_index(d3d11_interface->handle);
      d3d11_interface->lock_context(d3d11_interface->handle);
   }
   target = d3d11_target(index, present->size);
   if (!target)
   {
      if (d3d11_v2)
         d3d11_interface->unlock_context(d3d11_interface->handle);
      return;
   }

   /* A view cannot be an input while its texture is the target */
   views[0] = views[1] = NULL;
   ID3D11DeviceContext_PSSetShaderResources(d3d11_context, 0, 2, views);

   if (present->pixels)
   {
      d3d11_upload(d3d11_picture, 0, present->pixels + (size_t)y * RHI_FRAME_W, RHI_FRAME_W * sizeof(uint32_t), y, RHI_FRAME_W, h);
      views[0] = d3d11_picture_view;
   }
   else
   {
      const uint32_t *line = d3d11_frame.lines + (y * RHI_LINE_WORDS);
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

      d3d11_upload(d3d11_lines, 0, d3d11_frame.lines + (y * RHI_LINE_WORDS), RHI_LINE_WORDS * sizeof(uint32_t), y, RHI_LINE_WORDS / 4, h);
      for (layer = 0; width && layer < RHI_LAYERS; layer++)
      {
         if ((layers >> layer) & 1)
            d3d11_upload(d3d11_layers, layer, d3d11_frame.layer[layer] + (size_t)first * RHI_FRAME_W,
                  RHI_FRAME_W * sizeof(uint64_t), first, width, last + 1 - first);
      }
      views[0] = d3d11_layers_view;
      views[1] = d3d11_lines_view;
   }

   /* The target's first row is the top one */
   crop[0] = (int32_t)x;
   crop[1] = (int32_t)y;
   crop[2] = 1;
   crop[3] = 0;
   ID3D11DeviceContext_UpdateSubresource(d3d11_context, (ID3D11Resource*)d3d11_push, 0, NULL, crop, 0, 0);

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

   /* All of it, every frame: the context is the frontend's as well */
   ID3D11DeviceContext_IASetInputLayout(d3d11_context, NULL);
   ID3D11DeviceContext_IASetPrimitiveTopology(d3d11_context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext_VSSetShader(d3d11_context, d3d11_quad, NULL, 0);
   ID3D11DeviceContext_HSSetShader(d3d11_context, NULL, NULL, 0);
   ID3D11DeviceContext_DSSetShader(d3d11_context, NULL, NULL, 0);
   ID3D11DeviceContext_GSSetShader(d3d11_context, NULL, NULL, 0);
   ID3D11DeviceContext_PSSetShader(d3d11_context, present->pixels ? d3d11_blit : d3d11_mix, NULL, 0);
   ID3D11DeviceContext_PSSetConstantBuffers(d3d11_context, 1, 1, &d3d11_push);
   ID3D11DeviceContext_RSSetState(d3d11_context, d3d11_raster);
   ID3D11DeviceContext_RSSetViewports(d3d11_context, 1, &viewport);
   ID3D11DeviceContext_RSSetScissorRects(d3d11_context, 1, &scissor);
   ID3D11DeviceContext_OMSetDepthStencilState(d3d11_context, d3d11_depth, 0);
   ID3D11DeviceContext_OMSetBlendState(d3d11_context, d3d11_blend, NULL, 0xFFFFFFFFu);
   ID3D11DeviceContext_OMSetRenderTargets(d3d11_context, 1, &target->target, NULL);
   ID3D11DeviceContext_PSSetShaderResources(d3d11_context, 0, 2, views);
   ID3D11DeviceContext_Draw(d3d11_context, 3, 0);

   /* ...and the picture cannot be read while it is one */
   ID3D11DeviceContext_OMSetRenderTargets(d3d11_context, 1, &none, NULL);
   if (d3d11_v2)
   {
      d3d11_interface->set_texture(d3d11_interface->handle, target->texture);
      d3d11_interface->unlock_context(d3d11_interface->handle);
   }
   else
   {
      views[0] = target->view;
      views[1] = NULL;
      ID3D11DeviceContext_PSSetShaderResources(d3d11_context, 0, 2, views);
   }
}

static bool d3d11_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   static const struct retro_hw_render_context_negotiation_interface_d3d11 negotiation =
   {
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11,
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11_VERSION,
      RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2
   };

   memset(&d3d11_hw, 0, sizeof(d3d11_hw));
   d3d11_hw.context_type    = RETRO_HW_CONTEXT_D3D11;
   d3d11_hw.version_major   = 10;
   d3d11_hw.version_minor   = 0;
   d3d11_hw.context_reset   = reset;
   d3d11_hw.context_destroy = destroy;
   if (!env(RETRO_ENVIRONMENT_SET_HW_RENDER, &d3d11_hw))
      return false;
   /* (a frontend that does not know the negotiation gives version 1) */
   env(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*)&negotiation);
   return true;
}

const rhi_backend_t rhi_backend_d3d11 =
{
   "d3d11",
   RETRO_HW_CONTEXT_D3D11,
   d3d11_setup,
   d3d11_reset,
   d3d11_destroy,
   d3d11_caps,
   d3d11_frame_begin,
   d3d11_present
};
