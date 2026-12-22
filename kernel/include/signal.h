#ifndef SIGNAL_H
#define SIGNAL_H

#include "isr.h"
#include "process.h"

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
 * the restored eax / rax (the result syscall_handler stores), or ends the
 * process with SIGSEGV if the frame is not valid.
 */
long signal_sigreturn(registers_t *f, int rt);

/* A sigaltstack, whichever ABI's stack_t it came from. */
typedef struct
{
    uaddr_t sp;
    uint32_t flags;         /* SS_* */
    size_t size;
} altstack_t;

/* sigaltstack: proc's alternate stack as seen from user stack pointer sp. */
void signal_get_altstack(const process_t *proc, uaddr_t sp, altstack_t *out);

/*
 * sigaltstack: sets proc's alternate stack (or disables it). -EPERM while
 * sp is on it, -EINVAL for bad flags, -ENOMEM if smaller than MINSIGSTKSZ.
 */
int signal_set_altstack(process_t *proc, uaddr_t sp, const altstack_t *ss);

#endif
