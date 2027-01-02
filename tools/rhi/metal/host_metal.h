/* What tools/rhi/metal/air_native.py makes of the Metal renderer's shaders
 * (air_native.c), for the stand-in of tools/rhi/host_metal.c. */
#ifndef RHI_HOST_METAL_H
#define RHI_HOST_METAL_H

#include <stdint.h>

enum
{
   SIM_ARG_BUFFER = 1,   /* index; size: the bytes it reads */
   SIM_ARG_TEXTURE,      /* index; shape: 0 2D, 1 2D array; uint */
   SIM_ARG_SAMPLER,      /* index */
   SIM_ARG_POSITION,
   SIM_ARG_VERTEX_ID
};

typedef struct
{
   int kind, index, shape, is_uint, size;
} sim_arg_t;

typedef struct
{
   const uint32_t *library;   /* the bytes the core hands to newLibraryWithData: */
   unsigned bytes;
   int stage;                 /* 0 vertex, 1 fragment */
   void (*run)(void);         /* vertex: (bound, vertex, float out[4]); fragment: (bound, x, y, float out[4]) */
   const sim_arg_t *args;
   unsigned num_args;
} sim_function_t;

extern const sim_function_t sim_functions[];
extern const unsigned sim_num_functions;

#endif
