#include <stdio.h>

/* A static PIE: ET_DYN without an interpreter, relocates itself (rcrt1). */
static int value = 5;
static int *pointer = &value;      /* needs a relative relocation */

int main(void)
{
    printf("Hello from a static PIE, main at %p\n", (void *)main);
    return *pointer == 5 ? 0 : 1;
}
