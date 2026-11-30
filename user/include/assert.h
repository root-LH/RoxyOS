/* No include guard: assert() follows NDEBUG at each inclusion, as in C. */

#undef assert

#ifdef NDEBUG
#define assert(expr) ((void)0)
#else

/* Prints "file:line: func: Assertion `expr' failed." and calls abort(). */
void __assert_fail(const char *expr, const char *file, int line, const char *func)
    __attribute__((noreturn));

#define assert(expr) \
    ((expr) ? (void)0 : __assert_fail(#expr, __FILE__, __LINE__, __func__))

#endif
