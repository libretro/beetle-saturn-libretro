! Stand-in BIOS for tools/vdp2_active_test.py.
! Show a solid red back screen with black borders. Cycle 224p, 240p,
! and either 480i or PAL 256p, holding each mode for four fields.
	.text
	.long	entry,0x06100000,entry,0x06100000
	.org	0x100
entry:
	mov.l	vdp2_regs,r1
	mov.l	vdp2_vram,r2
	mov	#31,r0
	mov.w	r0,@r2		! red back screen, BKTA defaults to VRAM word 0
	mov.w	@(4,r1),r0
	tst	#1,r0		! TVSTAT PAL bit
	bf	pal
	mov.w	mode_480i,r5
	bra	repeat
	nop
pal:
	mov.w	mode_256p,r5
repeat:
	mov.w	mode_224p,r0
	bsr	show_mode
	nop
	mov.w	mode_240p,r0
	bsr	show_mode
	nop
	mov	r5,r0
	bsr	show_mode
	nop
	bra	repeat
	nop

show_mode:
	mov.w	r0,@r1		! TVMD
	mov	#4,r3
active:
	mov.w	@(4,r1),r0
	tst	#8,r0		! wait until active display
	bf	active
blank:
	mov.w	@(4,r1),r0
	tst	#8,r0		! wait until vertical blank
	bt	blank
	dt	r3
	bf	active
	rts
	nop

	.align	2
vdp2_regs: .long 0x25f80000
vdp2_vram: .long 0x25e00000
mode_224p: .word 0x8000
mode_240p: .word 0x8010
mode_480i: .word 0x80d0
mode_256p: .word 0x8020
