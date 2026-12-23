#include <sha256.h>
#include "digest.h"

/* sha256sum [-b] [file...], sha256sum -c [-q] [-s] [file...]: see digest.h. */
static int sha256_file(FILE *f, unsigned char *out)
{
    static unsigned char buf[4096];
    sha256_t s;
    size_t n;

    sha256_init(&s);

    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        sha256_update(&s, buf, n);

    sha256_final(&s, out);
    return ferror(f) ? -1 : 0;
}

int main(int argc, char **argv)
{
    return digest_main(argc, argv, "sha256sum", sha256_file, SHA256_SIZE);
}
