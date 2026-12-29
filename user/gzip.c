#include "gzip.h"

/* gzip [-cdfklnqrtv] [-1 ... -9] [file...]: see gzip.h. */
int main(int argc, char **argv)
{
    return gzip_main(argc, argv, "gzip");
}
