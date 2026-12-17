/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FSGSBASE_H
#define _ASM_FSGSBASE_H

#ifndef __ASSEMBLER__

#ifdef CONFIG_X86_64

#include <asm/msr.h>

/*
 * Read/write a task's FSBASE or GSBASE. This returns the value that
 * the FS/GS base would have (if the task were to be resumed). These
 * work on the current task or on a non-running (typically stopped
 * ptrace child) task.
 */
extern x86_reg_t x86_fsbase_read_task(struct task_struct *task);
extern x86_reg_t x86_gsbase_read_task(struct task_struct *task);
extern void x86_fsbase_write_task(struct task_struct *task, x86_reg_t fsbase);
extern void x86_gsbase_write_task(struct task_struct *task, x86_reg_t gsbase);

/* Must be protected by X86_FEATURE_FSGSBASE check. */

static __always_inline x86_reg_t rdfsbase(void)
{
	x86_reg_t fsbase;

	asm volatile("rdfsbase %0" : "=r" (fsbase) :: "memory");

	return fsbase;
}

static __always_inline x86_reg_t rdgsbase(void)
{
	x86_reg_t gsbase;

	asm volatile("rdgsbase %0" : "=r" (gsbase) :: "memory");

	return gsbase;
}

static __always_inline void wrfsbase(x86_reg_t fsbase)
{
	asm volatile("wrfsbase %0" :: "r" (fsbase) : "memory");
}

static __always_inline void wrgsbase(x86_reg_t gsbase)
{
	asm volatile("wrgsbase %0" :: "r" (gsbase) : "memory");
}

#include <asm/cpufeature.h>

/* Helper functions for reading/writing FS/GS base */

static inline x86_reg_t x86_fsbase_read_cpu(void)
{
	x86_reg_t fsbase;

	if (boot_cpu_has(X86_FEATURE_FSGSBASE))
		fsbase = rdfsbase();
	else
		rdmsrq(MSR_FS_BASE, fsbase);

	return fsbase;
}

static inline void x86_fsbase_write_cpu(x86_reg_t fsbase)
{
	if (boot_cpu_has(X86_FEATURE_FSGSBASE))
		wrfsbase(fsbase);
	else
		wrmsrq(MSR_FS_BASE, fsbase);
}

extern x86_reg_t x86_gsbase_read_cpu_inactive(void);
extern void x86_gsbase_write_cpu_inactive(x86_reg_t gsbase);
extern x86_reg_t x86_fsgsbase_read_task(struct task_struct *task,
					    unsigned short selector);

#endif /* CONFIG_X86_64 */

#endif /* __ASSEMBLER__ */

#endif /* _ASM_FSGSBASE_H */
