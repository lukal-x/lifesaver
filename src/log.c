#define _POSIX_C_SOURCE 200809L

/* Run logs with timestamps and outcome.
 * from the reference: ../lifesaver-references/rsync-time-backup/README.md and
 * rsync_tmbackup.sh: --log-dir (default $HOME/.<appname>, timestamped
 * YYYY-MM-DD-HHMMSS.log) and --log-to-destination (<dest>/.<appname>),
 * kept for scheduled runs.
 * my inference: structured timestamped start/finish lines plus per-job
 * default log file ($HOME/.lifesaver/<job>.log) appended across runs. */

#include "log.h"
#include "snapshot.h"

#include <errno.h>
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

static char *xstrdup(const char *s)
{
    size_t len = strlen(s);
    char *out = malloc(len + 1);
    if(out)
        memcpy(out, s, len + 1);
    return out;
}

static char *path_join(const char *a, const char *b)
{
    return snapshot_path_join(a, b);
}

static void timestamp_iso(char *buf, size_t len)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void timestamp_file(char *buf, size_t len)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%d-%H%M%S", &tm);
}

static int log_append(struct runlog *l, const char *fmt, ...)
{
    if(!l->enabled)
        return 0;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if(need < 0) {
        va_end(ap2);
        return -1;
    }
    if(l->len + (size_t)need + 1 > l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 512;
        while(ncap < l->len + (size_t)need + 1)
            ncap *= 2;
        char *nb = realloc(l->buf, ncap);
        if(!nb) {
            va_end(ap2);
            return -1;
        }
        l->buf = nb;
        l->cap = ncap;
    }
    vsnprintf(l->buf + l->len, l->cap - l->len, fmt, ap2);
    va_end(ap2);
    l->len += (size_t)need;
    return 0;
}

