#define _POSIX_C_SOURCE 200809L

#include "transfer.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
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

static int ensure_remote_dir(LIBSSH2_SFTP *sftp, const char *path,
                             char *err, size_t errlen)
{
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    if(libssh2_sftp_stat(sftp, path, &attrs) == 0) {
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            set_err(err, errlen, "not a directory: %s", path);
            return -1;
        }
        return 0;
    }
    if(libssh2_sftp_mkdir(sftp, path,
                          LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP |
                          LIBSSH2_SFTP_S_IXGRP | LIBSSH2_SFTP_S_IROTH |
                          LIBSSH2_SFTP_S_IXOTH) == 0)
        return 0;
    if(libssh2_sftp_stat(sftp, path, &attrs) == 0)
        return 0;
    return sftp_error(sftp, "cannot create directory", path, err, errlen);
}

static char *shell_quote(const char *s)
{
    size_t len = 2;
    for(const char *p = s; *p; p++)
        len += (*p == '\'') ? 4 : 1;
    char *out = malloc(len + 1);
    if(!out)
        return NULL;
    char *w = out;
    *w++ = '\'';
    for(const char *p = s; *p; p++) {
        if(*p == '\'') {
            memcpy(w, "'\\''", 4);
            w += 4;
        }
        else
            *w++ = *p;
    }
    *w++ = '\'';
    *w = '\0';
    return out;
}

