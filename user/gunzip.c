#include "gzip.h"

/* gunzip [-cfklqrtv] [file...] = gzip -d: see gzip.h. */
int main(int argc, char **argv)
{
    decompress = 1;
    return gzip_main(argc, argv, "gunzip");
}
