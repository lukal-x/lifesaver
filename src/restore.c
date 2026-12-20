#define _POSIX_C_SOURCE 200809L

#include "restore.h"
#include "archive.h"
#include "snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static char *path_join(const char *a, const char *b)
{
    if(!a || !*a)
        return strdup(b ? b : "");
    if(!b || !*b)
        return strdup(a);
    size_t alen = strlen(a);
    int slash = a[alen - 1] != '/';
    size_t len = alen + (size_t)slash + strlen(b) + 1;
    char *out = malloc(len);
    if(!out)
        return NULL;
    snprintf(out, len, "%s%s%s", a, slash ? "/" : "", b);
    return out;
}

static int sftp_error(LIBSSH2_SFTP *sftp, const char *what, const char *path,
                      char *err, size_t errlen)
{
    set_err(err, errlen, "%s %s: SFTP error %lu",
            what, path, libssh2_sftp_last_error(sftp));
    return -1;
}

static int ensure_local_dir(const char *path, char *err, size_t errlen)
{
    struct stat st;
    if(lstat(path, &st) == 0) {
        if(!S_ISDIR(st.st_mode)) {
            set_err(err, errlen, "not a directory: %s", path);
            return -1;
        }
        return 0;
    }
    if(errno != ENOENT) {
        set_err(err, errlen, "cannot stat %s: %s", path, strerror(errno));
        return -1;
    }

    char *parent = strdup(path);
    if(!parent) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t len = strlen(parent);
    while(len > 1 && parent[len - 1] == '/')
        parent[--len] = '\0';
    char *slash = strrchr(parent, '/');
    if(slash && slash != parent) {
        *slash = '\0';
        int rc = ensure_local_dir(parent, err, errlen);
        free(parent);
        if(rc != 0)
            return rc;
    }
    else
        free(parent);

    if(mkdir(path, 0755) != 0 && errno != EEXIST) {
        set_err(err, errlen, "cannot create directory %s: %s",
                path, strerror(errno));
        return -1;
    }
    return 0;
}

static void apply_attrs(const char *local_path,
                        const LIBSSH2_SFTP_ATTRIBUTES *attrs)
{
    if(attrs->flags & LIBSSH2_SFTP_ATTR_PERMISSIONS)
        chmod(local_path, (mode_t)(attrs->permissions & 07777));
    if(attrs->flags & LIBSSH2_SFTP_ATTR_ACMODTIME) {
        struct timespec times[2];
        times[0].tv_sec = (time_t)attrs->atime;
        times[0].tv_nsec = 0;
        times[1].tv_sec = (time_t)attrs->mtime;
        times[1].tv_nsec = 0;
        utimensat(AT_FDCWD, local_path, times, 0);
    }
}

static int restore_file(LIBSSH2_SFTP *sftp, const char *remote_path,
                        const char *local_path,
                        const LIBSSH2_SFTP_ATTRIBUTES *attrs,
                        char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *handle = libssh2_sftp_open(
        sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!handle)
        return sftp_error(sftp, "cannot open", remote_path, err, errlen);

    FILE *fp = fopen(local_path, "wb");
    if(!fp) {
        libssh2_sftp_close(handle);
        set_err(err, errlen, "cannot create %s: %s",
                local_path, strerror(errno));
        return -1;
    }

    char buf[32768];
    int rc = 0;
    for(;;) {
        ssize_t n = libssh2_sftp_read(handle, buf, sizeof(buf));
        if(n == 0)
            break;
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            set_err(err, errlen, "cannot read %s: SFTP error %ld",
                    remote_path, (long)n);
            rc = -1;
            break;
        }
        if(fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            set_err(err, errlen, "cannot write %s: %s",
                    local_path, strerror(errno));
            rc = -1;
            break;
        }
    }
    if(fclose(fp) != 0 && rc == 0) {
        set_err(err, errlen, "cannot close %s: %s",
                local_path, strerror(errno));
        rc = -1;
    }
    int close_rc = libssh2_sftp_close(handle);
    if(rc == 0 && close_rc)
        rc = sftp_error(sftp, "cannot close", remote_path, err, errlen);
    if(rc != 0) {
        unlink(local_path);
        return rc;
    }
    apply_attrs(local_path, attrs);
    return 0;
}

