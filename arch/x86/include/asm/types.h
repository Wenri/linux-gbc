/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_X86_TYPES_H
#define _ASM_X86_TYPES_H

#include <uapi/asm/types.h>

#ifndef __ASSEMBLER__
/* The width of a general-purpose register, which need not be that of a C long. */
typedef unsigned long x86_reg_t;
#endif

#endif /* _ASM_X86_TYPES_H */
