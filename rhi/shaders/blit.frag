#version 450
/* A picture of the software renderer: XRGB8888, sent as bytes in the order
 * blue, green, red. */
layout(set = 0, binding = 0) uniform sampler2D picture;

layout(push_constant) uniform Push
{
   ivec4 crop;   /* as in mix.frag */
} push;

layout(location = 0) out vec4 colour;

void main()
{
   ivec2 target = ivec2(gl_FragCoord.xy);

   colour = vec4(texelFetch(picture, ivec2(push.crop.x + target.x, push.crop.y + push.crop.w + push.crop.z * target.y), 0).bgr, 1.0);
}
