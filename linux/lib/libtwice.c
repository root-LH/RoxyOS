/*
 * A shared library the dyn programs are linked against (DT_NEEDED):
 * code, data the program reaches by copy relocation, a constructor and
 * thread-local storage.
 */
int twice_calls;
__thread int twice_tls = 7;

static int ctor_ran;

__attribute__((constructor)) static void twice_init(void)
{
    ctor_ran = 1;
}

int twice(int x)
{
    twice_calls++;
    return 2 * x;
}

int twice_ctor_ran(void)
{
    return ctor_ran;
}

int *twice_tls_addr(void)
{
    return &twice_tls;
}

int (*twice_fn(void))(int)
{
    return twice;
}