static int restore_symlink(LIBSSH2_SFTP *sftp, const char *remote_path,
                          const char *local_path,
                          const LIBSSH2_SFTP_ATTRIBUTES *attrs,
                          char *err, size_t errlen)
{
    char target[4096];
    int n = libssh2_sftp_readlink(sftp, remote_path, target,
                                  (unsigned int)sizeof(target));
    if(n < 0)
        return sftp_error(sftp, "cannot readlink", remote_path, err, errlen);
    target[n] = '\0';
    unlink(local_path);
    if(symlink(target, local_path) != 0) {
        set_err(err, errlen, "cannot create symlink %s: %s",
                local_path, strerror(errno));
        return -1;
    }
    if(attrs->flags & LIBSSH2_SFTP_ATTR_ACMODTIME) {
        struct timespec times[2];
        times[0].tv_sec = (time_t)attrs->atime;
        times[0].tv_nsec = 0;
        times[1].tv_sec = (time_t)attrs->mtime;
        times[1].tv_nsec = 0;
        utimensat(AT_FDCWD, local_path, times, AT_SYMLINK_NOFOLLOW);
    }
    return 0;
}

static int restore_dir(LIBSSH2_SFTP *sftp, const char *remote_dir,
                       const char *local_dir, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(sftp, remote_dir);
    if(!dh)
        return sftp_error(sftp, "cannot open directory", remote_dir,
                          err, errlen);

    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES rdattrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &rdattrs);
        if(n == 0)
            break;
        if(n < 0) {
            rc = sftp_error(sftp, "cannot read directory", remote_dir,
                            err, errlen);
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;

        char *remote_child = path_join(remote_dir, name);
        char *local_child = path_join(local_dir, name);
        if(!remote_child || !local_child) {
            free(remote_child);
            free(local_child);
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }

        LIBSSH2_SFTP_ATTRIBUTES attrs;
        memset(&attrs, 0, sizeof(attrs));
        if(libssh2_sftp_lstat(sftp, remote_child, &attrs) != 0) {
            rc = sftp_error(sftp, "cannot stat", remote_child, err, errlen);
        }
        else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            if(ensure_local_dir(local_child, err, errlen) != 0)
                rc = -1;
            else
                rc = restore_dir(sftp, remote_child, local_child,
                                 err, errlen);
            if(rc == 0)
                apply_attrs(local_child, &attrs);
        }
        else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                LIBSSH2_SFTP_S_ISREG(attrs.permissions)) {
            rc = restore_file(sftp, remote_child, local_child,
                              &attrs, err, errlen);
        }
        else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                LIBSSH2_SFTP_S_ISLNK(attrs.permissions)) {
            rc = restore_symlink(sftp, remote_child, local_child,
                                 &attrs, err, errlen);
        }
        else {
            set_err(err, errlen, "unsupported entry type: %s", remote_child);
            rc = -1;
        }

        free(remote_child);
        free(local_child);
        if(rc != 0)
            break;
    }
    libssh2_sftp_closedir(dh);
    return rc;
}

int restore_snapshot(struct remote *r, const char *base_path,
                     const char *snapshot_name, const char *local_dir,
                     char *err, size_t errlen)
{
    if(!snapshot_name_is_valid(snapshot_name)) {
        set_err(err, errlen, "invalid snapshot name: %s", snapshot_name);
        return -1;
    }
    char *snap_path = snapshot_path_join(base_path, snapshot_name);
    if(!snap_path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    struct archive_meta meta;
    if(archive_detect(r, snap_path, &meta, err, errlen) != 0) {
        free(snap_path);
        return -1;
    }
    if(meta.is_archive) {
        int arc = ensure_local_dir(local_dir, err, errlen);
        if(arc == 0)
            arc = archive_restore_whole(r, snap_path, &meta, local_dir,
                                        err, errlen);
        free(snap_path);
        return arc;
    }
    char *data_path = snapshot_path_join(snap_path, "data");
    free(snap_path);
    if(!data_path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }

    LIBSSH2_SFTP_ATTRIBUTES attrs;
    if(libssh2_sftp_stat(r->sftp, data_path, &attrs) != 0) {
        set_err(err, errlen, "snapshot not found or has no data/: %s",
                snapshot_name);
        free(data_path);
        return -1;
    }
    if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
       !LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        set_err(err, errlen, "snapshot data is not a directory: %s",
                snapshot_name);
        free(data_path);
        return -1;
    }

    int rc = ensure_local_dir(local_dir, err, errlen);
    if(rc == 0)
        rc = restore_dir(r->sftp, data_path, local_dir, err, errlen);
    free(data_path);
    return rc;
}

