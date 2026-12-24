/* glue between PS3 code (r13 = PS3 thread area, 32-bit descriptors) and Linux code */
	.macro func n
	.section .opd,"aw"
	.align 3
	.globl \n
\n:	.quad .L\n,.TOC.@tocbase,0
	.text
	.align 2
.L\n:
	.endm
/* import entry: r12 = native function descriptor */
	.text
	.globl imp_common_code
imp_common_code:
	mflr 0
	std 0,16(1)
	stdu 1,-176(1)
	std 13,160(1)
	std 2,40(1)
	rldicr 11,1,0,41		/* 4 MB aligned stack area */
	std 13,8(11)
	ld 13,0(11)
	ld 0,0(12)
	ld 2,8(12)
	mtctr 0
	bctrl
	ld 2,40(1)
	rldicr 11,1,0,41
	ld 13,8(11)			/* may have been set by the callee */
	addi 1,1,176
	ld 0,16(1)
	mtlr 0
	blr
/* u64 enter_ps3(u64 func,u64 toc,u64 r13,u64 sp,a0,a1,a2,a3) */
	func enter_ps3
	mflr 0
	std 0,16(1)
	mr 12,1
	stdu 1,-256(1)
	std 2,40(1)
	std 13,112(1)
	std 31,120(1)
	mr 31,1
	mtctr 3
	mr 11,4
	mr 0,5
	mr 1,6
	mr 3,7
	mr 4,8
	mr 5,9
	mr 6,10
	mr 2,11
	mr 13,0
	bctrl
	mr 1,31
	ld 2,40(1)
	ld 13,112(1)
	ld 31,120(1)
	addi 1,1,256
	ld 0,16(1)
	mtlr 0
	blr
/* signal entry: get Linux's r13 back before running C */
	func sig_entry
	mflr 0
	std 0,16(1)
	stdu 1,-128(1)
	mr 6,13
	rldicr 11,1,0,41
	ld 13,0(11)
	bl sig_c
	nop
	addi 1,1,128
	ld 0,16(1)
	mtlr 0
	blr
	.section .note.GNU-stack,"",@progbits