/* libssh2 has no SFTP hardlink API, so use a short exec channel running ln. */
static int remote_hardlink(LIBSSH2_SESSION *session, const char *target,
                           const char *linkpath, char *err, size_t errlen)
{
    char *qt = shell_quote(target);
    char *ql = shell_quote(linkpath);
    if(!qt || !ql) {
        free(qt);
        free(ql);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t clen = 6 + strlen(qt) + 1 + strlen(ql) + 1;
    char *cmd = malloc(clen);
    if(!cmd) {
        free(qt);
        free(ql);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(cmd, clen, "ln -- %s %s", qt, ql);
    free(qt);
    free(ql);

    LIBSSH2_CHANNEL *ch = libssh2_channel_open_session(session);
    if(!ch) {
        set_err(err, errlen, "cannot open SSH channel for hardlink");
        free(cmd);
        return -1;
    }
    libssh2_channel_handle_extended_data2(
        ch, LIBSSH2_CHANNEL_EXTENDED_DATA_IGNORE);

    int rc = libssh2_channel_exec(ch, cmd);
    if(rc) {
        set_err(err, errlen, "cannot run remote hardlink command (%d)", rc);
        libssh2_channel_free(ch);
        free(cmd);
        return -1;
    }

    char buf[256];
    ssize_t n;
    while((n = libssh2_channel_read(ch, buf, sizeof(buf))) > 0)
        ;
    int read_err = (n < 0 && n != LIBSSH2_ERROR_EAGAIN);

    libssh2_channel_close(ch);
    int exitcode = libssh2_channel_get_exit_status(ch);
    libssh2_channel_free(ch);
    free(cmd);

    if(read_err || exitcode != 0) {
        set_err(err, errlen, "remote hardlink %s -> %s failed (exit %d)",
                target, linkpath, exitcode);
        return -1;
    }
    return 0;
}

static int set_remote_file_attrs(LIBSSH2_SFTP *sftp, const char *path,
                                const struct stat *st,
                                char *err, size_t errlen)
{
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.flags = LIBSSH2_SFTP_ATTR_ACMODTIME |
                  LIBSSH2_SFTP_ATTR_PERMISSIONS;
    attrs.atime = (unsigned long)st->st_atime;
    attrs.mtime = (unsigned long)st->st_mtime;
    attrs.permissions = (unsigned long)(st->st_mode & 0777);
    if(libssh2_sftp_setstat(sftp, path, &attrs) != 0)
        return sftp_error(sftp, "cannot set attributes on", path,
                          err, errlen);
    return 0;
}

static int upload_file(LIBSSH2_SFTP *sftp, const char *local_path,
                       const char *remote_path, const struct stat *st,
                       char *err, size_t errlen)
{
    FILE *fp = fopen(local_path, "rb");
    if(!fp) {
        set_err(err, errlen, "cannot open %s: %s", local_path, strerror(errno));
        return -1;
    }

    LIBSSH2_SFTP_HANDLE *handle = libssh2_sftp_open(
        sftp, remote_path,
        LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR |
        LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if(!handle) {
        fclose(fp);
        return sftp_error(sftp, "cannot create", remote_path, err, errlen);
    }

    char buf[32768];
    int rc = 0;
    size_t nread;
    while((nread = fread(buf, 1, sizeof(buf), fp)) > 0) {
        size_t off = 0;
        while(off < nread) {
            ssize_t n = libssh2_sftp_write(handle, buf + off, nread - off);
            if(n < 0) {
                set_err(err, errlen, "cannot write %s: SFTP error %ld",
                        remote_path, (long)n);
                rc = -1;
                break;
            }
            if(n == 0) {
                set_err(err, errlen, "cannot write %s: short write",
                        remote_path);
                rc = -1;
                break;
            }
            off += (size_t)n;
        }
        if(rc != 0)
            break;
    }
    if(rc == 0 && ferror(fp)) {
        set_err(err, errlen, "cannot read %s: %s", local_path, strerror(errno));
        rc = -1;
    }
    fclose(fp);

    int close_rc = libssh2_sftp_close(handle);
    if(rc == 0 && close_rc)
        return sftp_error(sftp, "cannot close", remote_path, err, errlen);
    if(rc != 0)
        return rc;

    return set_remote_file_attrs(sftp, remote_path, st, err, errlen);
}

struct walk_ctx {
    struct remote *r;
    char *dest_data;
    char *prev_data;
    struct transfer_stats *stats;
    char *err;
    size_t errlen;
};

static int unchanged_since_prev(struct walk_ctx *ctx, const char *prev_path,
                                const struct stat *st)
{
    if(!prev_path)
        return 0;
    LIBSSH2_SFTP_ATTRIBUTES pa;
    memset(&pa, 0, sizeof(pa));
    if(libssh2_sftp_stat(ctx->r->sftp, prev_path, &pa) != 0)
        return 0;
    if((pa.flags & (LIBSSH2_SFTP_ATTR_SIZE |
                    LIBSSH2_SFTP_ATTR_ACMODTIME)) !=
       (LIBSSH2_SFTP_ATTR_SIZE | LIBSSH2_SFTP_ATTR_ACMODTIME))
        return 0;
    return (libssh2_uint64_t)st->st_size == pa.filesize &&
           (unsigned long)st->st_mtime == pa.mtime;
}

static int walk_dir(struct walk_ctx *ctx, const char *local_dir,
                    const char *rel_prefix)
{
    DIR *dir = opendir(local_dir);
    if(!dir) {
        set_err(ctx->err, ctx->errlen, "cannot open directory %s: %s",
                local_dir, strerror(errno));
        return -1;
    }

    struct dirent *de;
    int rc = 0;
    while(rc == 0 && (de = readdir(dir)) != NULL) {
        if(strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;

        char *local_path = path_join(local_dir, de->d_name);
        char *rel = (rel_prefix && *rel_prefix)
                      ? path_join(rel_prefix, de->d_name)
                      : strdup(de->d_name);
        if(!local_path || !rel) {
            free(local_path);
            free(rel);
            set_err(ctx->err, ctx->errlen, "out of memory");
            rc = -1;
            break;
        }

        struct stat st;
        if(lstat(local_path, &st) != 0) {
            set_err(ctx->err, ctx->errlen, "cannot stat %s: %s",
                    local_path, strerror(errno));
            free(local_path);
            free(rel);
            rc = -1;
            break;
        }

        if(S_ISDIR(st.st_mode)) {
            char *dest_dir = path_join(ctx->dest_data, rel);
            if(!dest_dir) {
                set_err(ctx->err, ctx->errlen, "out of memory");
                free(local_path);
                free(rel);
                rc = -1;
                break;
            }
            if(ensure_remote_dir(ctx->r->sftp, dest_dir,
                                 ctx->err, ctx->errlen) != 0)
                rc = -1;
            if(rc == 0)
                rc = walk_dir(ctx, local_path, rel);
            if(rc == 0)
                rc = set_remote_file_attrs(ctx->r->sftp, dest_dir, &st,
                                           ctx->err, ctx->errlen);
            free(dest_dir);
        }
        else if(S_ISREG(st.st_mode)) {
            char *dest_path = path_join(ctx->dest_data, rel);
            char *prev_path = ctx->prev_data
                                ? path_join(ctx->prev_data, rel)
                                : NULL;
            if(!dest_path || (ctx->prev_data && !prev_path)) {
                set_err(ctx->err, ctx->errlen, "out of memory");
                rc = -1;
            }
            else if(unchanged_since_prev(ctx, prev_path, &st)) {
                if(remote_hardlink(ctx->r->session, prev_path, dest_path,
                                   ctx->err, ctx->errlen) != 0)
                    rc = -1;
                else {
                    ctx->stats->files++;
                    ctx->stats->hardlinked++;
                }
            }
            else {
                if(upload_file(ctx->r->sftp, local_path, dest_path, &st,
                               ctx->err, ctx->errlen) != 0)
                    rc = -1;
                else {
                    ctx->stats->files++;
                    ctx->stats->transferred++;
                    ctx->stats->bytes += (unsigned long long)st.st_size;
                }
            }
            free(dest_path);
            free(prev_path);
        }
        else {
            set_err(ctx->err, ctx->errlen,
                    "unsupported file type in source: %s", local_path);
            rc = -1;
        }

        free(local_path);
        free(rel);
    }

    closedir(dir);
    return rc;
}

int transfer_tree(struct remote *r, const char *local_root,
                  const char *bag_path, const char *prev_bag_path,
                  struct transfer_stats *stats, char *err, size_t errlen)
{
    struct transfer_stats local_stats;
    if(!stats)
        stats = &local_stats;
    memset(stats, 0, sizeof(*stats));

    struct stat root_st;
    if(lstat(local_root, &root_st) != 0) {
        set_err(err, errlen, "cannot stat %s: %s", local_root, strerror(errno));
        return -1;
    }
    if(!S_ISDIR(root_st.st_mode)) {
        set_err(err, errlen, "source is not a directory: %s", local_root);
        return -1;
    }

    char *dest_data = path_join(bag_path, "data");
    char *prev_data = NULL;
    if(prev_bag_path)
        prev_data = path_join(prev_bag_path, "data");
    if(!dest_data || (prev_bag_path && !prev_data)) {
        free(dest_data);
        free(prev_data);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    int rc = ensure_remote_dir(r->sftp, dest_data, err, errlen);
    struct walk_ctx ctx = {
        .r = r,
        .dest_data = dest_data,
        .prev_data = prev_data,
        .stats = stats,
        .err = err,
        .errlen = errlen,
    };
    if(rc == 0)
        rc = walk_dir(&ctx, local_root, "");

    free(dest_data);
    free(prev_data);
    return rc;
}