static int normalize_rel_path(const char *path, char **out,
                              char *err, size_t errlen)
{
    if(!path || !*path) {
        set_err(err, errlen, "empty path");
        return -1;
    }
    if(path[0] == '/') {
        set_err(err, errlen, "path must be relative to snapshot data/: %s",
                path);
        return -1;
    }
    size_t len = strlen(path);
    while(len > 1 && path[len - 1] == '/')
        len--;
    char *copy = malloc(len + 1);
    if(!copy) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    memcpy(copy, path, len);
    copy[len] = '\0';

    char *p = copy;
    while(*p) {
        char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        if(clen == 0 || (clen == 1 && p[0] == '.') ||
           (clen == 2 && p[0] == '.' && p[1] == '.')) {
            set_err(err, errlen, "invalid snapshot path: %s", path);
            free(copy);
            return -1;
        }
        if(!slash)
            break;
        p = slash + 1;
    }
    *out = copy;
    return 0;
}

static int ensure_parent_dir(const char *path, char *err, size_t errlen)
{
    char *parent = strdup(path);
    if(!parent) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char *slash = strrchr(parent, '/');
    if(slash && slash != parent)
        *slash = '\0';
    else if(slash == parent)
        parent[1] = '\0';
    else {
        free(parent);
        parent = strdup(".");
        if(!parent) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
    }
    int rc = ensure_local_dir(parent, err, errlen);
    free(parent);
    return rc;
}

int restore_snapshot_path(struct remote *r, const char *base_path,
                          const char *snapshot_name, const char *path,
                          const char *local_dir,
                          char *err, size_t errlen)
{
    if(!snapshot_name_is_valid(snapshot_name)) {
        set_err(err, errlen, "invalid snapshot name: %s", snapshot_name);
        return -1;
    }
    char *rel = NULL;
    if(normalize_rel_path(path, &rel, err, errlen) != 0)
        return -1;

    char *snap_path = snapshot_path_join(base_path, snapshot_name);
    if(!snap_path) {
        free(rel);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    struct archive_meta meta;
    if(archive_detect(r, snap_path, &meta, err, errlen) != 0) {
        free(rel);
        free(snap_path);
        return -1;
    }
    if(meta.is_archive) {
        int arc = ensure_local_dir(local_dir, err, errlen);
        if(arc == 0)
            arc = archive_restore_path(r, snap_path, &meta, rel, local_dir,
                                       err, errlen);
        free(rel);
        free(snap_path);
        return arc;
    }
    char *data_path = snapshot_path_join(snap_path, "data");
    free(snap_path);
    char *remote_path = data_path ? path_join(data_path, rel) : NULL;
    char *local_target = path_join(local_dir, rel);
    if(!data_path || !remote_path || !local_target) {
        set_err(err, errlen, "out of memory");
        free(rel);
        free(data_path);
        free(remote_path);
        free(local_target);
        return -1;
    }
    free(rel);

    LIBSSH2_SFTP_ATTRIBUTES attrs;
    memset(&attrs, 0, sizeof(attrs));
    if(libssh2_sftp_lstat(r->sftp, remote_path, &attrs) != 0) {
        set_err(err, errlen, "path not found in snapshot %s: %s",
                snapshot_name, path);
        free(data_path);
        free(remote_path);
        free(local_target);
        return -1;
    }

    int rc = 0;
    if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
       LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        if(ensure_local_dir(local_target, err, errlen) == 0) {
            rc = restore_dir(r->sftp, remote_path, local_target,
                             err, errlen);
            if(rc == 0)
                apply_attrs(local_target, &attrs);
        }
        else
            rc = -1;
    }
    else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
            LIBSSH2_SFTP_S_ISREG(attrs.permissions)) {
        if(ensure_parent_dir(local_target, err, errlen) == 0)
            rc = restore_file(r->sftp, remote_path, local_target,
                              &attrs, err, errlen);
        else
            rc = -1;
    }
    else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
            LIBSSH2_SFTP_S_ISLNK(attrs.permissions)) {
        if(ensure_parent_dir(local_target, err, errlen) == 0)
            rc = restore_symlink(r->sftp, remote_path, local_target,
                                 &attrs, err, errlen);
        else
            rc = -1;
    }
    else {
        set_err(err, errlen, "unsupported entry type: %s", remote_path);
        rc = -1;
    }

    free(data_path);
    free(remote_path);
    free(local_target);
    return rc;
}
