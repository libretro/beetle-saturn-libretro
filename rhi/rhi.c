/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi.c - which hardware renderer the "Renderer" core option means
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

#include <string.h>

#include "rhi.h"

/* Everything a build has */
static const rhi_backend_t *const rhi_backends[] =
{
#ifdef RHI_VULKAN
   &rhi_backend_vulkan,
#endif
#ifdef RHI_METAL
   &rhi_backend_metal,
#endif
#ifdef RHI_D3D12
   &rhi_backend_d3d12,
#endif
#ifdef RHI_D3D11
   &rhi_backend_d3d11,
#endif
#ifdef RHI_OPENGL
   &rhi_backend_gl,
#endif
#ifdef RHI_D3D9
   &rhi_backend_d3d9,
#endif
   NULL
};

const rhi_backend_t *rhi_select(const char *option, retro_environment_t env, retro_log_printf_t log)
{
   unsigned preferred = RETRO_HW_CONTEXT_NONE;
   unsigned i;

   if (!option || !strcmp(option, "software"))
      return NULL;

   if (strcmp(option, "auto"))
   {
      for (i = 0; rhi_backends[i]; i++)
      {
         if (!strcmp(option, rhi_backends[i]->name))
            return rhi_backends[i];
      }
      if (log)
         log(RETRO_LOG_WARN, "[RHI] This build has no renderer \"%s\": using the software renderer.\n", option);
      return NULL;
   }

   /* The frontend writes its driver's context whether or not it returns
    * true: false means that it cannot switch drivers. */
   env(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
   /* Every OpenGL is the one backend's */
   if (     preferred == RETRO_HW_CONTEXT_OPENGL_CORE
         || preferred == RETRO_HW_CONTEXT_OPENGLES2
         || preferred == RETRO_HW_CONTEXT_OPENGLES3
         || preferred == RETRO_HW_CONTEXT_OPENGLES_VERSION)
      preferred = RETRO_HW_CONTEXT_OPENGL;

   /* Direct3D 9 only ever shows the software renderer's frames, which the
    * software renderer does with a copy less: it is for who asks for it */
   if (preferred == RETRO_HW_CONTEXT_D3D9)
      return NULL;

   for (i = 0; rhi_backends[i]; i++)
   {
      if (rhi_backends[i]->context_type == (enum retro_hw_context_type)preferred)
         return rhi_backends[i];
   }
   return NULL;
}
