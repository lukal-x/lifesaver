#define _POSIX_C_SOURCE 200809L

/* Per-destination lockfile.
 * from the reference: ../lifesaver-references/rsnapshot/rsnapshot-program.pl
 *   - add_lockfile() lines 2425-2510: if lockfile exists and contains a
 *     numeric PID that kill(0, pid) finds alive, fail; otherwise remove stale
 *     lockfile and create it with O_WRONLY|O_EXCL|O_CREAT writing own PID
 *   - remove_lockfile() lines 2514-2548: remove lockfile on exit
 * my inference: lock file lives at <destination>/.lifesaver.lock and uses
 * SFTP exclusive-create/unlink instead of local sysopen/unlink. */

#include "lock.h"
#include "snapshot.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static int read_lock_pid(struct remote *r, const char *path, long *pid_out,
                         int *valid_pid, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, path, LIBSSH2_FXF_READ, 0);
    if(!h) {
        set_err(err, errlen,
                "lockfile %s exists and can't be read: SFTP error %lu",
                path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    char buf[64];
    ssize_t n = libssh2_sftp_read(h, buf, sizeof(buf) - 1);
    libssh2_sftp_close(h);
    if(n < 0) {
        set_err(err, errlen, "cannot read lockfile %s: SFTP error %ld",
                path, (long)n);
        return -1;
    }
    buf[n] = '\0';
    char *s = buf;
    while(*s && isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while(end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
    *valid_pid = 0;
    if(*s) {
        int digits = 1;
        for(const char *p = s; *p; p++) {
            if(!isdigit((unsigned char)*p)) {
                digits = 0;
                break;
            }
        }
        if(digits) {
            errno = 0;
            char *stop = NULL;
            long pid = strtol(s, &stop, 10);
            if(errno == 0 && stop && *stop == '\0' && pid > 0) {
                *pid_out = pid;
                *valid_pid = 1;
            }
        }
    }
    return 0;
}

int lock_acquire(struct remote *r, const char *base_path,
                 struct dest_lock *lock, char *err, size_t errlen)
{
    memset(lock, 0, sizeof(*lock));
    char *path = snapshot_path_join(base_path, ".lifesaver.lock");
    if(!path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }

    for(int attempt = 0; attempt < 3; attempt++) {
        LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
            r->sftp, path,
            LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_EXCL,
            LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR);
        if(h) {
            char pidbuf[32];
            int len = snprintf(pidbuf, sizeof(pidbuf), "%ld",
                               (long)getpid());
            size_t off = 0;
            int wrc = 0;
            while(off < (size_t)len) {
                ssize_t n = libssh2_sftp_write(h, pidbuf + off,
                                               (size_t)len - off);
                if(n <= 0) {
                    wrc = -1;
                    break;
                }
                off += (size_t)n;
            }
            int close_rc = libssh2_sftp_close(h);
            if(wrc != 0 || close_rc != 0) {
                libssh2_sftp_unlink_ex(r->sftp, path,
                                       (unsigned int)strlen(path));
                set_err(err, errlen, "could not write lockfile %s", path);
                free(path);
                return -1;
            }
            lock->path = path;
            return 0;
        }

        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_lstat(r->sftp, path, &attrs) != 0) {
            set_err(err, errlen,
                    "could not create lockfile %s: SFTP error %lu",
                    path, libssh2_sftp_last_error(r->sftp));
            free(path);
            return -1;
        }

        long pid = 0;
        int valid_pid = 0;
        if(read_lock_pid(r, path, &pid, &valid_pid, err, errlen) != 0) {
            free(path);
            return -1;
        }
        if(valid_pid) {
            errno = 0;
            int alive = (kill((pid_t)pid, 0) == 0 || errno == EPERM);
            if(alive) {
                set_err(err, errlen,
                        "lockfile %s exists and so does its process "
                        "(pid %ld), can not continue", path, pid);
                free(path);
                return -1;
            }
        }
        /* Stale lockfile (dead PID or non-numeric/empty content). */
        fprintf(stderr, "lifesaver: removing stale lockfile %s\n", path);
        if(libssh2_sftp_unlink_ex(r->sftp, path,
                                  (unsigned int)strlen(path)) != 0) {
            set_err(err, errlen,
                    "could not remove stale lockfile %s: SFTP error %lu",
                    path, libssh2_sftp_last_error(r->sftp));
            free(path);
            return -1;
        }
    }

    set_err(err, errlen,
            "could not create lockfile %s: too many stale-lock retries", path);
    free(path);
    return -1;
}

void lock_release(struct remote *r, struct dest_lock *lock)
{
    if(!lock || !lock->path)
        return;
    if(libssh2_sftp_unlink_ex(r->sftp, lock->path,
                              (unsigned int)strlen(lock->path)) != 0) {
        fprintf(stderr,
                "lifesaver: warning: could not remove lockfile %s: "
                "SFTP error %lu\n", lock->path,
                libssh2_sftp_last_error(r->sftp));
    }
    free(lock->path);
    lock->path = NULL;
}
