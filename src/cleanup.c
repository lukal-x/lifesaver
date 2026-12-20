#define _POSIX_C_SOURCE 200809L

/* Stale temp cleanup for interrupted runs.
 * from the reference: ../lifesaver-references/rsync-time-backup/rsync_tmbackup.sh
 *   - lines 460-507: detect a previous failed/interrupted run via its marker
 *     (backup.inprogress containing PID), check if PID is still active, and
 *     recover/resume instead of blindly starting over
 *   - lines 633-634: remove the marker only after a successful run
 * my inference: our incomplete snapshot is the .tmp-<name>-<pid> directory;
 * after taking the destination lock (which recovers stale lock PIDs), remove
 * leftover .tmp-* entries while leaving published dated snapshots alone. */

#include "cleanup.h"
#include "snapshot.h"

#include <stdarg.h>
#include <stdio.h>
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

int cleanup_stale_temps(struct remote *r, const char *base_path,
                        char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, base_path, &attrs) != 0)
            return 0; /* no destination directory yet */
        set_err(err, errlen, "cannot open destination %s: SFTP error %lu",
                base_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }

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
        if(strncmp(name, ".tmp-", 5) != 0)
            continue;
        char *path = snapshot_path_join(base_path, name);
        if(!path) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        fprintf(stderr, "lifesaver: removing stale temporary %s\n", name);
        rc = snapshot_remove_tree(r->sftp, path, err, errlen);
        free(path);
        if(rc != 0)
            break;
    }
    libssh2_sftp_closedir(dh);
    return rc;
}
