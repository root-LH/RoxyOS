#include <stdio.h>
#include <string.h>

/* Dynamically linked hello: exits 0 if it got its arguments ("a b" when given). */
int main(int argc, char **argv)
{
    printf("Hello from a dynamically linked musl binary! argc = %d\n", argc);
    return argc == 1 || (argc == 3 && !strcmp(argv[1], "a") && !strcmp(argv[2], "b")) ? 0 : 1;
}
