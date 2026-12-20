#define _POSIX_C_SOURCE 200809L

/* Prune old snapshot bags.
 * from the reference: ../lifesaver-references/rsync-time-backup/rsync_tmbackup.sh
 *   - fn_expire_backups() lines 99-169: iterate oldest to newest and remove
 *     expired backups while keeping the protected/newest backup
 *   - fn_expire_backup() lines 87-96: safety check then recursive rm -rf
 * my inference: keep-last-N policy over dated snapshot directories using
 * snapshot_remove_tree over SFTP. */

#include "prune.h"
#include "snapshot.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

struct namelist {
    char **items;
    size_t count;
    size_t cap;
};

static void namelist_free(struct namelist *l)
{
    for(size_t i = 0; i < l->count; i++)
        free(l->items[i]);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static int namelist_push(struct namelist *l, const char *name)
{
    if(l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 8;
        char **ni = realloc(l->items, ncap * sizeof(*ni));
        if(!ni)
            return -1;
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->count] = strdup(name);
    if(!l->items[l->count])
        return -1;
    l->count++;
    return 0;
}

static int cmp_asc(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

int prune_snapshots(struct remote *r, const char *base_path,
                    unsigned long keep, int dry_run, FILE *out,
                    char *err, size_t errlen)
{
    if(keep < 1)
        keep = 1;

    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, base_path, &attrs) != 0)
            return 0; /* no destination directory: nothing to prune */
        set_err(err, errlen, "cannot open destination %s: SFTP error %lu",
                base_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }

    struct namelist names = {0};
    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &attrs);
        if(n == 0)
            break;
        if(n < 0) {
            set_err(err, errlen, "cannot read destination %s: SFTP error %ld",
                    base_path, (long)n);
            rc = -1;
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(!snapshot_name_is_valid(name))
            continue;
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))
            continue;
        if(namelist_push(&names, name) != 0) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
    }
    libssh2_sftp_closedir(dh);

    if(rc == 0 && names.count > keep) {
        qsort(names.items, names.count, sizeof(*names.items), cmp_asc);
        size_t drop = names.count - keep;
        for(size_t i = 0; i < drop; i++) {
            if(dry_run) {
                fprintf(out, "would delete %s\n", names.items[i]);
                continue;
            }
            char *path = snapshot_path_join(base_path, names.items[i]);
            if(!path) {
                set_err(err, errlen, "out of memory");
                rc = -1;
                break;
            }
            rc = snapshot_remove_tree(r->sftp, path, err, errlen);
            free(path);
            if(rc != 0)
                break;
            fprintf(out, "deleted %s\n", names.items[i]);
        }
    }

    namelist_free(&names);
    return rc;
}
