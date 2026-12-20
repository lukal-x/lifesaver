#include <stdlib.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "bagit.h"
#include "snapshot.h"
#include "ssh.h"
#include "transfer.h"

static int usage(void)
{
    fprintf(stderr,
            "usage:\n"
            "  lifesaver backup  <dir> <user@host:path>   take a snapshot\n"
            "  lifesaver restore <user@host:path> <snapshot> <dir>\n"
            "  lifesaver verify  <user@host:path> <snapshot>\n");
    return 2;
}

static int parse_or_report(const char *spec, struct dest *d)
{
    char err[512];
    if(dest_parse(spec, d, err, sizeof(err)) != 0) {
        fprintf(stderr, "lifesaver: %s\n", err);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    if(argc < 2)
        return usage();

    if(strcmp(argv[1], "backup") == 0) {
        if(argc != 4)
            return usage();
        struct dest d;
        if(parse_or_report(argv[3], &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        time_t now = time(NULL);
        char name[64];
        snapshot_name(now, name, sizeof(name));
        if(snapshot_create(&r, d.path, name, now, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            remote_close(&r);
            dest_free(&d);
            return 1;
        }
        char *bag_path = snapshot_path_join(d.path, name);
        char prev_name[512];
        int has_prev = snapshot_find_previous(r.sftp, d.path, name,
                                              prev_name, sizeof(prev_name));
        char *prev_path = NULL;
        if(has_prev > 0)
            prev_path = snapshot_path_join(d.path, prev_name);
        if(!bag_path || (has_prev > 0 && !prev_path)) {
            fprintf(stderr, "lifesaver: out of memory\n");
            free(bag_path);
            free(prev_path);
            remote_close(&r);
            dest_free(&d);
            return 1;
        }

        struct transfer_stats stats;
        int rc = 0;
        if(has_prev < 0) {
            fprintf(stderr, "lifesaver: cannot list destination %s\n", d.path);
            rc = -1;
        }
        else {
            rc = transfer_tree(&r, argv[2], bag_path, prev_path, &stats,
                               err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }
        if(rc == 0) {
            rc = bagit_write_manifests(&r, bag_path, argv[2],
                                       err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }

        if(rc == 0)
            fprintf(stderr,
                    "lifesaver: created snapshot bag %s "
                    "(%lu files, %lu transferred, %lu hardlinked, %llu bytes)\n",
                    bag_path, stats.files, stats.transferred,
                    stats.hardlinked, stats.bytes);

        free(bag_path);
        free(prev_path);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "restore") == 0) {
        if(argc != 5)
            return usage();
        struct dest d;
        if(parse_or_report(argv[2], &d) != 0)
            return 2;
        dest_free(&d);
        fprintf(stderr, "lifesaver: restore not implemented yet\n");
        return 1;
    }
    if(strcmp(argv[1], "verify") == 0) {
        if(argc != 4)
            return usage();
        struct dest d;
        if(parse_or_report(argv[2], &d) != 0)
            return 2;
        dest_free(&d);
        fprintf(stderr, "lifesaver: verify not implemented yet\n");
        return 1;
    }
    return usage();
}
