#define _POSIX_C_SOURCE 200809L

#include "inspect.h"
#include "archive.h"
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

struct strlist {
    char **items;
    size_t count;
    size_t cap;
};

static void strlist_free(struct strlist *l)
{
    for(size_t i = 0; i < l->count; i++)
        free(l->items[i]);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static int strlist_push(struct strlist *l, const char *s)
{
    if(l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 16;
        char **nitems = realloc(l->items, ncap * sizeof(*nitems));
        if(!nitems)
            return -1;
        l->items = nitems;
        l->cap = ncap;
    }
    l->items[l->count] = strdup(s);
    if(!l->items[l->count])
        return -1;
    l->count++;
    return 0;
}

static int cmp_desc(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sb, sa);
}

static int cmp_asc(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int sftp_error(LIBSSH2_SFTP *sftp, const char *what, const char *path,
                      char *err, size_t errlen)
{
    set_err(err, errlen, "%s %s: SFTP error %lu",
            what, path, libssh2_sftp_last_error(sftp));
    return -1;
}

int snapshots_print(struct remote *r, const char *base_path, FILE *out,
                    char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, base_path, &attrs) != 0)
            return 0; /* no destination directory yet: no snapshots */
        return sftp_error(r->sftp, "cannot open directory", base_path,
                          err, errlen);
    }

    struct strlist names = {0};
    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &attrs);
        if(n == 0)
            break;
        if(n < 0) {
            rc = sftp_error(r->sftp, "cannot read directory", base_path,
                            err, errlen);
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(!snapshot_name_is_valid(name))
            continue;
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))
            continue;
        if(strlist_push(&names, name) != 0) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
    }
    libssh2_sftp_closedir(dh);

    if(rc == 0) {
        qsort(names.items, names.count, sizeof(*names.items), cmp_desc);
        for(size_t i = 0; i < names.count; i++)
            fprintf(out, "%s\n", names.items[i]);
    }
    strlist_free(&names);
    return rc;
}

static int collect_files(LIBSSH2_SFTP *sftp, const char *abs_dir,
                         const char *rel_prefix, struct strlist *out,
                         char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(sftp, abs_dir);
    if(!dh)
        return sftp_error(sftp, "cannot open directory", abs_dir, err, errlen);

    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &attrs);
        if(n == 0)
            break;
        if(n < 0) {
            rc = sftp_error(sftp, "cannot read directory", abs_dir,
                            err, errlen);
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;

        char *abs_child = snapshot_path_join(abs_dir, name);
        char *rel_child = (rel_prefix && *rel_prefix)
                            ? snapshot_path_join(rel_prefix, name)
                            : strdup(name);
        if(!abs_child || !rel_child) {
            free(abs_child);
            free(rel_child);
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        int is_dir = (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                     LIBSSH2_SFTP_S_ISDIR(attrs.permissions);
        if(is_dir) {
            rc = collect_files(sftp, abs_child, rel_child, out, err, errlen);
        }
        else if(strlist_push(out, rel_child) != 0) {
            set_err(err, errlen, "out of memory");
            rc = -1;
        }
        free(abs_child);
        free(rel_child);
        if(rc != 0)
            break;
    }
    libssh2_sftp_closedir(dh);
    return rc;
}

int snapshot_files_print(struct remote *r, const char *base_path,
                         const char *snapshot_name, FILE *out,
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
        int arc = archive_list_snapshot(r, snap_path, &meta, out,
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

    struct strlist files = {0};
    int rc = collect_files(r->sftp, data_path, "", &files, err, errlen);
    free(data_path);
    if(rc == 0) {
        qsort(files.items, files.count, sizeof(*files.items), cmp_asc);
        for(size_t i = 0; i < files.count; i++)
            fprintf(out, "%s\n", files.items[i]);
    }
    strlist_free(&files);
    return rc;
}
