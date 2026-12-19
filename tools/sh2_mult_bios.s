! sh2_mult_bios.s - a stand-in Saturn BIOS for tools/sh2_mult_test.sh.
!
! Both SH-2s loop over every multiplier instruction - MUL.L, DMULS.L,
! DMULU.L, MULS.W, MULU.W, MAC.L and MAC.W (with SR.S clear and set),
! CLRMAC and the STS, LDS, STS.L
! and LDS.L forms of MACH, MACL and PR - at different distances from each
! other and from loads.  Behind them: a load and a store right behind a wait
! for the multiplier, RTE, a read of the divider right behind its start, and
! the two triplets of a byte load, a compare or test and a conditional
! branch.  The master reads its operands through the cache,
! the slave uncached, so the slave stops mid-instruction on the bus.  Each
! CPU adds its results and the free-running counter into two sums in
! high work RAM (master at 0x06000100, slave at 0x06000200) and counts its
! iterations after them.  Assemble with:
!   sh-elf-as -big -o b.o sh2_mult_bios.s && sh-elf-objcopy -O binary b.o b.bin
! and paste the bytes into sh2_mult_bios.py.
	.text
	.global _start
	.long	entry		! reset PC
	.long	0x06100000	! reset SP
	.long	entry		! manual reset PC
	.long	0x06100000
	.org	0x100
entry:
	mov.l	l_ccr,r1
	mov	#0x10,r0
	mov.b	r0,@r1		! purge
	mov	#1,r0
	mov.b	r0,@r1		! cache on
	mov.l	l_magicaddr,r1
	mov.l	@r1,r0
	mov.l	l_magic,r2
	cmp/eq	r0,r2
	bt	is_slave
	nop
	! ---- master ----
	mov.l	r2,@r1		! mark: next CPU to boot is the slave
	mov.l	l_sf,r1
	mov	#1,r0
	mov.b	r0,@r1
	mov.l	l_comreg,r1
	mov	#2,r0
	mov.b	r0,@r1		! SSHON
	mov.l	l_mres,r14
	mov.l	l_mdata,r3	! data base (cached ROM)
	mov.l	l_mstk,r4
	bra	common
	mov	#0,r10
is_slave:
	mov.l	l_sres,r14
	mov.l	l_sdata,r3	! data base (uncached ROM: bus reads)
	mov.l	l_sstk,r4
	mov.l	l_sstk,r15
	mov	#7,r10
common:
	mov	#0,r11
	mov	#0,r5		! iteration counter
loop:
	mov	r3,r8
	mov	r3,r12
	mov	r3,r13
	add	#64,r13
	mov	r4,r9
	! load-use into MULS.W / MULU.W, STS right behind
	mov.l	@r8+,r0
	muls.w	r0,r1
	sts	macl,r2
	add	r2,r10
	mov.l	@r8+,r1
	mulu.w	r1,r0
	nop
	sts	macl,r6
	add	r6,r10
	mov.l	@r8+,r2
	muls.w	r2,r2
	muls.w	r1,r2
	sts	macl,r7
	add	r7,r11
	! 32-bit multiplies
	dmuls.l	r10,r11
	sts	mach,r6
	sts	macl,r7
	add	r6,r10
	add	r7,r11
	dmulu.l	r6,r7
	nop
	nop
	sts.l	macl,@-r9
	sts.l	mach,@-r9
	mov.l	@r9,r0
	add	r0,r10
	lds.l	@r9+,mach
	lds.l	@r9+,macl
	mul.l	r10,r11
	sts.l	macl,@-r9
	mov.l	@r9+,r0
	add	r0,r11
	! multiply-accumulate chains
	mac.l	@r12+,@r13+
	mac.l	@r12+,@r13+
	mac.w	@r12+,@r13+
	sts	mach,r6
	add	r6,r10
	sts	macl,r6
	add	r6,r11
	clrmac
	mac.w	@r12+,@r13+
	mac.w	@r12+,@r13+
	mac.w	@r12+,@r13+
	mac.l	@r12+,@r13+
	nop
	mac.l	@r12+,@r13+
	! saturating forms (SR.S set; the SH-2 has no SETS/CLRS)
	stc	sr,r0
	or	#2,r0
	ldc	r0,sr
	lds	r10,mach
	lds	r11,macl
	mac.l	@r12+,@r13+
	mac.w	@r12+,@r13+
	mac.w	@r12+,@r13+
	sts	mach,r0
	add	r0,r10
	sts	macl,r0
	add	r0,r11
	stc	sr,r0
	and	#0xFD,r0
	ldc	r0,sr
	mov.l	@r8+,r0
	mac.l	@r8+,@r8+	! n == m
	sts.l	mach,@-r9
	sts.l	macl,@-r9
	mov.l	@r9+,r0
	add	r0,r10
	mov.l	@r9+,r0
	add	r0,r11
	! PR forms, register forms
	sts.l	pr,@-r9
	lds.l	@r9+,pr
	lds	r10,macl
	lds	r11,mach
	sts	pr,r7
	lds	r7,pr
	mul.l	r6,r7
	clrmac
	sts	macl,r0
	add	r0,r11
	mulu.w	r10,r11
	lds	r10,mach
	sts	mach,r0
	add	r0,r10
	dmulu.l	r10,r11
	lds.l	@r8+,macl
	sts	macl,r0
	add	r0,r11
	! a load and a store right behind a wait for the multiplier, each at both
	! placements against a 4-byte boundary
	dmuls.l	r10,r11
	sts	macl,r0
	mov.l	@r8,r1
	add	r1,r10
	dmuls.l	r10,r11
	sts	macl,r0
	mov.l	r0,@-r9
	dmuls.l	r10,r11
	sts	macl,r0
	mov.l	@r9+,r1
	add	r1,r11
	dmuls.l	r10,r11
	sts	macl,r0
	mov.l	r0,@-r9
	add	#4,r9
	! RTE's two stack reads, at both placements
	mov.l	l_rte1,r0
	stc	sr,r1
	mov.l	r1,@-r15
	mov.l	r0,@-r15
	rte
	nop
