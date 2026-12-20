#define _POSIX_C_SOURCE 200809L

/* Snapshot delete / rename.
 * from the reference: ../lifesaver-references/borg/docs/usage/delete.rst.inc
 *   (delete NAME with --dry-run option) and rename.rst.inc
 *   (rename OLDNAME NEWNAME).
 * my inference: protect the newest snapshot unless --force, reject unsafe
 * names/path traversal, and unlink/rename bag directories via SFTP so
 * hardlinked sibling snapshots remain intact. */

#include "snapops.h"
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

static int snapshot_is_dir(struct remote *r, const char *base_path,
                           const char *name, int *exists,
                           char *err, size_t errlen)
{
    *exists = 0;
    char *path = snapshot_path_join(base_path, name);
    if(!path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    memset(&attrs, 0, sizeof(attrs));
    if(libssh2_sftp_lstat(r->sftp, path, &attrs) != 0) {
        free(path);
        return 0;
    }
    free(path);
    if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
       !LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        set_err(err, errlen, "not a snapshot directory: %s", name);
        return -1;
    }
    *exists = 1;
    return 0;
}

static int find_newest(struct remote *r, const char *base_path,
                       char *out, size_t outlen,
                       char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        set_err(err, errlen, "cannot open destination %s: SFTP error %lu",
                base_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    out[0] = '\0';
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &attrs);
        if(n == 0)
            break;
        if(n < 0) {
            set_err(err, errlen, "cannot read destination %s: SFTP error %ld",
                    base_path, (long)n);
            libssh2_sftp_closedir(dh);
            return -1;
        }
        name[sizeof(name) - 1] = '\0';
        if(!snapshot_ref_is_valid(name))
            continue;
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))
            continue;
        if(!out[0] || strcmp(name, out) > 0) {
            if(strlen(name) + 1 > outlen) {
                set_err(err, errlen, "snapshot name too long");
                libssh2_sftp_closedir(dh);
                return -1;
            }
            strcpy(out, name);
        }
    }
    libssh2_sftp_closedir(dh);
    return 0;
}

int delete_snapshot(struct remote *r, const char *base_path,
                    const char *snapshot_name, int force, int dry_run,
                    FILE *out, char *err, size_t errlen)
{
    if(!snapshot_ref_is_valid(snapshot_name)) {
        set_err(err, errlen, "invalid snapshot name: %s", snapshot_name);
        return -1;
    }
    int exists = 0;
    if(snapshot_is_dir(r, base_path, snapshot_name, &exists,
                       err, errlen) != 0)
        return -1;
    if(!exists) {
        set_err(err, errlen, "snapshot not found: %s", snapshot_name);
        return -1;
    }
    char newest[512];
    if(find_newest(r, base_path, newest, sizeof(newest), err, errlen) != 0)
        return -1;
    if(!force && strcmp(newest, snapshot_name) == 0) {
        set_err(err, errlen,
                "refusing to delete newest snapshot %s; use --force",
                snapshot_name);
        return -1;
    }
    if(dry_run) {
        fprintf(out, "would delete %s\n", snapshot_name);
        return 0;
    }
    char *path = snapshot_path_join(base_path, snapshot_name);
    if(!path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    int rc = snapshot_remove_tree(r->sftp, path, err, errlen);
    free(path);
    if(rc == 0)
        fprintf(out, "deleted %s\n", snapshot_name);
    return rc;
}

int rename_snapshot(struct remote *r, const char *base_path,
                    const char *old_name, const char *new_name,
                    FILE *out, char *err, size_t errlen)
{
    if(!snapshot_ref_is_valid(old_name)) {
        set_err(err, errlen, "invalid snapshot name: %s", old_name);
        return -1;
    }
    if(!snapshot_ref_is_valid(new_name)) {
        set_err(err, errlen, "invalid new snapshot name: %s", new_name);
        return -1;
    }
    if(strcmp(old_name, new_name) == 0) {
        set_err(err, errlen, "source and destination names are the same");
        return -1;
    }
    int exists = 0;
    if(snapshot_is_dir(r, base_path, old_name, &exists, err, errlen) != 0)
        return -1;
    if(!exists) {
        set_err(err, errlen, "snapshot not found: %s", old_name);
        return -1;
    }
    if(snapshot_is_dir(r, base_path, new_name, &exists, err, errlen) != 0)
        return -1;
    if(exists) {
        set_err(err, errlen, "snapshot already exists: %s", new_name);
        return -1;
    }
    char *old_path = snapshot_path_join(base_path, old_name);
    char *new_path = snapshot_path_join(base_path, new_name);
    if(!old_path || !new_path) {
        free(old_path);
        free(new_path);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    int rc = snapshot_publish(r->sftp, old_path, new_path, err, errlen);
    free(old_path);
    free(new_path);
    if(rc == 0)
        fprintf(out, "renamed %s -> %s\n", old_name, new_name);
    return rc;
}
