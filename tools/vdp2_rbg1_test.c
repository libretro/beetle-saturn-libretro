/* Checks RBG1 with rotation parameter modes 2 and 3, which VDP2 does not allow.
 * This includes the implementation to call SetupRotVars directly. Link the other
 * core objects, excluding vdp2_render.o. */
#include "../mednafen/ss/vdp2_render.c"
#include <stdio.h>

int main(void)
{
   struct VDP2Rend_RotVars rs[2];
   unsigned mode, x;

   memset(rs, 0, sizeof(rs));
   BGON = 0x30; /* RBG0 and RBG1 on */
   for (mode = 2; mode < 4; mode++)
   {
      RPMD = mode;
      SetupRotVars(rs, 352, 0);
      for (x = 0; x < 352; x++)
      {
         if (LB.rotabsel[x] < 2)
            continue;
         fprintf(stderr, "vdp2_rbg1_test: mode %u selects rotation parameter %u of 2\n", mode, LB.rotabsel[x]);
         return 1;
      }
   }
   printf("RBG1 with rotation parameter modes 2 and 3 PASS\n");
   return 0;
}
