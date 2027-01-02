/* A stand-in for the frontend's side of a hardware context, for the tests of
 * rhi/: it makes a context that draws in memory, answers the environment
 * calls a backend makes, and reads the picture back.
 *
 * The apis: "gl" (OpenGL 3.3 core), "gl2" and "gl1" (the same library saying
 * it is OpenGL 2.1 and 1.4, for the tiers below the mix; "glarb" is the 1.4
 * one with ARB_fragment_program, which "gl1" is told not to have), "gl4"
 * (OpenGL 4.5, whose lent frame is a mapped buffer) and "vulkan". They are
 * Mesa's software rasterizers, so a test needs no GPU. On Windows
 * (host_d3d.c, which tools/rhi/test_d3d.sh runs under wine): "d3d9",
 * "d3d9ff" (a device without shader model 3), "d3d11", "d3d11v1" (a
 * frontend with version 1 of the Direct3D 11 interface) and "d3d12". And
 * "metal" (host_metal.c, which tools/rhi/test_metal.sh builds): a stand-in
 * for Metal that runs the renderer's shaders in software.
 */
#ifndef RHI_TEST_HOST_H
#define RHI_TEST_HOST_H

#include <stdint.h>
#include <boolean.h>
#include <libretro.h>

/* False if the api is not there */
bool host_open(const char *api);
void host_close(void);

/* The retro_environment_t a backend is given */
bool host_environment(unsigned cmd, void *data);

/* After the backend's present: the target's pixels, XRGB8888, top row first,
 * in rows of width pixels. NULL if they cannot be read. */
const uint32_t *host_read(unsigned width, unsigned height);

void host_log(enum retro_log_level level, const char *fmt, ...);

/* The "Renderer" option's value for an api */
#define host_renderer(api) (!strcmp(api, "vulkan") ? "vulkan" : !strcmp(api, "metal") ? "metal" : !strncmp(api, "d3d9", 4) ? "d3d9" : !strncmp(api, "d3d11", 5) ? "d3d11" : !strcmp(api, "d3d12") ? "d3d12" : "opengl")

#endif