static int mkdir_p_local(const char *path)
{
    char *copy = xstrdup(path);
    if(!copy)
        return -1;
    size_t len = strlen(copy);
    while(len > 1 && copy[len - 1] == '/')
        copy[--len] = '\0';
    for(char *p = copy + 1; *p; p++) {
        if(*p == '/') {
            *p = '\0';
            if(mkdir(copy, 0755) != 0 && errno != EEXIST) {
                free(copy);
                return -1;
            }
            *p = '/';
        }
    }
    if(mkdir(copy, 0755) != 0 && errno != EEXIST) {
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

int runlog_start(struct runlog *l, const char *log_dir, int log_to_dest,
                 const char *job, const char *source,
                 const char *destination_spec, const char *remote_base_path,
                 const char *mode, char *err, size_t errlen)
{
    memset(l, 0, sizeof(*l));
    if(!log_dir && !log_to_dest && !job)
        return 0; /* logging disabled */

    char tsfile[32];
    timestamp_file(tsfile, sizeof(tsfile));
    l->remote = log_to_dest ? 1 : 0;
    if(log_to_dest) {
        if(!remote_base_path || !*remote_base_path) {
            /* destination not parsed; cannot log remotely */
            return 0;
        }
        l->dir = path_join(remote_base_path, ".lifesaver");
        if(!l->dir) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
        char fname[256];
        if(job && *job)
            snprintf(fname, sizeof(fname), "%s-%s.log", job, tsfile);
        else
            snprintf(fname, sizeof(fname), "%s.log", tsfile);
        l->path = path_join(l->dir, fname);
    }
    else if(log_dir) {
        l->dir = xstrdup(log_dir);
        char fname[256];
        if(job && *job)
            snprintf(fname, sizeof(fname), "%s-%s.log", job, tsfile);
        else
            snprintf(fname, sizeof(fname), "%s.log", tsfile);
        l->path = l->dir ? path_join(l->dir, fname) : NULL;
    }
    else {
        /* file per job under $HOME/.lifesaver/<job>.log */
        const char *home = getenv("HOME");
        if(!home || !*home)
            home = ".";
        l->dir = path_join(home, ".lifesaver");
        char fname[256];
        snprintf(fname, sizeof(fname), "%s.log", job);
        l->path = l->dir ? path_join(l->dir, fname) : NULL;
        l->append = 1;
    }
    if(!l->dir || !l->path) {
        free(l->dir);
        free(l->path);
        memset(l, 0, sizeof(*l));
        set_err(err, errlen, "out of memory");
        return -1;
    }
    l->enabled = 1;
    char ts[32];
    timestamp_iso(ts, sizeof(ts));
    if(log_append(l, "%s backup start job=%s source=%s destination=%s mode=%s\n",
                  ts, (job && *job) ? job : "-", source ? source : "",
                  destination_spec ? destination_spec : "",
                  mode ? mode : "plain") != 0) {
        free(l->dir);
        free(l->path);
        free(l->buf);
        memset(l, 0, sizeof(*l));
        set_err(err, errlen, "out of memory");
        return -1;
    }
    return 0;
}

static void flush_local(struct runlog *l, char *err, size_t errlen)
{
    if(mkdir_p_local(l->dir) != 0) {
        set_err(err, errlen, "cannot create log dir %s: %s",
                l->dir, strerror(errno));
        return;
    }
    FILE *fp = fopen(l->path, l->append ? "a" : "w");
    if(!fp) {
        set_err(err, errlen, "cannot write log %s: %s",
                l->path, strerror(errno));
        return;
    }
    fwrite(l->buf, 1, l->len, fp);
    fclose(fp);
}

static void flush_remote(struct runlog *l, struct remote *r,
                         char *err, size_t errlen)
{
    if(!r) {
        set_err(err, errlen, "cannot write remote log without connection");
        return;
    }
    if(libssh2_sftp_mkdir(r->sftp, l->dir,
                          LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP |
                          LIBSSH2_SFTP_S_IXGRP | LIBSSH2_SFTP_S_IROTH |
                          LIBSSH2_SFTP_S_IXOTH) != 0) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, l->dir, &attrs) != 0) {
            set_err(err, errlen, "cannot create remote log dir %s: SFTP error %lu",
                    l->dir, libssh2_sftp_last_error(r->sftp));
            return;
        }
    }
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, l->path,
        LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR |
        LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if(!h) {
        set_err(err, errlen, "cannot create remote log %s: SFTP error %lu",
                l->path, libssh2_sftp_last_error(r->sftp));
        return;
    }
    size_t off = 0;
    while(off < l->len) {
        ssize_t n = libssh2_sftp_write(h, l->buf + off, l->len - off);
        if(n <= 0)
            break;
        off += (size_t)n;
    }
    libssh2_sftp_close(h);
    if(off != l->len)
        set_err(err, errlen, "short write to remote log %s", l->path);
}

void runlog_finish(struct runlog *l, int ok, struct remote *r,
                   const char *detail, const char *error_msg)
{
    if(!l || !l->enabled)
        return;
    char ts[32];
    timestamp_iso(ts, sizeof(ts));
    if(ok) {
        log_append(l, "%s backup finish status=ok outcome=success %s\n",
                   ts, detail ? detail : "");
    }
    else {
        char clean[400];
        size_t j = 0;
        const char *msg = (error_msg && *error_msg) ? error_msg : "failed";
        for(size_t i = 0; msg[i] && j + 1 < sizeof(clean); i++)
            clean[j++] = (msg[i] == '\n' || msg[i] == '\r') ? ' ' : msg[i];
        clean[j] = '\0';
        log_append(l, "%s backup finish status=error outcome=failure %s error=%s\n",
                   ts, detail ? detail : "", clean);
    }
    char lerr[256] = "";
    if(l->remote)
        flush_remote(l, r, lerr, sizeof(lerr));
    else
        flush_local(l, lerr, sizeof(lerr));
    if(lerr[0])
        fprintf(stderr, "lifesaver: warning: %s\n", lerr);
    free(l->dir);
    free(l->path);
    free(l->buf);
    memset(l, 0, sizeof(*l));
}
