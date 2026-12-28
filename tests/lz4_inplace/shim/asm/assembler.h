#ifndef SHIM_ASM_ASSEMBLER_H
#define SHIM_ASM_ASSEMBLER_H
.macro adr_l reg, sym
	adrp \reg, \sym
	add  \reg, \reg, :lo12:\sym
.endm
#endif
