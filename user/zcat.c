#include "gzip.h"

/* zcat [file...] = gzip -dc: see gzip.h. */
int main(int argc, char **argv)
{
    decompress = to_stdout = 1;
    return gzip_main(argc, argv, "zcat");
}
