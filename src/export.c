#define _POSIX_C_SOURCE 200809L

/* Export snapshot payload as tar.
 * from the reference: ../lifesaver-references/borg/docs/usage/export-tar.rst.inc
 *   - 'borg export-tar [options] NAME FILE [PATH...]' with '-' for stdout
 *   - extension-based compression auto-detection (.tar.gz/.tgz, .tar.bz2,
 *     .tar.xz, .tar.zstd/.tar.zst/.tzst, .tar.lz4)
 *   - optional PATH selection exports only those members
 * my inference: reuse restore (SFTP/decrypt/extract) into a local temp tree
 * and invoke GNU tar to write the output file/stdout. */

#include "export.h"
#include "restore.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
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

static int rm_rf(const char *path)
{
    struct stat st;
    if(lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if(S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if(!d)
            return -1;
        struct dirent *de;
        int rc = 0;
        while((de = readdir(d)) != NULL) {
            if(strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char *child = path_join(path, de->d_name);
            if(!child || rm_rf(child) != 0)
                rc = -1;
            free(child);
            if(rc != 0)
                break;
        }
        closedir(d);
        if(rc == 0 && rmdir(path) != 0)
            rc = -1;
        return rc;
    }
    return unlink(path);
}

static int ends_with(const char *s, const char *suffix)
{
    size_t sl = strlen(s), xl = strlen(suffix);
    return sl >= xl && strcasecmp(s + sl - xl, suffix) == 0;
}

static const char *compression_flag(const char *out_path)
{
    if(!out_path || strcmp(out_path, "-") == 0)
        return NULL;
    if(ends_with(out_path, ".tar.gz") || ends_with(out_path, ".tgz"))
        return "-z";
    if(ends_with(out_path, ".tar.bz2") || ends_with(out_path, ".tbz") ||
       ends_with(out_path, ".tbz2"))
        return "-j";
    if(ends_with(out_path, ".tar.xz") || ends_with(out_path, ".txz"))
        return "-J";
    if(ends_with(out_path, ".tar.zstd") || ends_with(out_path, ".tar.zst") ||
       ends_with(out_path, ".tzst"))
        return "--zstd";
    if(ends_with(out_path, ".tar.lz4"))
        return "--lz4";
    return NULL;
}

static int run_tar(char *const argv[], char *err, size_t errlen)
{
    int errpipe[2];
    if(pipe(errpipe) != 0) {
        set_err(err, errlen, "cannot create pipe: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if(pid < 0) {
        close(errpipe[0]);
        close(errpipe[1]);
        set_err(err, errlen, "cannot fork tar: %s", strerror(errno));
        return -1;
    }
    if(pid == 0) {
        close(errpipe[0]);
        if(dup2(errpipe[1], STDERR_FILENO) < 0)
            _exit(127);
        if(errpipe[1] > STDERR_FILENO)
            close(errpipe[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(errpipe[1]);
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        close(errpipe[0]);
        waitpid(pid, NULL, 0);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    for(;;) {
        if(len + 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if(!nb) {
                free(buf);
                close(errpipe[0]);
                waitpid(pid, NULL, 0);
                set_err(err, errlen, "out of memory");
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(errpipe[0], buf + len, cap - len - 1);
        if(n < 0) {
            if(errno == EINTR)
                continue;
            break;
        }
        if(n == 0)
            break;
        len += (size_t)n;
    }
    close(errpipe[0]);
    buf[len] = '\0';
    int status = 0;
    while(waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    int code = WIFEXITED(status) ? WEXITSTATUS(status)
             : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
    if(code != 0) {
        char *tail = buf;
        if(len > 300)
            tail = buf + len - 300;
        for(char *p = tail; *p; p++)
            if(*p == '\n' || *p == '\r')
                *p = ' ';
        size_t l = strlen(tail);
        while(l > 0 && isspace((unsigned char)tail[l - 1]))
            tail[--l] = '\0';
        set_err(err, errlen, "tar failed: %s", tail);
        free(buf);
        return -1;
    }
    free(buf);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

int export_tar(struct remote *r, const char *base_path,
               const char *snapshot_name, const char *out_path,
               char *const *members, size_t member_count,
               char *err, size_t errlen)
{
    const char *tmpbase = getenv("TMPDIR");
    if(!tmpbase || !*tmpbase)
        tmpbase = "/tmp";
    size_t tlen = strlen(tmpbase) + strlen("/lifesaver-export-XXXXXX") + 1;
    char *tmpdir = malloc(tlen);
    if(!tmpdir) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(tmpdir, tlen, "%s/lifesaver-export-XXXXXX", tmpbase);
    if(!mkdtemp(tmpdir)) {
        set_err(err, errlen, "cannot create temporary directory: %s",
                strerror(errno));
        free(tmpdir);
        return -1;
    }

    int rc = 0;
    if(member_count == 0) {
        rc = restore_snapshot(r, base_path, snapshot_name, tmpdir,
                              err, errlen);
    }
    else {
        for(size_t i = 0; i < member_count && rc == 0; i++)
            rc = restore_snapshot_path(r, base_path, snapshot_name,
                                       members[i], tmpdir, err, errlen);
    }
    if(rc != 0)
        goto out;

    char **names = NULL;
    size_t name_count = 0, name_cap = 0;
    DIR *d = opendir(tmpdir);
    if(!d) {
        set_err(err, errlen, "cannot read temporary export dir: %s",
                strerror(errno));
        rc = -1;
        goto out;
    }
    struct dirent *de;
    while((de = readdir(d)) != NULL) {
        if(strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if(name_count == name_cap) {
            size_t ncap = name_cap ? name_cap * 2 : 16;
            char **nn = realloc(names, ncap * sizeof(*nn));
            if(!nn) {
                set_err(err, errlen, "out of memory");
                rc = -1;
                break;
            }
            names = nn;
            name_cap = ncap;
        }
        names[name_count] = strdup(de->d_name);
        if(!names[name_count]) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        name_count++;
    }
    closedir(d);
    if(rc != 0) {
        for(size_t i = 0; i < name_count; i++)
            free(names[i]);
        free(names);
        goto out;
    }
    qsort(names, name_count, sizeof(*names), cmp_str);

    const char *comp = compression_flag(out_path);
    size_t argv_cap = 16 + name_count + 4;
    char **argv = calloc(argv_cap, sizeof(*argv));
    if(!argv) {
        set_err(err, errlen, "out of memory");
        for(size_t i = 0; i < name_count; i++)
            free(names[i]);
        free(names);
        rc = -1;
        goto out;
    }
    int ac = 0;
    argv[ac++] = "tar";
    if(comp)
        argv[ac++] = (char *)comp;
    argv[ac++] = "-C";
    argv[ac++] = tmpdir;
    argv[ac++] = "-cf";
    argv[ac++] = (char *)out_path;
    if(name_count == 0) {
        argv[ac++] = "-T";
        argv[ac++] = "/dev/null";
    }
    else {
        argv[ac++] = "--";
        for(size_t i = 0; i < name_count; i++)
            argv[ac++] = names[i];
    }
    argv[ac] = NULL;
    rc = run_tar(argv, err, errlen);
    if(rc != 0 && out_path && strcmp(out_path, "-") != 0)
        unlink(out_path);
    free(argv);
    for(size_t i = 0; i < name_count; i++)
        free(names[i]);
    free(names);

out:
    rm_rf(tmpdir);
    free(tmpdir);
    return rc;
}
