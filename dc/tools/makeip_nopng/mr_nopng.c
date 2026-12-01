/* ge007-dreamcast: KOS's makeip without libpng. Its mr.c turns a PNG into the boot logo
   (MR format) for the IP.BIN; this replacement leaves logos out (the port uses none), so
   makeip builds with no image libraries. */
#include <stdio.h>
#include <stdlib.h>

char *mr_get_friendly_supported_format(void) {
    return "(none: built without libpng)";
}

void mr_export(char *fn_imgin, char *fn_imgout) {
    (void) fn_imgout;
    fprintf(stderr, "makeip: logo %s not supported (built without libpng)\n", fn_imgin);
    exit(1);
}

void mr_inject(char *ip, char *fn_imgin, char *fn_imgout) {
    (void) ip;
    (void) fn_imgout;
    fprintf(stderr, "makeip: logo %s not supported (built without libpng)\n", fn_imgin);
    exit(1);
}
