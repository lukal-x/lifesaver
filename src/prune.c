#define _POSIX_C_SOURCE 200809L

/* Prune old snapshot bags.
 * from the reference: ../lifesaver-references/rsync-time-backup/rsync_tmbackup.sh
 *   - fn_expire_backups() lines 99-169: process backups oldest->newest,
 *     protect backup_to_keep and the oldest backup, apply strategy tokens
 *     sorted descending by cutoff days, delete when interval_days < Y or Y=0
 *   - fn_expire_backup() lines 87-96: safety check then recursive rm -rf
 *   - fn_parse_date() lines 59-72: parse YYYY-MM-DD-HHMMSS style directory
 *     timestamp (our snapshots use YYYY-MM-DD_HHMMSS)
 * my inference: keep-last-N helper and using snapshot_remove_tree over SFTP. */

#include "prune.h"
#include "snapshot.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

static int cmp_asc(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int collect_snapshots(struct remote *r, const char *base_path,
                             struct namelist *names,
                             char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        if(libssh2_sftp_stat(r->sftp, base_path, &attrs) != 0)
            return 0; /* no destination directory: nothing to prune */
        set_err(err, errlen, "cannot open destination %s: SFTP error %lu",
                base_path, libssh2_sftp_last_error(r->sftp));
        return -1;
    }

    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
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
        if(!snapshot_name_is_valid(name))
            continue;
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))
            continue;
        if(namelist_push(names, name) != 0) {
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
    }
    libssh2_sftp_closedir(dh);
    if(rc == 0 && names->count > 1)
        qsort(names->items, names->count, sizeof(*names->items), cmp_asc);
    return rc;
}

static int remove_snapshot(struct remote *r, const char *base_path,
                           const char *name, int dry_run, FILE *out,
                           char *err, size_t errlen)
{
    if(dry_run) {
        fprintf(out, "would delete %s\n", name);
        return 0;
    }
    char *path = snapshot_path_join(base_path, name);
    if(!path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    int rc = snapshot_remove_tree(r->sftp, path, err, errlen);
    free(path);
    if(rc == 0)
        fprintf(out, "deleted %s\n", name);
    return rc;
}

int prune_snapshots(struct remote *r, const char *base_path,
                    unsigned long keep, int dry_run, FILE *out,
                    char *err, size_t errlen)
{
    if(keep < 1)
        keep = 1;

    struct namelist names = {0};
    int rc = collect_snapshots(r, base_path, &names, err, errlen);
    if(rc == 0 && names.count > keep) {
        size_t drop = names.count - keep;
        for(size_t i = 0; i < drop; i++) {
            rc = remove_snapshot(r, base_path, names.items[i], dry_run,
                                 out, err, errlen);
            if(rc != 0)
                break;
        }
    }
    namelist_free(&names);
    return rc;
}

struct rule {
    unsigned long cutoff_days;
    unsigned long interval_days;
};

static int parse_digits(const char *s, const char *end, unsigned long *out)
{
    if(s >= end)
        return -1;
    unsigned long v = 0;
    for(const char *p = s; p < end; p++) {
        if(*p < '0' || *p > '9')
            return -1;
        if(v > (1000000000UL - (unsigned long)(*p - '0')) / 10)
            return -1;
        v = v * 10 + (unsigned long)(*p - '0');
    }
    *out = v;
    return 0;
}

static int parse_strategy(const char *strategy, struct rule *rules,
                          size_t max_rules, size_t *count,
                          char *err, size_t errlen)
{
    if(!strategy || !*strategy) {
        set_err(err, errlen, "empty retention strategy");
        return -1;
    }
    char *copy = strdup(strategy);
    if(!copy) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t n = 0;
    char *save = NULL;
    for(char *tok = strtok_r(copy, " \t", &save); tok;
        tok = strtok_r(NULL, " \t", &save)) {
        char *colon = strchr(tok, ':');
        if(!colon || strchr(colon + 1, ':') ||
           parse_digits(tok, colon, &rules[n].cutoff_days) != 0 ||
           parse_digits(colon + 1, colon + 1 + strlen(colon + 1),
                        &rules[n].interval_days) != 0) {
            set_err(err, errlen, "invalid retention strategy token: %s", tok);
            free(copy);
            return -1;
        }
        if(n + 1 >= max_rules) {
            set_err(err, errlen, "too many retention strategy tokens");
            free(copy);
            return -1;
        }
        n++;
    }
    free(copy);
    if(n == 0) {
        set_err(err, errlen, "empty retention strategy");
        return -1;
    }
    *count = n;
    return 0;
}

static void sort_rules(struct rule *rules, size_t count)
{
    for(size_t i = 0; i < count; i++) {
        for(size_t j = i + 1; j < count; j++) {
            if(rules[j].cutoff_days > rules[i].cutoff_days) {
                struct rule tmp = rules[i];
                rules[i] = rules[j];
                rules[j] = tmp;
            }
        }
    }
}

static int parse_snapshot_time(const char *name, time_t *out)
{
    int year, mon, day, hour, min, sec;
    if(sscanf(name, "%4d-%2d-%2d_%2d%2d%2d",
              &year, &mon, &day, &hour, &min, &sec) != 6)
        return -1;
    if(mon < 1 || mon > 12 || day < 1 || day > 31 ||
       hour < 0 || hour > 23 || min < 0 || min > 59 ||
       sec < 0 || sec > 60)
        return -1;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if(t == (time_t)-1)
        return -1;
    *out = t;
    return 0;
}

int prune_snapshots_strategy(struct remote *r, const char *base_path,
                             const char *strategy, int dry_run, FILE *out,
                             char *err, size_t errlen)
{
    struct rule rules[64];
    size_t nrules = 0;
    if(parse_strategy(strategy, rules, sizeof(rules) / sizeof(rules[0]),
                      &nrules, err, errlen) != 0)
        return -1;
    sort_rules(rules, nrules);

    struct namelist names = {0};
    int rc = collect_snapshots(r, base_path, &names, err, errlen);
    if(rc != 0 || names.count <= 2) {
        /* With 0/1/2 snapshots both protected ends cover everything. */
        namelist_free(&names);
        return rc;
    }

    time_t now = time(NULL);
    time_t last_kept = 0;
    int have_last = 0;
    if(parse_snapshot_time(names.items[0], &last_kept) == 0)
        have_last = 1;

    for(size_t i = 1; i + 1 < names.count; i++) {
        time_t t = 0;
        if(parse_snapshot_time(names.items[i], &t) != 0)
            continue; /* keep entries we cannot parse (safe) */
        int remove = 0;
        for(size_t j = 0; j < nrules; j++) {
            time_t cut_off = now -
                (time_t)rules[j].cutoff_days * (time_t)86400;
            if(t <= cut_off) {
                if(rules[j].interval_days == 0) {
                    remove = 1;
                    break;
                }
                if(!have_last) {
                    last_kept = t;
                    have_last = 1;
                    break;
                }
                long long last_days = (long long)(last_kept / 86400);
                long long backup_days = (long long)(t / 86400);
                long long interval = backup_days - last_days;
                if(interval < (long long)rules[j].interval_days) {
                    remove = 1;
                    break;
                }
                last_kept = t;
                break;
            }
        }
        if(remove) {
            rc = remove_snapshot(r, base_path, names.items[i], dry_run,
                                 out, err, errlen);
            if(rc != 0)
                break;
        }
    }
    namelist_free(&names);
    return rc;
}
