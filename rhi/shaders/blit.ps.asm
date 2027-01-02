; Direct3D 9: the software renderer's picture as it is. The quad's vertices
; are given in the target's pixels, so there is no vertex shader.
ps_3_0
dcl_texcoord0 v0.xy
dcl_2d s0
texld r0, v0, s0
mov oC0, r0
