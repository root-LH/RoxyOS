#ifndef FPU_H
#define FPU_H

#include "types.h"

struct process;

/*
 * x87 / SSE register state, switched lazily.
 *
 * The registers belong to one process at a time (the owner). Switching to
 * any other process sets CR0.TS, so its first FPU or SSE instruction
 * raises #NM (device not available); fpu_handle_nm() then saves the
 * owner's registers into its process_t, loads the new process's (or a
 * clean state on its first use) and makes it the owner. Processes that
 * never touch the FPU cost nothing.
 *
 * The kernel itself is built with -mgeneral-regs-only and never uses it.
 */

/* fxsave needs 512 bytes, 16-byte aligned (fnsave uses the first 108). */
#define FPU_STATE_SIZE 512

/* Enables the FPU (and SSE when the CPU has FXSR): CR0.MP/NE, CR4.OSFXSR. */
void fpu_init(void);

/* Called when next is about to run: TS stays clear only for the owner. */
void fpu_switch_to(struct process *next);

/* #NM handler: hands the registers to the current process. */
void fpu_handle_nm(void);

/* The process exits or execs: it no longer owns the registers. */
void fpu_release(struct process *proc);

/* fork: child gets a copy of parent's FPU state. */
void fpu_copy(struct process *child, struct process *parent);

/*
 * Signal frames: copies proc's FPU state (an fxsave image, or fnsave
 * without FXSR) to out[FPU_STATE_SIZE] and returns 1, or returns 0 if it
 * has not used the FPU. fpu_set gives it that state back (sigreturn).
 */
int fpu_get(struct process *proc, uint8_t *out);
void fpu_set(struct process *proc, const uint8_t *state);

#endif
