#version 450
/* The VDP2's priority and colour calculation circuit: what MixIt of
 * mednafen/ss/vdp2_render.c does, a dot at a time, with the same integers.
 *
 * layers: the line buffers' dots as they are there, low word in red and high
 *         word in green, a layer of the array for each of rhi.h's RHI_LAYER_.
 * lines:  RHI_LINE_WORDS words for each row of the picture, four to a texel.
 */
layout(set = 0, binding = 0) uniform usampler2DArray layers;
layout(set = 0, binding = 1) uniform usampler2D lines;

layout(push_constant) uniform Push
{
   /* The picture's pixel at the target's first: x, y. The row of a target
    * pixel is y + w + z * its own, so z is -1 where the first row is the
    * bottom one. */
   ivec4 crop;
} push;

layout(location = 0) out vec4 colour;

/* The bits of a dot's low word (PIX_ of vdp2_render.c) */
#define PIX_ISRGB     0x00000001u
#define PIX_LCE       0x00000002u
#define PIX_COE       0x00000004u
#define PIX_COSEL     0x00000008u
#define PIX_CCE       0x00000010u
#define PIX_DOSHAD    0x00000040u
#define PIX_GRAD      0x00010000u
#define PIX_LAYER_CCE 0x00020000u

/* RHI_LINE_FLAGS */
#define SPECIAL_GRAD              1u
#define SPECIAL_EXCC_CRAM0        2u
#define SPECIAL_EXCC_CRAM12       3u
#define SPECIAL_EXCC_LINE_CRAM0   4u
#define SPECIAL_EXCC_LINE_CRAM12  5u
#define SPECIAL_HIRES_CRAM12      6u
#define FLAG_CCRTMD 0x008u
#define FLAG_CCMD   0x010u
#define FLAG_DUALEN 0x020u
#define FLAG_VALID  0x400u

#define LAYER_SPRITE 5
#define LAYER_LINE_COLOUR 6

uvec2 dots[6];
uvec2 back;
uint taken;

/* The dot of the highest priority that is left, and of the later layer among
 * those of one priority. The back screen comes after all of them, and then
 * nothing does. */
uvec2 next_dot()
{
   uint best = ((taken & 0x80u) == 0u) ? 7u : 6u;

   for (int layer = 0; layer < 6; layer++)
   {
      uint key = ((dots[layer].x >> 8) & 0xFFu) + uint(layer);

      if ((taken & (1u << uint(layer))) == 0u && key > best)
         best = key;
   }

   best &= 7u;
   if (best == 6u)
      return uvec2(0u);
   taken |= 1u << best;
   if (best == 7u)
      return back;
   return dots[int(best)];
}

uint average(uint a, uint b)
{
   return ((a + b) - ((a ^ b) & 0x01010101u)) >> 1;
}

