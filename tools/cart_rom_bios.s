! cart_rom_bios.s - a stand-in Saturn BIOS for tools/cart_rom_test.sh.
!
! Reads the cartridge slot the way the BIOS and a ROM cart's game do and
! leaves what it read in high work RAM, longs from 0x06000104 on:
!
!   the ID at 0x24FFFFFE as a word, then 0x24FFFFFF as a byte
!   the longs at 0x22000000, 0x22080000, 0x2207FFFC and 0x221FFFFC
!   r0 as the routines at 0x02000100 and 0x02080100 return it, or 0 for
!   both when the long at 0x22000000 is not 0x524F4D21: no ROM to call
!
! and then writes 0x43415254 to 0x06000100.  Assemble with:
!   sh-elf-as -big -o b.o cart_rom_bios.s && sh-elf-objcopy -O binary b.o b.bin
! and paste the bytes into cart_rom_bios.py.
	.text
	.global _start
	.long	entry		! reset PC
	.long	0x06100000	! reset SP
	.long	entry		! manual reset PC
	.long	0x06100000
	.org	0x100
entry:
	mov.l	l_out,r4
	mov.l	l_id,r1
	mov.w	@r1,r0
	extu.w	r0,r0
	mov.l	r0,@(4,r4)
	mov.b	@(1,r1),r0
	extu.b	r0,r0
	mov.l	r0,@(8,r4)
	mov.l	l_rom,r1
	mov.l	@r1,r5
	mov.l	r5,@(12,r4)
	mov.l	l_rom512,r1
	mov.l	@r1,r0
	mov.l	r0,@(16,r4)
	mov.l	l_last512,r1
	mov.l	@r1,r0
	mov.l	r0,@(20,r4)
	mov.l	l_last2m,r1
	mov.l	@r1,r0
	mov.l	r0,@(24,r4)
	mov	#0,r6
	mov	#0,r7
	mov.l	l_sig,r0
	cmp/eq	r0,r5
	bf	store
	mov.l	l_call,r1
	jsr	@r1
	nop
	mov	r0,r6
	mov.l	l_call512,r1
	jsr	@r1
	nop
	mov	r0,r7
store:
	mov.l	r6,@(28,r4)
	mov.l	r7,@(32,r4)
	mov.l	l_magic,r0
	mov.l	r0,@r4
done:
	bra	done
	nop
	.align	2
l_out:		.long	0x06000100
l_id:		.long	0x24FFFFFE
l_rom:		.long	0x22000000
l_rom512:	.long	0x22080000
l_last512:	.long	0x2207FFFC
l_last2m:	.long	0x221FFFFC
l_sig:		.long	0x524F4D21
l_call:		.long	0x02000100
l_call512:	.long	0x02080100
l_magic:	.long	0x43415254
