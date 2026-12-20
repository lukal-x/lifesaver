#include <stdio.h>
#include <string.h>

static int usage(void) {
    fprintf(stderr,
            "usage:\n"
            "  lifesaver backup  <dir> <user@host:path>   take a snapshot\n"
            "  lifesaver restore <user@host:path> <snapshot> <dir>\n"
            "  lifesaver verify  <user@host:path> <snapshot>\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();

    if (strcmp(argv[1], "backup") == 0) {
        if (argc != 4) return usage();
        fprintf(stderr, "lifesaver: backup not implemented yet\n");
        return 1;
    }
    if (strcmp(argv[1], "restore") == 0) {
        if (argc != 5) return usage();
        fprintf(stderr, "lifesaver: restore not implemented yet\n");
        return 1;
    }
    if (strcmp(argv[1], "verify") == 0) {
        if (argc != 4) return usage();
        fprintf(stderr, "lifesaver: verify not implemented yet\n");
        return 1;
    }
    return usage();
}
