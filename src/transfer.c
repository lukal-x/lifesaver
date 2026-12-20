#define _POSIX_C_SOURCE 200809L

#include "transfer.h"

#include <ctype.h>
#include <errno.h>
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

static int run_capture(char *const argv[], char **out, int *exit_status,
                       char *err, size_t errlen)
{
    int fds[2];
    if(pipe(fds) != 0) {
        set_err(err, errlen, "cannot create pipe: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if(pid < 0) {
        close(fds[0]);
        close(fds[1]);
        set_err(err, errlen, "cannot fork rsync: %s", strerror(errno));
        return -1;
    }
    if(pid == 0) {
        close(fds[0]);
        if(dup2(fds[1], STDOUT_FILENO) < 0 ||
           dup2(fds[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        if(fds[1] > STDERR_FILENO)
            close(fds[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(fds[1]);
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        close(fds[0]);
        waitpid(pid, NULL, 0);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    for(;;) {
        if(len + 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            char *nbuf = realloc(buf, ncap);
            if(!nbuf) {
                free(buf);
                close(fds[0]);
                waitpid(pid, NULL, 0);
                set_err(err, errlen, "out of memory");
                return -1;
            }
            buf = nbuf;
            cap = ncap;
        }
        ssize_t n = read(fds[0], buf + len, cap - len - 1);
        if(n < 0) {
            if(errno == EINTR)
                continue;
            set_err(err, errlen, "cannot read rsync output: %s",
                    strerror(errno));
            free(buf);
            close(fds[0]);
            waitpid(pid, NULL, 0);
            return -1;
        }
        if(n == 0)
            break;
        len += (size_t)n;
    }
    close(fds[0]);
    buf[len] = '\0';

    int status = 0;
    while(waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    *out = buf;
    if(WIFEXITED(status))
        *exit_status = WEXITSTATUS(status);
    else if(WIFSIGNALED(status))
        *exit_status = 128 + WTERMSIG(status);
    else
        *exit_status = 1;
    return 0;
}

static const char *find_line(const char *out, const char *prefix)
{
    size_t plen = strlen(prefix);
    const char *p = out;
    while(p && *p) {
        if(strncmp(p, prefix, plen) == 0)
            return p;
        const char *nl = strchr(p, '\n');
        p = nl ? nl + 1 : NULL;
    }
    return NULL;
}

static unsigned long parse_after(const char *line, const char *label)
{
    if(!line)
        return 0;
    const char *p = strstr(line, label);
    if(!p)
        return 0;
    p += strlen(label);
    while(*p && !isdigit((unsigned char)*p))
        p++;
    return strtoul(p, NULL, 10);
}

static unsigned long parse_number_line(const char *out, const char *prefix)
{
    const char *line = find_line(out, prefix);
    if(!line)
        return 0;
    const char *colon = strchr(line, ':');
    if(!colon)
        return 0;
    colon++;
    while(*colon && !isdigit((unsigned char)*colon))
        colon++;
    return strtoul(colon, NULL, 10);
}

static unsigned long long parse_size_line(const char *out, const char *prefix)
{
    const char *line = find_line(out, prefix);
    if(!line)
        return 0;
    const char *colon = strchr(line, ':');
    if(!colon)
        return 0;
    colon++;
    while(*colon && isspace((unsigned char)*colon))
        colon++;
    char *end = NULL;
    double value = strtod(colon, &end);
    if(end == colon)
        return 0;
    while(*end && isspace((unsigned char)*end))
        end++;
    if(*end == 'K' || *end == 'k')
        value *= 1024.0;
    else if(*end == 'M' || *end == 'm')
        value *= 1024.0 * 1024.0;
    else if(*end == 'G' || *end == 'g')
        value *= 1024.0 * 1024.0 * 1024.0;
    if(value < 0)
        return 0;
    return (unsigned long long)value;
}

static char *trim_trailing_slash(const char *path)
{
    size_t len = strlen(path);
    while(len > 1 && path[len - 1] == '/')
        len--;
    char *out = malloc(len + 1);
    if(!out)
        return NULL;
    memcpy(out, path, len);
    out[len] = '\0';
    return out;
}

static char *remote_absolute(LIBSSH2_SFTP *sftp, const char *path)
{
    char resolved[4096];
    int n = libssh2_sftp_realpath(sftp, path, resolved, sizeof(resolved));
    if(n > 0)
        return strdup(resolved);
    return strdup(path);
}

static void tail_error(char *err, size_t errlen, const char *out)
{
    size_t len = strlen(out);
    const char *tail = out;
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
    set_err(err, errlen, "rsync failed: %s", clean);
}

static void make_ssh_cmd(const struct dest *d, char *buf, size_t buflen)
{
    const char *home = getenv("HOME");
    if(home && *home) {
        snprintf(buf, buflen,
                 "ssh -p %d -o BatchMode=yes "
                 "-o UserKnownHostsFile=%s/.ssh/known_hosts",
                 d->port, home);
    }
    else {
        snprintf(buf, buflen, "ssh -p %d -o BatchMode=yes", d->port);
    }
}

static char *make_prev_abs(struct remote *r, const char *prev_bag_path,
                           char **link_opt_out)
{
    *link_opt_out = NULL;
    if(!prev_bag_path || !*prev_bag_path)
        return NULL;
    char *prev_trim = trim_trailing_slash(prev_bag_path);
    char *prev_data = prev_trim ? path_join(prev_trim, "data") : NULL;
    free(prev_trim);
    if(!prev_data)
        return NULL;
    char *prev_abs = remote_absolute(r->sftp, prev_data);
    free(prev_data);
    if(!prev_abs)
        return NULL;
    size_t llen = strlen("--link-dest=") + strlen(prev_abs) + 1;
    char *link_opt = malloc(llen);
    if(!link_opt) {
        free(prev_abs);
        return NULL;
    }
    snprintf(link_opt, llen, "--link-dest=%s", prev_abs);
    *link_opt_out = link_opt;
    return prev_abs;
}

static int run_rsync(const struct dest *d, const char *src_arg,
                     const char *remote_dest, const char *link_opt,
                     const struct transfer_filters *filters,
                     int dry_run, int itemize_twice,
                     char **out, int *exit_status,
                     char *err, size_t errlen)
{
    char ssh_cmd[1024];
    make_ssh_cmd(d, ssh_cmd, sizeof(ssh_cmd));

    char *argv[320];
    int ac = 0;
    argv[ac++] = "rsync";
    argv[ac++] = "-D";
    argv[ac++] = "--numeric-ids";
    argv[ac++] = "--links";
    argv[ac++] = "--hard-links";
    argv[ac++] = "--one-file-system";
    argv[ac++] = "--itemize-changes";
    if(itemize_twice)
        argv[ac++] = "--itemize-changes";
    argv[ac++] = "--times";
    argv[ac++] = "--recursive";
    argv[ac++] = "--perms";
    argv[ac++] = "--owner";
    argv[ac++] = "--group";
    argv[ac++] = "--stats";
    argv[ac++] = "--human-readable";
    argv[ac++] = "--delete";
    argv[ac++] = "--compress";
    /* from the reference: rsync/rsync.1.md --hard-links (1622), --acls (1726),
     * --xattrs (1735), --sparse (2113) and --numeric-ids. ACL/xattrs are
     * skipped in --dry-run because rsync's generator tries to open not-yet-
     * created destination dirs when applying xattr filter checks (inference). */
    argv[ac++] = "--sparse";
    if(!dry_run) {
        argv[ac++] = "--acls";
        argv[ac++] = "--xattrs";
    }
    /* from the reference: rsync-time-backup/rsync_tmbackup.sh:571 --exclude-from
     * and rsync.1.md --exclude/--exclude-from filter options. */
    if(filters) {
        for(size_t i = 0; i < filters->exclude_count; i++) {
            argv[ac++] = "--exclude";
            argv[ac++] = (char *)filters->exclude[i];
        }
        for(size_t i = 0; i < filters->exclude_from_count; i++) {
            argv[ac++] = "--exclude-from";
            argv[ac++] = (char *)filters->exclude_from[i];
        }
    }
    /* from the reference: rsync.1.md --partial/--partial-dir (3947-3992):
     * keep partially transferred files in a relative per-destination-dir
     * partial directory so an interrupted run resumes on the next attempt. */
    if(!dry_run)
        argv[ac++] = "--partial-dir=.rsync-partial";
    if(filters && filters->bwlimit) {
        argv[ac++] = "--bwlimit";
        argv[ac++] = (char *)filters->bwlimit;
    }
    if(dry_run)
        argv[ac++] = "--dry-run";
    if(link_opt)
        argv[ac++] = (char *)link_opt;
    argv[ac++] = "-e";
    argv[ac++] = ssh_cmd;
    argv[ac++] = "--";
    argv[ac++] = (char *)src_arg;
    argv[ac++] = (char *)remote_dest;
    argv[ac] = NULL;

    return run_capture(argv, out, exit_status, err, errlen);
}

static char *make_src_arg(const char *local_root)
{
    size_t rlen = strlen(local_root);
    int need_slash = rlen == 0 || local_root[rlen - 1] != '/';
    char *src_arg = malloc(rlen + (size_t)need_slash + 1);
    if(!src_arg)
        return NULL;
    snprintf(src_arg, rlen + (size_t)need_slash + 1, "%s%s",
             local_root, need_slash ? "/" : "");
    return src_arg;
}

int transfer_tree(struct remote *r, const struct dest *d,
                  const char *local_root, const char *bag_path,
                  const char *prev_bag_path,
                  const struct transfer_filters *filters,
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

    char *src_arg = make_src_arg(local_root);
    char *bag_trim = trim_trailing_slash(bag_path);
    if(!src_arg || !bag_trim) {
        free(src_arg);
        free(bag_trim);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char *dest_path = path_join(bag_trim, "data/");
    free(bag_trim);
    if(!dest_path) {
        free(src_arg);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t dlen = strlen(d->user) + 1 + strlen(d->host) + 1 +
                  strlen(dest_path) + 1;
    char *remote_dest = malloc(dlen);
    if(!remote_dest) {
        free(src_arg);
        free(dest_path);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(remote_dest, dlen, "%s@%s:%s", d->user, d->host, dest_path);
    free(dest_path);

    char *link_opt = NULL;
    char *prev_abs = make_prev_abs(r, prev_bag_path, &link_opt);
    if(prev_bag_path && *prev_bag_path && (!prev_abs || !link_opt)) {
        free(src_arg);
        free(remote_dest);
        free(prev_abs);
        free(link_opt);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    char *out = NULL;
    int exit_status = 0;
    int rc = run_rsync(d, src_arg, remote_dest, link_opt, filters, 0, 0,
                       &out, &exit_status, err, errlen);
    if(rc == 0 && exit_status != 0) {
        tail_error(err, errlen, out ? out : "");
        rc = -1;
    }
    else if(rc == 0 && out) {
        unsigned long reg = parse_after(
            find_line(out, "Number of files:"), "reg: ");
        unsigned long links = parse_after(
            find_line(out, "Number of files:"), "link: ");
        unsigned long transferred = parse_number_line(
            out, "Number of regular files transferred:");
        stats->files = reg + links;
        stats->transferred = transferred;
        if(prev_bag_path && stats->files > stats->transferred)
            stats->hardlinked = stats->files - stats->transferred;
        stats->bytes = parse_size_line(out, "Literal data:");
        if(stats->files == 0)
            stats->files = stats->transferred;
    }

    free(out);
    free(src_arg);
    free(remote_dest);
    free(prev_abs);
    free(link_opt);
    return rc;
}

/* Print readable action lines parsed from rsync --itemize-changes output.
 * from the reference: ../lifesaver-references/rsync/rsync.1.md:3687
 * (YXcstpoguax itemize format; repeating -i also lists unchanged files;
 * 'h' = hard link, '*' = deleting). */
static void print_itemized(const char *out, int deletions_only, FILE *fp)
{
    const char *p = out;
    while(p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[1024];
        if(len >= sizeof(line))
            len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        if(len > 0 && line[len - 1] == '\r')
            line[--len] = '\0';

        if(len >= 12 && line[11] == ' ' && strchr("><ch.*", line[0]) &&
           strchr("fdLDS", line[1])) {
            const char *path = line + 12;
            if(line[0] == '*') {
                fprintf(fp, "delete    %s\n", path);
            }
            else if(!deletions_only) {
                if(line[1] == 'd')
                    ; /* directories are not transfer/hardlink actions */
                else if(line[0] == 'h')
                    fprintf(fp, "hardlink  %s\n", path);
                else if(line[0] == '>' || line[0] == '<' || line[0] == 'c')
                    fprintf(fp, "transfer  %s\n", path);
            }
        }
        if(!nl)
            break;
        p = nl + 1;
    }
}

int transfer_preview(struct remote *r, const struct dest *d,
                     const char *local_root, const char *base_path,
                     const char *prev_bag_path,
                     const struct transfer_filters *filters, FILE *out,
                     char *err, size_t errlen)
{
    struct stat root_st;
    if(lstat(local_root, &root_st) != 0) {
        set_err(err, errlen, "cannot stat %s: %s", local_root, strerror(errno));
        return -1;
    }
    if(!S_ISDIR(root_st.st_mode)) {
        set_err(err, errlen, "source is not a directory: %s", local_root);
        return -1;
    }

    char *src_arg = make_src_arg(local_root);
    char *base_trim = trim_trailing_slash(base_path);
    if(!src_arg || !base_trim) {
        free(src_arg);
        free(base_trim);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char dry_name[64];
    snprintf(dry_name, sizeof(dry_name), ".dry-run-%ld", (long)getpid());
    char *dry_dir = path_join(base_trim, dry_name);
    free(base_trim);
    char *dest_path = dry_dir ? path_join(dry_dir, "data/") : NULL;
    free(dry_dir);
    if(!dest_path) {
        free(src_arg);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t dlen = strlen(d->user) + 1 + strlen(d->host) + 1 +
                  strlen(dest_path) + 1;
    char *remote_dest = malloc(dlen);
    if(!remote_dest) {
        free(src_arg);
        free(dest_path);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    snprintf(remote_dest, dlen, "%s@%s:%s", d->user, d->host, dest_path);
    free(dest_path);

    char *link_opt = NULL;
    char *prev_abs = make_prev_abs(r, prev_bag_path, &link_opt);
    if(prev_bag_path && *prev_bag_path && (!prev_abs || !link_opt)) {
        free(src_arg);
        free(remote_dest);
        free(prev_abs);
        free(link_opt);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    char *out1 = NULL;
    int status1 = 0;
    int rc = run_rsync(d, src_arg, remote_dest, link_opt, filters, 1, 1,
                       &out1, &status1, err, errlen);
    if(rc == 0 && status1 != 0) {
        tail_error(err, errlen, out1 ? out1 : "");
        rc = -1;
    }
    if(rc == 0) {
        if(filters && filters->bwlimit)
            fprintf(out, "bwlimit  %s KB/s\n", filters->bwlimit);
        print_itemized(out1, 0, out);
    }
    free(out1);

    if(rc == 0 && prev_abs) {
        size_t plen = strlen(d->user) + 1 + strlen(d->host) + 1 +
                      strlen(prev_abs) + 2;
        char *prev_dest = malloc(plen);
        if(!prev_dest) {
            set_err(err, errlen, "out of memory");
            rc = -1;
        }
        else {
            snprintf(prev_dest, plen, "%s@%s:%s/", d->user, d->host,
                     prev_abs);
            char *out2 = NULL;
            int status2 = 0;
            rc = run_rsync(d, src_arg, prev_dest, link_opt, filters, 1, 0,
                           &out2, &status2, err, errlen);
            if(rc == 0 && status2 != 0) {
                tail_error(err, errlen, out2 ? out2 : "");
                rc = -1;
            }
            if(rc == 0)
                print_itemized(out2, 1, out);
            free(out2);
            free(prev_dest);
        }
    }

    free(src_arg);
    free(remote_dest);
    free(prev_abs);
    free(link_opt);
    return rc;
}