rte1:
	nop
	mov.l	l_rte2,r0
	stc	sr,r1
	mov.l	r1,@-r15
	mov.l	r0,@-r15
	rte
	nop
rte2:
	! the divider: the quotient read right behind the divide's start, a load
	! right behind that
	mov.l	l_dvsr,r1
	mov	r11,r0
	or	#1,r0
	mov.l	r0,@r1
	mov.l	r10,@(4,r1)
	mov.l	@(4,r1),r0
	mov.l	@r8,r2
	add	r0,r10
	add	r2,r11
	! a byte load, CMP/EQ or TST on it and a conditional branch, taken and not,
	! at both placements
	mov.b	@r8,r0
	cmp/eq	#0x12,r0
	bf	tri1
	add	#1,r11
tri1:
	mov.b	@(1,r8),r0
	tst	#1,r0
	bt	tri2
	add	#1,r10
tri2:
	nop
	mov.b	@r8,r0
	cmp/eq	#0,r0
	bf	tri3
	add	#1,r11
tri3:
	mov.b	@(3,r8),r0
	tst	#1,r0
	bt	tri4
	add	#1,r10
tri4:
	! timing made visible: free-running counter into the sums
	mov.l	l_frc,r1
	mov.b	@r1,r0
	extu.b	r0,r6
	mov.b	@(1,r1),r0
	extu.b	r0,r0
	shll8	r6
	or	r0,r6
	add	r6,r10
	mov.l	r10,@(0,r14)
	mov.l	r11,@(4,r14)
	add	#1,r5
	mov.l	r5,@(8,r14)
	mov.l	r6,@(12,r14)
	bra	loop
	nop
	.align	2
l_ccr:		.long	0xFFFFFE92
l_magicaddr:	.long	0x26000000
l_magic:	.long	0x51A7E5A7
l_sf:		.long	0x20100063
l_comreg:	.long	0x2010001F
l_mres:		.long	0x26000100
l_sres:		.long	0x26000200
l_mdata:	.long	data
l_sdata:	.long	data + 0x20000000
l_mstk:		.long	0x26000800
l_sstk:		.long	0x06000C00
l_frc:		.long	0xFFFFFE12
l_rte1:		.long	rte1
l_rte2:		.long	rte2
l_dvsr:		.long	0xFFFFFF00
	.align	4
data:
	.long	0x12345678, 0x9ABCDEF0, 0x0F1E2D3C, 0x4B5A6978, 0x87968776, 0xFFFF0001, 0x7FFF8000, 0x00010002
	.long	0xDEADBEEF, 0xCAFEBABE, 0x01234567, 0x89ABCDEF, 0x55AA55AA, 0x80000000, 0x7FFFFFFF, 0x00000003
	.long	0x13579BDF, 0x2468ACE0, 0xF0E1D2C3, 0xB4A59687, 0x11111111, 0x22222222, 0x33333333, 0x44444444
	.long	0xA5A5A5A5, 0x5A5A5A5A, 0x0000FFFF, 0xFFFF0000, 0x76543210, 0xFEDCBA98, 0x00C0FFEE, 0xBADF00D5
	.long	0x0BADCAFE, 0x31415926, 0x27182818, 0x16180339, 0x14142135, 0x17320508, 0x22360679, 0x26457513
	.long	0x8BADF00D, 0xFACEB00C, 0x1BADB002, 0xD15EA5E0, 0x0DEFACED, 0xB16B00B5, 0xC0DEDBAD, 0xABAD1DEA
