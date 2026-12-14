! vdp2_slot_bios.s - a stand-in Saturn BIOS for tools/vdp2_slot_test.sh.
!
! Shows one picture on NBG0: a 1024 by 512 bitmap of 256 colours at VRAM 0,
! which fills VRAM-A with its lines 0 to 255 and VRAM-B with the rest, 144
! lines scrolled up so that the screen's upper half comes from VRAM-A and
! its lower half from VRAM-B.  No pixel repeats along a line in less than
! 256 pixels, so a half shown 4 or 8 pixels off is another picture.
!
! The long at 0x10 picks a case of the table at the end: the screen's
! width, the slots NBG0's bitmap reads take in each bank's cycle pattern,
! and how many bytes further on each bank's lines are written.  A bank
! whose reads fetch that far ahead shows its half in place, so every case
! but the two controls and the shifted one shows its control's picture.
!
! When the picture stands it writes 0x56445032 to high work RAM at
! 0x06000100.  Assemble with:
!   sh-elf-as -big -o b.o vdp2_slot_bios.s && sh-elf-objcopy -O binary b.o b.bin
! and paste the bytes into vdp2_slot_bios.py.
	.text
	.global _start
	.long	entry		! reset PC
	.long	0x06100000	! reset SP
	.long	entry		! manual reset PC
	.long	0x06100000
test_case:
	.long	0		! the case, set by vdp2_slot_bios.py
	.org	0x100
entry:
	mov.l	l_ccr,r1
	mov	#0x10,r0
	mov.b	r0,@r1		! purge
	mov	#1,r0
	mov.b	r0,@r1		! cache on
	mov.l	l_case,r0
	mov.l	@r0,r0
	shll2	r0
	shll2	r0		! 16 bytes a case
	mov.l	l_cases,r14
	add	r0,r14
	! ---- every VDP2 register to zero, then the ones the picture needs ----
	mov.l	l_vdp2,r13
	mov	r13,r1
	mov	#0x48,r2
	shll	r2		! 0x120 bytes of registers
	mov	#0,r0
clear:
	mov.w	r0,@r1
	add	#2,r1
	dt	r2
	bf	clear
	mov.l	l_regs,r1
regs:
	mov.w	@r1+,r0		! a register's offset, the list ends at 0xFFFF
	cmp/pz	r0
	bf	regs_done
	mov.w	@r1+,r2
	mov.w	r2,@(r0,r13)
	bra	regs
	nop
regs_done:
	mov.w	@(2,r14),r0
	mov.w	r0,@(0x10,r13)	! CYCA0L: VRAM-A, T0 to T3
	mov.w	@(4,r14),r0
	mov.w	r0,@(0x12,r13)	! CYCA0U: VRAM-A, T4 to T7
	mov.w	@(6,r14),r0
	mov.w	r0,@(0x18,r13)	! CYCB0L: VRAM-B, T0 to T3
	mov.w	@(8,r14),r0
	mov.w	r0,@(0x1A,r13)	! CYCB0U: VRAM-B, T4 to T7
	mov.w	@(14,r14),r0
	tst	r0,r0
	bt	no_split	! 0: VRAM-B not split
	mov.w	r0,@(0x1C,r13)	! CYCB1L: VRAM-B1, T0 to T3
	mov.w	w_0200,r0
	mov.w	r0,@(0x0E,r13)	! RAMCTL: VRAM-B split in B0 and B1
no_split:
	! ---- colour RAM: 256 colours, no two the same ----
	mov.l	l_cram,r1
	mov	#0,r0
	mov.w	w_0101,r3
	mov.w	w_7fff,r4
	mov	#1,r2
	shll8	r2
cram:
	mov	r0,r5
	and	r4,r5
	mov.w	r5,@r1
	add	#2,r1
	add	r3,r0
	dt	r2
	bf	cram
	! ---- the bitmap: VRAM-A's 256 lines, then VRAM-B's ----
	mov.l	l_vram,r1
	mov	#0,r5		! 13 times the line
	mov.w	@(10,r14),r0
	bsr	fill
	nop
	mov.w	@(12,r14),r0
	bsr	fill
	nop
	! ---- display on ----
	mov.w	@r14,r0
	mov.w	r0,@r13		! TVMD
	mov.l	l_done,r1
	mov.l	l_mark,r0
	mov.l	r0,@r1
stop:
	bra	stop
	nop