uint mix_dot(int i, int row, uint flags, uint line_pix_l, ivec3 offs_a, ivec3 offs_b)
{
   uint special = flags & 7u;
   uint mask = flags >> 16;
   uvec2 pix, pix2, pix3;
   uint blurcake = 0u;

   for (int layer = 0; layer < 6; layer++)
   {
      if ((mask & (1u << uint(layer))) != 0u && !((flags & FLAG_DUALEN) != 0u && layer < 3))
         dots[layer] = texelFetch(layers, ivec3(i, row, layer), 0).rg;
      else
         dots[layer] = uvec2(0u);
   }
   taken = 0u;

   pix = next_dot();
   if ((pix.x & PIX_DOSHAD) != 0u)
   {
      pix = next_dot();
      pix.x |= PIX_DOSHAD;
   }

   /* No blending with a transparent sprite shadow below the topmost layer */
   if ((dots[LAYER_SPRITE].x & PIX_DOSHAD) != 0u)
      taken |= 1u << uint(LAYER_SPRITE);

   if (special == SPECIAL_GRAD)
   {
      int layer = int((flags >> 6) & 7u);
      int step = int((flags >> 9) & 1u) + 1;
      uint pie = 0u, prev1 = 0u, prev0 = 0u;

      if ((mask & (1u << uint(layer))) != 0u)
      {
         pie = texelFetch(layers, ivec3(i, row, layer), 0).g;
         prev1 = texelFetch(layers, ivec3((i >= step) ? (i - step) : 0, row, layer), 0).g;
         prev0 = texelFetch(layers, ivec3((i >= step * 2) ? (i - step * 2) : 0, row, layer), 0).g;
      }
      blurcake = average(average(prev0, prev1), pie);
   }

   /* Colour calculation */
   if ((pix.x & PIX_CCE) != 0u)
   {
      uint fore, sec, ratio;

      pix2 = next_dot();
      pix3 = next_dot();

      if (special == SPECIAL_GRAD)
      {
         if (((pix.x | pix2.x) & PIX_GRAD) != 0u)
            pix2.y = blurcake;
      }
      else if ((pix.x & PIX_LCE) != 0u)
      {
         /* The line colour screen goes in between */
         uvec2 pix4 = pix3;
         uint line_rgb = texelFetch(layers, ivec3(i, row, LAYER_LINE_COLOUR), 0).g;

         pix3 = pix2;
         pix2 = uvec2(line_pix_l, line_rgb);

         if (special == SPECIAL_EXCC_LINE_CRAM0)
         {
            uint third = pix3.y;

            if ((pix3.x & PIX_LAYER_CCE) != 0u)
               third = (third >> 1) & 0x7F7F7Fu;
            pix2.y = average(line_rgb, third);
         }
         else if (special == SPECIAL_EXCC_LINE_CRAM12)
         {
            if ((pix3.x & PIX_ISRGB) != 0u)
            {
               uint third = pix3.y;

               if ((pix3.x & PIX_LAYER_CCE) != 0u && (pix4.x & PIX_ISRGB) != 0u)
                  third = average(third, pix4.y);
               pix2.y = average(line_rgb, third);
            }
         }
      }
      else if (special >= SPECIAL_EXCC_CRAM0 && special <= SPECIAL_EXCC_LINE_CRAM12)
      {
         if ((pix2.x & PIX_LAYER_CCE) != 0u)
         {
            if (special == SPECIAL_EXCC_CRAM0 || special == SPECIAL_EXCC_LINE_CRAM0 || (pix3.x & PIX_ISRGB) != 0u)
               pix2.y = average(pix2.y, pix3.y);
         }
      }

      fore = pix.y;
      sec = pix2.y;
      if (special == SPECIAL_HIRES_CRAM12 && (pix2.x & PIX_ISRGB) == 0u)
         sec = fore;

      if ((flags & FLAG_CCMD) != 0u)
      {
         /* As they are, and no further than white */
         pix.y = min((fore & 0x0000FFu) + (sec & 0x0000FFu), 0x0000FFu)
               | min((fore & 0x00FF00u) + (sec & 0x00FF00u), 0x00FF00u)
               | min((fore & 0xFF0000u) + (sec & 0xFF0000u), 0xFF0000u);
      }
      else
      {
         uint fore_ratio = ((((flags & FLAG_CCRTMD) != 0u) ? pix2.x : pix.x) >> 24) ^ 0x1Fu;
         uint sec_ratio = 0x20u - fore_ratio;

         pix.y = ((((fore & 0x0000FFu) * fore_ratio) + ((sec & 0x0000FFu) * sec_ratio)) >> 5)
               | (((((fore & 0x00FF00u) * fore_ratio) + ((sec & 0x00FF00u) * sec_ratio)) >> 5) & 0x00FF00u)
               | (((((fore & 0xFF0000u) * fore_ratio) + ((sec & 0xFF0000u) * sec_ratio)) >> 5) & 0xFF0000u);
      }
   }

   /* Colour offset */
   if ((pix.x & PIX_COE) != 0u)
   {
      ivec3 offs = ((pix.x & PIX_COSEL) != 0u) ? offs_b : offs_a;
      int r = clamp(offs.x + int(pix.y & 0x0000FFu), 0, 0x0000FF);
      int g = clamp(offs.y + int(pix.y & 0x00FF00u), 0, 0x00FF00);
      int b = clamp(offs.z + int(pix.y & 0xFF0000u), 0, 0xFF0000);

      pix.y = uint(r | g | b);
   }

   /* Sprite shadow */
   if ((pix.x & 0xFFu) >= 0x60u)
      pix.y = (pix.y >> 1) & 0x7F7F7Fu;

   return pix.y;
}

void main()
{
   ivec2 target = ivec2(gl_FragCoord.xy);
   int x = push.crop.x + target.x;
   int y = push.crop.y + push.crop.w + push.crop.z * target.y;
   uvec4 line = texelFetch(lines, ivec2(0, y), 0);
   uint rgb = 0u;

   if ((line.z & FLAG_VALID) != 0u)
   {
      uvec4 line1 = texelFetch(lines, ivec2(1, y), 0);
      int i = x - int(line.x & 0xFFFFu);

      if (i >= 0 && i < int(line.x >> 16))
      {
         ivec4 offs0 = ivec4(texelFetch(lines, ivec2(2, y), 0));
         ivec4 offs1 = ivec4(texelFetch(lines, ivec2(3, y), 0));

         back = line1.xy;
         rgb = mix_dot(i, int(line.w), line.z, line1.z, offs0.xyz, ivec3(offs0.w, offs1.xy));
      }
      else if (x >= int(line.y & 0xFFFFu) && x < int(line.y >> 16))
         rgb = line1.w;
   }

   colour = vec4(float(rgb & 0xFFu), float((rgb >> 8) & 0xFFu), float((rgb >> 16) & 0xFFu), 255.0) / 255.0;
}
