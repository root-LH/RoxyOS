#ifndef SIGNAL_H
#define SIGNAL_H

#include "isr.h"

/*
 * Called on every way back to user mode (int 0x80, IRQs, exceptions) with
 * the frame about to be resumed: delivers the current process's next
 * pending signal that it does not block, building a handler frame on its
 * user stack or taking the default action. Returns the frame to resume:
 * another process's if this one stopped or ended.
 */
registers_t *signal_deliver(registers_t *frame);

/*
 * sigreturn (rt = 0) / rt_sigreturn (rt = 1): puts back the registers,
 * FPU and mask saved in the frame at the user stack pointer of f. Returns
 * the restored eax (the result syscall_handler stores), or ends the
 * process with SIGSEGV if the frame is not valid.
 */
int32_t signal_sigreturn(registers_t *f, int rt);

#endif
