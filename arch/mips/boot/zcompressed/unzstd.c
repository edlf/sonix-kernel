// SPDX-License-Identifier: GPL-2.0
/*
 * zstd for the Ingenic xImage loader: head.S calls decompress_kernel() as it
 * does misc.c's gunzip, and the kernel's own preboot zstd decoder does the
 * work (as in arch/mips/boot/compressed/decompress.c).
 */
#define DISABLE_BRANCH_PROFILING
#define __NO_FORTIFY
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/string.h>

/* the heap (zstd's ~160 KiB workspace) starts after the loader's bss */
#define HEAP_SIZE	0x100000

unsigned long free_mem_ptr;
unsigned long free_mem_end_ptr;
extern unsigned char _end[];

void flushcaches(void);
void error(char *x);
void decompress_kernel(unsigned int imageaddr, unsigned int imagesize,
		       unsigned int loadaddr);

/* no UART here, as in misc.c: a failed unpack stops */
void error(char *x)
{
	while (1)
		;
}

#define STATIC static
#include "../../../../lib/decompress_unzstd.c"

void decompress_kernel(unsigned int imageaddr, unsigned int imagesize,
		       unsigned int loadaddr)
{
	free_mem_ptr = ((unsigned long)_end + 7) & ~7UL;
	free_mem_end_ptr = free_mem_ptr + HEAP_SIZE;

	if (__decompress((unsigned char *)imageaddr, imagesize, NULL, NULL,
			 (unsigned char *)loadaddr, 0, NULL, error) < 0)
		error("zstd");

	flushcaches();
}
