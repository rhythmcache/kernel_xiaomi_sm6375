#ifndef SHIM_ASM_CPUTYPE_H
#define SHIM_ASM_CPUTYPE_H
#define NR_CPUS 8
#define ARM_CPU_PART_CORTEX_A53 0xD03
#define ARM_CPU_PART_CORTEX_A55 0xD05
static inline unsigned int smp_processor_id(void) { return 0; }
/* EL0 cannot read midr_el1; user-space harness uses default (_lz4_decompress_asm). */
static inline unsigned int read_cpuid_part_number(void) { return 0; }
#endif
