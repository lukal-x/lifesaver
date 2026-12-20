#define _POSIX_C_SOURCE 200809L

/* Stale temp cleanup / interrupted-run resume.
 * from the reference: ../lifesaver-references/rsync-time-backup/rsync_tmbackup.sh
 *   - lines 460-507: detect previous failed/interrupted run via marker with
 *     PID, recover/resume instead of always starting over
 *   - lines 633-634: remove marker only after successful run
 * my inference: the incomplete marker is the Lifesaver-Incomplete tag in
 * bag-info.txt inside .tmp-<name>-<pid>; keep the newest valid incomplete
 * temp only when resuming is allowed (plain transfers with rsync
 * --partial-dir), and remove all other stale .tmp-* entries. */

#include "cleanup.h"
#include "snapshot.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static int read_remote_small(struct remote *r, const char *path,
                             char **out)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, path, LIBSSH2_FXF_READ, 0);
    if(!h)
        return -1;
    size_t cap = 1024, len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        libssh2_sftp_close(h);
        return -1;
    }
    for(;;) {
        if(len + 512 + 1 > cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if(!nb) {
                free(buf);
                libssh2_sftp_close(h);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = libssh2_sftp_read(h, buf + len, cap - len - 1);
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            free(buf);
            libssh2_sftp_close(h);
            return -1;
        }
        if(n == 0)
            break;
        len += (size_t)n;
        if(len > 65536)
            break;
    }
    buf[len] = '\0';
    libssh2_sftp_close(h);
    *out = buf;
    return 0;
}

static int is_incomplete_bag(struct remote *r, const char *base_path,
                             const char *name)
{
    char *tmp = snapshot_path_join(base_path, name);
    if(!tmp)
        return 0;
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    memset(&attrs, 0, sizeof(attrs));
    if(libssh2_sftp_lstat(r->sftp, tmp, &attrs) != 0 ||
       !(attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) ||
       !LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        free(tmp);
        return 0;
    }
    char *bagit = snapshot_path_join(tmp, "bagit.txt");
    char *data = snapshot_path_join(tmp, "data");
    char *info = snapshot_path_join(tmp, "bag-info.txt");
    int ok = 0;
    if(bagit && data && info &&
       libssh2_sftp_stat(r->sftp, bagit, &attrs) == 0 &&
       libssh2_sftp_stat(r->sftp, data, &attrs) == 0) {
        char *text = NULL;
        if(read_remote_small(r, info, &text) == 0) {
            const char *p = strstr(text, "Lifesaver-Incomplete:");
            if(p && (p == text || p[-1] == '\n'))
                ok = 1;
            free(text);
        }
    }
    free(tmp);
    free(bagit);
    free(data);
    free(info);
    return ok;
}

int cleanup_stale_temps(struct remote *r, const char *base_path,
                        int allow_resume, char *resume_name, size_t resume_len,
                        char *err, size_t errlen)
{
    if(resume_name && resume_len > 0)
        resume_name[0] = '\0';
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, base_path, &attrs) != 0)
            return 0; /* no destination directory yet */
        set_err(err, errlen, "cannot open destination %s: SFTP error %lu",
                base_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    struct namelist names = {0};
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    int rc = 0;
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
        if(namelist_push(&names, name) != 0) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
    }
    libssh2_sftp_closedir(dh);
    if(rc != 0) {
        namelist_free(&names);
        return rc;
    }

    char best[512];
    best[0] = '\0';
    if(allow_resume) {
        for(size_t i = 0; i < names.count; i++) {
            if(!is_incomplete_bag(r, base_path, names.items[i]))
                continue;
            if(!best[0] || strcmp(names.items[i], best) > 0) {
                if(strlen(names.items[i]) + 1 > sizeof(best)) {
                    set_err(err, errlen, "temp snapshot name too long");
                    namelist_free(&names);
                    return -1;
                }
                strcpy(best, names.items[i]);
            }
        }
    }

    for(size_t i = 0; i < names.count; i++) {
        if(best[0] && strcmp(names.items[i], best) == 0) {
            if(resume_name && resume_len > 0) {
                if(strlen(best) + 1 > resume_len) {
                    set_err(err, errlen, "temp snapshot name too long");
                    rc = -1;
                    break;
                }
                strcpy(resume_name, best);
            }
            fprintf(stderr,
                    "lifesaver: resuming incomplete backup from %s\n", best);
            continue;
        }
        char *path = snapshot_path_join(base_path, names.items[i]);
        if(!path) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        fprintf(stderr, "lifesaver: removing stale temporary %s\n",
                names.items[i]);
        rc = snapshot_remove_tree(r->sftp, path, err, errlen);
        free(path);
        if(rc != 0)
            break;
    }
    namelist_free(&names);
    return rc;
}

struct leftover {
    char *remote;
    char *local_dir;
    char *name;
};