! Writes 256 lines of 1024 bytes at r1, r0 bytes further on: the byte at
! column a of line y is 7 * (a - r0) + 13 * y.  The pixels pushed past the
! line's end come back at its start, as 7 * 1024 is a multiple of 256.
fill:
	mov	r0,r6
	shll2	r6
	shll	r6
	sub	r0,r6		! 7 times the bytes further on
	mov	#1,r2
	shll8	r2		! 256 lines
fill_line:
	mov	r5,r3
	sub	r6,r3
	mov	#4,r4
	shll8	r4		! 1024 bytes
fill_byte:
	mov.b	r3,@r1
	add	#1,r1
	add	#7,r3
	dt	r4
	bf	fill_byte
	add	#13,r5
	dt	r2
	bf	fill_line
	rts
	nop

	.align	2
l_ccr:		.long	0xFFFFFE92
l_case:		.long	test_case
l_cases:	.long	cases
l_vdp2:		.long	0x25F80000
l_regs:		.long	regs_table
l_cram:		.long	0x25F00000
l_vram:		.long	0x25E00000
l_done:		.long	0x26000100
l_mark:		.long	0x56445032
w_0101:		.word	0x0101
w_7fff:		.word	0x7FFF
w_0200:		.word	0x0200

	.align	2
regs_table:
	.word	0x0014, 0xFFFF	! CYCA1L: no reads, the banks are not split
	.word	0x0016, 0xFFFF	! CYCA1U
	.word	0x001C, 0xFFFF	! CYCB1L
	.word	0x001E, 0xFFFF	! CYCB1U
	.word	0x0020, 0x0101	! BGON: NBG0 on, its colour 0 shown
	.word	0x0028, 0x001E	! CHCTLA: NBG0 a 1024 by 512 bitmap, 256 colours
	.word	0x0074, 144	! SCYIN0: VRAM-B's lines from the screen's line 112
	.word	0x0078, 0x0001	! ZMXIN0: no zoom
	.word	0x007C, 0x0001	! ZMYIN0
	.word	0x00F8, 0x0007	! PRINA: NBG0's priority
	.word	0xFFFF

! TVMD, then NBG0's bitmap reads (4) in VRAM-A's T0 to T3 and T4 to T7 and
! in VRAM-B's (VRAM-B0's when split), then the bytes further on VRAM-A's and
! VRAM-B's lines are written, then VRAM-B1's T0 to T3 with VRAM-B split, or
! 0 for no split.  A width of 640 has T0 to T3 alone.
	.align	2
cases:
	.word	0x8002, 0x44FF, 0xFFFF, 0x44FF, 0xFFFF, 0, 0, 0	! 0: 640, both T0 T1: the control
	.word	0x8002, 0x44FF, 0xFFFF, 0xFF44, 0xFFFF, 0, 8, 0	! 1: B T2 T3 fetches 8 pixels ahead
	.word	0x8002, 0xFF44, 0xFFFF, 0x44FF, 0xFFFF, 8, 0, 0	! 2: A T2 T3 fetches 8 pixels ahead
	.word	0x8002, 0x44FF, 0xFFFF, 0xF44F, 0xFFFF, 0, 4, 0	! 3: B T1 T2 fetches 4 pixels ahead
	.word	0x8002, 0xFF44, 0xFFFF, 0xFF44, 0xFFFF, 0, 0, 0	! 4: both T2 T3 fetch in place
	.word	0x8002, 0x44FF, 0xFFFF, 0x44FF, 0xFFFF, 0, 8, 0	! 5: the control, VRAM-B's lines 8 on
	.word	0x8001, 0x44FF, 0xFFFF, 0x44FF, 0xFFFF, 0, 0, 0	! 6: 352, both T0 T1: the control
	.word	0x8001, 0x44FF, 0xFFFF, 0xFFFF, 0x44FF, 0, 0, 0	! 7: B T4 T5, both read in place
	.word	0x8001, 0x44FF, 0xFFFF, 0xFF44, 0xFFFF, 0, 0, 0	! 8: B T2 T3, both read in place
	.word	0x8002, 0xFFFF, 0xFFFF, 0x44FF, 0xFFFF, 0, 0, 0x44FF	! 9: 640, A none, B0 and B1 T0 T1: the control
	.word	0x8002, 0xFFFF, 0xFFFF, 0xFF44, 0xFFFF, 0, 0, 0x44FF	! 10: B0 T2 T3, B1 T0 T1, one chip: in place
