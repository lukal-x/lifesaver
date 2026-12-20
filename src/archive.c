#define _POSIX_C_SOURCE 200809L

/* Archive bags: data/ holds one tar.zst (optionally gpg-encrypted) of the
 * source tree.
 * from the reference: ../lifesaver-references/duplicity/README.md (tar-format
 * zstd volumes, GPG/native encryption), src/dup_tarfile.py (tar wrapper),
 * src/gpg.py (GPGWriteFile/--encrypt/--symmetric, .gpg suffix), and
 * src/file_naming.py (.zst.gpg suffix).
 * my inference: local tar/gpg subprocesses plus SFTP upload/download. */

#include "archive.h"
#include "snapshot.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    return snapshot_path_join(a, b);
}

static int run_capture_input(char *const argv[], const char *input,
                             size_t input_len, char **out, int *exit_status,
                             char *err, size_t errlen)
{
    int outpipe[2];
    int inpipe[2] = {-1, -1};
    if(pipe(outpipe) != 0) {
        set_err(err, errlen, "cannot create pipe: %s", strerror(errno));
        return -1;
    }
    if(input && pipe(inpipe) != 0) {
        close(outpipe[0]);
        close(outpipe[1]);
        set_err(err, errlen, "cannot create pipe: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if(pid < 0) {
        if(input) {
            close(inpipe[0]);
            close(inpipe[1]);
        }
        close(outpipe[0]);
        close(outpipe[1]);
        set_err(err, errlen, "cannot fork: %s", strerror(errno));
        return -1;
    }
    if(pid == 0) {
        close(outpipe[0]);
        if(input) {
            close(inpipe[1]);
            if(dup2(inpipe[0], STDIN_FILENO) < 0)
                _exit(127);
            if(inpipe[0] > STDERR_FILENO)
                close(inpipe[0]);
        }
        if(dup2(outpipe[1], STDOUT_FILENO) < 0 ||
           dup2(outpipe[1], STDERR_FILENO) < 0)
            _exit(127);
        if(outpipe[1] > STDERR_FILENO)
            close(outpipe[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(outpipe[1]);
    if(input) {
        close(inpipe[0]);
        size_t off = 0;
        while(off < input_len) {
            ssize_t n = write(inpipe[1], input + off, input_len - off);
            if(n < 0) {
                if(errno == EINTR)
                    continue;
                break;
            }
            off += (size_t)n;
        }
        close(inpipe[1]);
    }

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        close(outpipe[0]);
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
                close(outpipe[0]);
                waitpid(pid, NULL, 0);
                set_err(err, errlen, "out of memory");
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(outpipe[0], buf + len, cap - len - 1);
        if(n < 0) {
            if(errno == EINTR)
                continue;
            set_err(err, errlen, "cannot read command output: %s",
                    strerror(errno));
            free(buf);
            close(outpipe[0]);
            waitpid(pid, NULL, 0);
            return -1;
        }
        if(n == 0)
            break;
        len += (size_t)n;
    }
    close(outpipe[0]);
    buf[len] = '\0';
    int status = 0;
    while(waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if(WIFEXITED(status))
        *exit_status = WEXITSTATUS(status);
    else if(WIFSIGNALED(status))
        *exit_status = 128 + WTERMSIG(status);
    else
        *exit_status = 1;
    *out = buf;
    return 0;
}

static int run_capture(char *const argv[], char **out, int *exit_status,
                       char *err, size_t errlen)
{
    return run_capture_input(argv, NULL, 0, out, exit_status, err, errlen);
}

static void tail_error(char *err, size_t errlen, const char *what,
                       const char *out)
{
    size_t len = out ? strlen(out) : 0;
    const char *tail = out ? out : "";
    if(len > 300)
        tail = out + len - 300;
    char clean[400];
    size_t j = 0;
    for(size_t i = 0; tail[i] && j + 1 < sizeof(clean); i++) {
        char c = tail[i];
        clean[j++] = (c == '\n' || c == '\r') ? ' ' : c;
    }
    clean[j] = '\0';
    while(j > 0 && isspace((unsigned char)clean[j - 1]))
        clean[--j] = '\0';
    set_err(err, errlen, "%s failed: %s", what, clean);
}

static int remote_read_text(struct remote *r, const char *remote_path,
                            char **out, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!h) {
        set_err(err, errlen, "cannot read %s: SFTP error %lu",
                remote_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        libssh2_sftp_close(h);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    for(;;) {
        if(len + 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if(!nb) {
                free(buf);
                libssh2_sftp_close(h);
                set_err(err, errlen, "out of memory");
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = libssh2_sftp_read(h, buf + len, cap - len - 1);
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            set_err(err, errlen, "cannot read %s: SFTP error %ld",
                    remote_path, (long)n);
            free(buf);
            libssh2_sftp_close(h);
            return -1;
        }
        if(n == 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    libssh2_sftp_close(h);
    *out = buf;
    return 0;
}

static int remote_download(struct remote *r, const char *remote_path,
                           const char *local_path, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!h) {
        set_err(err, errlen, "cannot open %s: SFTP error %lu",
                remote_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    FILE *fp = fopen(local_path, "wb");
    if(!fp) {
        libssh2_sftp_close(h);
        set_err(err, errlen, "cannot create %s: %s", local_path,
                strerror(errno));
        return -1;
    }
    char buf[32768];
    int rc = 0;
    for(;;) {
        ssize_t n = libssh2_sftp_read(h, buf, sizeof(buf));
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            set_err(err, errlen, "cannot read %s: SFTP error %ld",
                    remote_path, (long)n);
            rc = -1;
            break;
        }
        if(n == 0)
            break;
        if(fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            set_err(err, errlen, "cannot write %s: %s", local_path,
                    strerror(errno));
            rc = -1;
            break;
        }
    }
    if(fclose(fp) != 0 && rc == 0) {
        set_err(err, errlen, "cannot close %s: %s", local_path,
                strerror(errno));
        rc = -1;
    }
    int close_rc = libssh2_sftp_close(h);
    if(rc == 0 && close_rc) {
        set_err(err, errlen, "cannot close %s: SFTP error %lu",
                remote_path, libssh2_sftp_last_error(r->sftp));
        rc = -1;
    }
    if(rc != 0)
        unlink(local_path);
    return rc;
}

static int make_temp_file(char **path_out, char *err, size_t errlen)
{
    const char *tmpbase = getenv("TMPDIR");
    if(!tmpbase || !*tmpbase)
        tmpbase = "/tmp";
    size_t len = strlen(tmpbase) + strlen("/lifesaver-archive-XXXXXX") + 1;
    char *tmpl = malloc(len);
    if(!tmpl) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(tmpl, len, "%s/lifesaver-archive-XXXXXX", tmpbase);
    int fd = mkstemp(tmpl);
    if(fd < 0) {
        set_err(err, errlen, "cannot create temporary file: %s",
                strerror(errno));
        free(tmpl);
        return -1;
    }
    close(fd);
    *path_out = tmpl;
    return 0;
}

int archive_create(const char *local_root, const char *out_path,
                   const struct transfer_filters *filters,
                   unsigned long long *size_out, char *err, size_t errlen)
{
    char *argv[320];
    char *alloc_args[130];
    size_t nalloc = 0;
    int ac = 0;
    argv[ac++] = "tar";
    argv[ac++] = "-C";
    argv[ac++] = (char *)local_root;
    argv[ac++] = "--sparse";
    argv[ac++] = "--zstd";
    argv[ac++] = "-cf";
    argv[ac++] = (char *)out_path;
    if(filters) {
        for(size_t i = 0; i < filters->exclude_count; i++) {
            const char *pat = filters->exclude[i];
            size_t len = strlen("--exclude=") + strlen(pat) + 1;
            char *a = malloc(len);
            if(!a) {
                set_err(err, errlen, "out of memory");
                goto fail;
            }
            snprintf(a, len, "--exclude=%s", pat);
            alloc_args[nalloc++] = a;
            argv[ac++] = a;
        }
        for(size_t i = 0; i < filters->exclude_from_count; i++) {
            const char *f = filters->exclude_from[i];
            size_t len = strlen("--exclude-from=") + strlen(f) + 1;
            char *a = malloc(len);
            if(!a) {
                set_err(err, errlen, "out of memory");
                goto fail;
            }
            snprintf(a, len, "--exclude-from=%s", f);
            alloc_args[nalloc++] = a;
            argv[ac++] = a;
        }
    }
    argv[ac++] = "--";
    argv[ac++] = ".";
    argv[ac] = NULL;

    char *out = NULL;
    int status = 0;
    if(run_capture(argv, &out, &status, err, errlen) != 0)
        goto fail;
    if(status != 0) {
        tail_error(err, errlen, "tar create", out);
        free(out);
        goto fail;
    }
    free(out);
    for(size_t i = 0; i < nalloc; i++)
        free(alloc_args[i]);

    struct stat st;
    if(stat(out_path, &st) != 0) {
        set_err(err, errlen, "cannot stat archive %s: %s", out_path,
                strerror(errno));
        return -1;
    }
    if(size_out)
        *size_out = (unsigned long long)st.st_size;
    return 0;

fail:
    for(size_t i = 0; i < nalloc; i++)
        free(alloc_args[i]);
    return -1;
}

int archive_encrypt_file(const char *in_path, const char *out_path,
                         const char *const *recipients,
                         size_t recipient_count, int symmetric,
                         char *err, size_t errlen)
{
    char *argv[200];
    int ac = 0;
    argv[ac++] = "gpg";
    argv[ac++] = "--batch";
    argv[ac++] = "--yes";
    argv[ac++] = "--no-tty";
    argv[ac++] = "--compress-algo=none";
    argv[ac++] = "--force-mdc";
    const char *pass = getenv("PASSPHRASE");
    const char *input = NULL;
    char *pass_input = NULL;
    if(recipient_count > 0) {
        argv[ac++] = "--trust-model";
        argv[ac++] = "always";
        argv[ac++] = "--output";
        argv[ac++] = (char *)out_path;
        argv[ac++] = "--encrypt";
        for(size_t i = 0; i < recipient_count && ac < 190; i++) {
            argv[ac++] = "--recipient";
            argv[ac++] = (char *)recipients[i];
        }
    }
    else if(symmetric) {
        if(!pass) {
            set_err(err, errlen,
                    "PASSPHRASE environment variable required for "
                    "symmetric encryption");
            return -1;
        }
        argv[ac++] = "--pinentry-mode";
        argv[ac++] = "loopback";
        argv[ac++] = "--passphrase-fd";
        argv[ac++] = "0";
        argv[ac++] = "--output";
        argv[ac++] = (char *)out_path;
        argv[ac++] = "--symmetric";
        size_t plen = strlen(pass) + 1;
        pass_input = malloc(plen + 1);
        if(!pass_input) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
        snprintf(pass_input, plen + 1, "%s\n", pass);
        input = pass_input;
    }
    else {
        set_err(err, errlen, "encryption requested without recipients");
        return -1;
    }
    argv[ac++] = (char *)in_path;
    argv[ac] = NULL;

    char *out = NULL;
    int status = 0;
    int rc = run_capture_input(argv, input, input ? strlen(input) : 0,
                               &out, &status, err, errlen);
    free(pass_input);
    if(rc != 0)
        return -1;
    if(status != 0) {
        tail_error(err, errlen, "gpg encrypt", out);
        free(out);
        unlink(out_path);
        return -1;
    }
    free(out);
    return 0;
}

static int gpg_decrypt_file(const char *in_path, const char *out_path,
                            int symmetric, char *err, size_t errlen)
{
    char *argv[40];
    int ac = 0;
    argv[ac++] = "gpg";
    argv[ac++] = "--batch";
    argv[ac++] = "--yes";
    argv[ac++] = "--no-tty";
    argv[ac++] = "--quiet";
    const char *pass = getenv("PASSPHRASE");
    char *pass_input = NULL;
    if(symmetric) {
        if(!pass) {
            set_err(err, errlen,
                    "PASSPHRASE environment variable required to decrypt "
                    "symmetric archive");
            return -1;
        }
        argv[ac++] = "--pinentry-mode";
        argv[ac++] = "loopback";
        argv[ac++] = "--passphrase-fd";
        argv[ac++] = "0";
        size_t plen = strlen(pass) + 1;
        pass_input = malloc(plen + 1);
        if(!pass_input) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
        snprintf(pass_input, plen + 1, "%s\n", pass);
    }
    argv[ac++] = "--output";
    argv[ac++] = (char *)out_path;
    argv[ac++] = "--decrypt";
    argv[ac++] = (char *)in_path;
    argv[ac] = NULL;

    char *out = NULL;
    int status = 0;
    int rc = run_capture_input(argv, pass_input,
                               pass_input ? strlen(pass_input) : 0,
                               &out, &status, err, errlen);
    free(pass_input);
    if(rc != 0)
        return -1;
    if(status != 0) {
        tail_error(err, errlen, "gpg decrypt", out);
        free(out);
        unlink(out_path);
        return -1;
    }
    free(out);
    return 0;
}

int archive_upload(struct remote *r, const char *local_path,
                   const char *bag_path, int encrypted,
                   char *err, size_t errlen)
{
    const char *name = encrypted ? LIFESAVER_ARCHIVE_ENC_NAME
                                 : LIFESAVER_ARCHIVE_NAME;
    char *remote_path = path_join(bag_path, "data/");
    if(!remote_path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char *full = path_join(remote_path, name);
    free(remote_path);
    if(!full) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    FILE *fp = fopen(local_path, "rb");
    if(!fp) {
        set_err(err, errlen, "cannot open %s: %s", local_path,
                strerror(errno));
        free(full);
        return -1;
    }
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        r->sftp, full,
        LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR |
        LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if(!h) {
        set_err(err, errlen, "cannot create %s: SFTP error %lu",
                full, libssh2_sftp_last_error(r->sftp));
        fclose(fp);
        free(full);
        return -1;
    }
    char buf[32768];
    int rc = 0;
    size_t nread;
    while((nread = fread(buf, 1, sizeof(buf), fp)) > 0) {
        size_t off = 0;
        while(off < nread) {
            ssize_t n = libssh2_sftp_write(h, buf + off, nread - off);
            if(n <= 0) {
                set_err(err, errlen, "cannot write %s: SFTP error %ld",
                        full, (long)n);
                rc = -1;
                break;
            }
            off += (size_t)n;
        }
        if(rc != 0)
            break;
    }
    if(rc == 0 && ferror(fp)) {
        set_err(err, errlen, "cannot read %s: %s", local_path,
                strerror(errno));
        rc = -1;
    }
    fclose(fp);
    int close_rc = libssh2_sftp_close(h);
    if(rc == 0 && close_rc) {
        set_err(err, errlen, "cannot close %s: SFTP error %lu",
                full, libssh2_sftp_last_error(r->sftp));
        rc = -1;
    }
    free(full);
    return rc;
}

int archive_detect(struct remote *r, const char *bag_path,
                   struct archive_meta *meta, char *err, size_t errlen)
{
    memset(meta, 0, sizeof(*meta));
    char *info = path_join(bag_path, "bag-info.txt");
    if(!info) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    if(libssh2_sftp_stat(r->sftp, info, &attrs) != 0) {
        free(info);
        return 0;
    }
    char *text = NULL;
    int rc = remote_read_text(r, info, &text, err, errlen);
    free(info);
    if(rc != 0)
        return -1;
    const char *p = text;
    while(*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if(len >= sizeof(line))
            len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        if(len > 0 && line[len - 1] == '\r')
            line[len - 1] = '\0';
        if(strncmp(line, "Lifesaver-Format:", 17) == 0) {
            char *v = line + 17;
            while(*v && isspace((unsigned char)*v))
                v++;
            char *end = v + strlen(v);
            while(end > v && isspace((unsigned char)end[-1]))
                *--end = '\0';
            if(strcmp(v, "archive") == 0)
                meta->is_archive = 1;
        }
        else if(strncmp(line, "Lifesaver-Encryption:", 21) == 0) {
            char *v = line + 21;
            while(*v && isspace((unsigned char)*v))
                v++;
            char *end = v + strlen(v);
            while(end > v && isspace((unsigned char)end[-1]))
                *--end = '\0';
            if(strcmp(v, "gpg") == 0)
                meta->encrypted = 1;
        }
        else if(strncmp(line, "Lifesaver-Encryption-Mode:", 26) == 0) {
            char *v = line + 26;
            while(*v && isspace((unsigned char)*v))
                v++;
            char *end = v + strlen(v);
            while(end > v && isspace((unsigned char)end[-1]))
                *--end = '\0';
            if(strcmp(v, "symmetric") == 0)
                meta->symmetric = 1;
        }
        if(!nl)
            break;
        p = nl + 1;
    }
    free(text);
    return 0;
}

static int fetch_archive_plain(struct remote *r, const char *bag_path,
                               const struct archive_meta *meta,
                               char **tmp_out, char *err, size_t errlen)
{
    char *raw = NULL;
    if(make_temp_file(&raw, err, errlen) != 0)
        return -1;
    const char *name = meta->encrypted ? LIFESAVER_ARCHIVE_ENC_NAME
                                       : LIFESAVER_ARCHIVE_NAME;
    char *data_dir = path_join(bag_path, "data/");
    char *remote = data_dir ? path_join(data_dir, name) : NULL;
    free(data_dir);
    if(!remote) {
        unlink(raw);
        free(raw);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    int rc = remote_download(r, remote, raw, err, errlen);
    free(remote);
    if(rc != 0) {
        unlink(raw);
        free(raw);
        return -1;
    }
    if(!meta->encrypted) {
        *tmp_out = raw;
        return 0;
    }
    char *plain = NULL;
    if(make_temp_file(&plain, err, errlen) != 0) {
        unlink(raw);
        free(raw);
        return -1;
    }
    rc = gpg_decrypt_file(raw, plain, meta->symmetric, err, errlen);
    unlink(raw);
    free(raw);
    if(rc != 0) {
        unlink(plain);
        free(plain);
        return -1;
    }
    *tmp_out = plain;
    return 0;
}

int archive_list_snapshot(struct remote *r, const char *bag_path,
                          const struct archive_meta *meta, FILE *out,
                          char *err, size_t errlen)
{
    char *tmp = NULL;
    if(fetch_archive_plain(r, bag_path, meta, &tmp, err, errlen) != 0)
        return -1;
    char *argv[] = {"tar", "--zstd", "-tf", tmp, NULL};
    char *outbuf = NULL;
    int status = 0;
    int rc = run_capture(argv, &outbuf, &status, err, errlen);
    unlink(tmp);
    free(tmp);
    if(rc != 0)
        return -1;
    if(status != 0) {
        tail_error(err, errlen, "tar list", outbuf);
        free(outbuf);
        return -1;
    }

    char **names = NULL;
    size_t count = 0, cap = 0;
    char *p = outbuf;
    int fail = 0;
    while(p && *p) {
        char *nl = strchr(p, '\n');
        if(nl)
            *nl = '\0';
        size_t len = strlen(p);
        if(len > 0 && p[len - 1] == '\r')
            p[--len] = '\0';
        if(len > 0 && p[len - 1] != '/') {
            const char *name = p;
            if(strncmp(name, "./", 2) == 0)
                name += 2;
            if(*name && strcmp(name, ".") != 0) {
                if(count == cap) {
                    size_t ncap = cap ? cap * 2 : 16;
                    char **nn = realloc(names, ncap * sizeof(*nn));
                    if(!nn) {
                        fail = 1;
                        break;
                    }
                    names = nn;
                    cap = ncap;
                }
                names[count] = strdup(name);
                if(!names[count]) {
                    fail = 1;
                    break;
                }
                count++;
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    free(outbuf);
    if(fail) {
        for(size_t i = 0; i < count; i++)
            free(names[i]);
        free(names);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    for(size_t i = 0; i < count; i++) {
        for(size_t j = i + 1; j < count; j++) {
            if(strcmp(names[j], names[i]) < 0) {
                char *t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    for(size_t i = 0; i < count; i++) {
        fprintf(out, "%s\n", names[i]);
        free(names[i]);
    }
    free(names);
    return 0;
}

int archive_restore_whole(struct remote *r, const char *bag_path,
                          const struct archive_meta *meta,
                          const char *local_dir, char *err, size_t errlen)
{
    char *tmp = NULL;
    if(fetch_archive_plain(r, bag_path, meta, &tmp, err, errlen) != 0)
        return -1;
    char *argv[] = {"tar", "--zstd", "-xpf", tmp, "--no-same-owner",
                    "-C", (char *)local_dir, NULL};
    char *out = NULL;
    int status = 0;
    int rc = run_capture(argv, &out, &status, err, errlen);
    unlink(tmp);
    free(tmp);
    if(rc != 0)
        return -1;
    if(status != 0) {
        tail_error(err, errlen, "tar extract", out);
        free(out);
        return -1;
    }
    free(out);
    return 0;
}

int archive_restore_path(struct remote *r, const char *bag_path,
                         const struct archive_meta *meta,
                         const char *rel_path, const char *local_dir,
                         char *err, size_t errlen)
{
    char *tmp = NULL;
    if(fetch_archive_plain(r, bag_path, meta, &tmp, err, errlen) != 0)
        return -1;
    size_t mlen = strlen("./") + strlen(rel_path) + 1;
    char *member = malloc(mlen);
    if(!member) {
        unlink(tmp);
        free(tmp);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(member, mlen, "./%s", rel_path);
    char *argv[] = {"tar", "--zstd", "-xpf", tmp, "--no-same-owner",
                    "-C", (char *)local_dir, "--", member, NULL};
    char *out = NULL;
    int status = 0;
    int rc = run_capture(argv, &out, &status, err, errlen);
    unlink(tmp);
    free(tmp);
    if(rc != 0) {
        free(member);
        return -1;
    }
    if(status != 0) {
        tail_error(err, errlen, "tar extract", out);
        free(out);
        free(member);
        return -1;
    }
    free(out);
    free(member);
    return 0;
}

int archive_verify_encrypted(struct remote *r, const char *bag_path,
                             char *err, size_t errlen)
{
    struct archive_meta meta;
    if(archive_detect(r, bag_path, &meta, err, errlen) != 0)
        return -1;
    if(!meta.is_archive || !meta.encrypted)
        return 0;
    char *tmp = NULL;
    if(fetch_archive_plain(r, bag_path, &meta, &tmp, err, errlen) != 0)
        return -1;
    char *argv[] = {"tar", "--zstd", "-tf", tmp, NULL};
    char *out = NULL;
    int status = 0;
    int rc = run_capture(argv, &out, &status, err, errlen);
    unlink(tmp);
    free(tmp);
    if(rc != 0)
        return -1;
    if(status != 0) {
        tail_error(err, errlen, "tar list", out);
        free(out);
        return -1;
    }
    free(out);
    return 0;
}
