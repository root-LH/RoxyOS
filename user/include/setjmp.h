#ifndef _SETJMP_H
#define _SETJMP_H

/* The callee-saved registers, stack pointer and return address (user/lib/setjmp.S). */
#ifdef __x86_64__
typedef long jmp_buf[8];
#else
typedef int jmp_buf[6];
#endif

/* 0 when called; the value given to longjmp when it returns through it. */
int setjmp(jmp_buf env) __attribute__((returns_twice));

/*
 * Returns from the setjmp() that filled env (its function must still be
 * running) with value, or 1 if value is 0.
 */
void longjmp(jmp_buf env, int value) __attribute__((noreturn));

/* No signals here, so these are the same as setjmp/longjmp. */
#define _setjmp(env)          setjmp(env)
#define _longjmp(env, value)  longjmp(env, value)

#endif
