#include <stdio.h>

/* A position-independent executable (ET_DYN with ld.so): placed by the kernel. */
int main(void)
{
    printf("Hello from a PIE, main at %p\n", (void *)main);
    return (unsigned long)main >= 0x400000 ? 0 : 1;
}
