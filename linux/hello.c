/*
 * The first unmodified Linux program: musl's printf, built on the host
 * with gcc -m32 -static against musl (Makefile: build/linux), run as-is.
 */
#include <stdio.h>

int main(int argc, char **argv)
{
    printf("Hello from a static musl binary! argc = %d, argv[0] = %s\n", argc, argv[0]);
    return 0;
}