static int is_rsync_temp_name(const char *name)
{
    size_t len = strlen(name);
    if(len <= 7 || name[0] != '.')
        return 0;
    if(name[len - 7] != '.')
        return 0;
    for(size_t i = len - 6; i < len; i++)
        if(!isalnum((unsigned char)name[i]))
            return 0;
    return 1;
}

static int collect_leftovers(struct remote *r, const char *remote_dir,
                             const char *local_dir, struct leftover **items,
                             size_t *count, size_t *cap,
                             char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, remote_dir);
    if(!dh) {
        set_err(err, errlen, "cannot open %s: SFTP error %lu",
                remote_dir, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES rdattrs;
    int rc = 0;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &rdattrs);
        if(n == 0)
            break;
        if(n < 0) {
            set_err(err, errlen, "cannot read %s: SFTP error %ld",
                    remote_dir, (long)n);
            rc = -1;
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        char *remote_child = snapshot_path_join(remote_dir, name);
        char *local_child = snapshot_path_join(local_dir, name);
        if(!remote_child || !local_child) {
            free(remote_child);
            free(local_child);
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        memset(&attrs, 0, sizeof(attrs));
        if(libssh2_sftp_lstat(r->sftp, remote_child, &attrs) != 0) {
            set_err(err, errlen, "cannot stat %s: SFTP error %lu",
                    remote_child, libssh2_sftp_last_error(r->sftp));
            free(remote_child);
            free(local_child);
            rc = -1;
            break;
        }
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            rc = collect_leftovers(r, remote_child, local_child, items,
                                   count, cap, err, errlen);
        }
        else if(is_rsync_temp_name(name)) {
            if(*count == *cap) {
                size_t ncap = *cap ? *cap * 2 : 8;
                struct leftover *ni = realloc(*items, ncap * sizeof(*ni));
                if(!ni) {
                    set_err(err, errlen, "out of memory");
                    rc = -1;
                }
                else {
                    *items = ni;
                    *cap = ncap;
                }
            }
            if(rc == 0) {
                (*items)[*count].remote = strdup(remote_child);
                (*items)[*count].local_dir = strdup(local_dir);
                (*items)[*count].name = strdup(name);
                if(!(*items)[*count].remote ||
                   !(*items)[*count].local_dir ||
                   !(*items)[*count].name) {
                    set_err(err, errlen, "out of memory");
                    rc = -1;
                }
                else
                    (*count)++;
            }
        }
        free(remote_child);
        free(local_child);
        if(rc != 0)
            break;
    }
    libssh2_sftp_closedir(dh);
    return rc;
}

static int local_source_exists(const char *local_dir, const char *name)
{
    char *path = snapshot_path_join(local_dir, name);
    if(!path)
        return 0;
    struct stat st;
    int ok = lstat(path, &st) == 0 && !S_ISDIR(st.st_mode);
    free(path);
    return ok;
}

int promote_rsync_temp_files(struct remote *r, const char *temp_bag_path,
                             const char *local_source,
                             char *err, size_t errlen)
{
    char *data_dir = snapshot_path_join(temp_bag_path, "data");
    if(!data_dir) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    struct leftover *items = NULL;
    size_t count = 0, cap = 0;
    int rc = collect_leftovers(r, data_dir, local_source, &items,
                               &count, &cap, err, errlen);
    free(data_dir);
    if(rc != 0) {
        for(size_t i = 0; i < count; i++) {
            free(items[i].remote);
            free(items[i].local_dir);
            free(items[i].name);
        }
        free(items);
        return -1;
    }
    for(size_t i = 0; i < count; i++) {
        const char *tmp_name = items[i].name;
        size_t len = strlen(tmp_name);
        char *cand1 = strndup(tmp_name, len - 7);
        if(!cand1)
            continue;
        const char *cands[2] = {cand1, cand1 + 1};
        const char *chosen = NULL;
        for(int k = 0; k < 2; k++) {
            if(cands[k][0] == '\0')
                continue;
            if(local_source_exists(items[i].local_dir, cands[k])) {
                chosen = cands[k];
                break;
            }
        }
        if(chosen) {
            char *target = NULL;
            char *slash = strrchr(items[i].remote, '/');
            if(slash) {
                size_t dlen = (size_t)(slash - items[i].remote);
                size_t tlen = dlen + 1 + strlen(chosen) + 1;
                target = malloc(tlen);
                if(target) {
                    snprintf(target, tlen, "%.*s/%s", (int)dlen,
                             items[i].remote, chosen);
                    libssh2_sftp_rename(r->sftp, items[i].remote, target);
                    free(target);
                }
            }
        }
        free(cand1);
    }
    for(size_t i = 0; i < count; i++) {
        free(items[i].remote);
        free(items[i].local_dir);
        free(items[i].name);
    }
    free(items);
    return 0;
}
