#define _POSIX_C_SOURCE 200809L

/* Snapshot / source path diff.
 * from the reference: ../lifesaver-references/bagit-python/src/bagit/__init__.py
 *   - lines 634-742 _load_manifests(): manifest digest/path parsing, comments,
 *     %0D/%0A filename decoding, path normalization, duplicate detection
 *   - lines 1264-1292 make_manifests(): manifest lines are digest + path of
 *     data/... entries
 *   - lines 1348-1361 _walk(): sorted recursive payload paths
 * my inference: comparing two manifest maps into added/removed/changed and
 * hashing local source files with OpenSSL EVP_sha256 for source-vs-snapshot. */

#include "diff.h"
#include "snapshot.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <openssl/evp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

struct mentry {
    char *path;
    char *hash;
};

struct mmap {
    struct mentry *items;
    size_t count;
    size_t cap;
};

static void mmap_free(struct mmap *m)
{
    for(size_t i = 0; i < m->count; i++) {
        free(m->items[i].path);
        free(m->items[i].hash);
    }
    free(m->items);
    memset(m, 0, sizeof(*m));
}

static ssize_t mmap_find(const struct mmap *m, const char *path)
{
    for(size_t i = 0; i < m->count; i++)
        if(strcmp(m->items[i].path, path) == 0)
            return (ssize_t)i;
    return -1;
}

static int mmap_push(struct mmap *m, char *path, char *hash)
{
    if(m->count == m->cap) {
        size_t ncap = m->cap ? m->cap * 2 : 16;
        struct mentry *ni = realloc(m->items, ncap * sizeof(*ni));
        if(!ni)
            return -1;
        m->items = ni;
        m->cap = ncap;
    }
    m->items[m->count].path = path;
    m->items[m->count].hash = hash;
    m->count++;
    return 0;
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

static int read_remote_text(struct remote *r, const char *remote_path,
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

static void percent_decode(char *s)
{
    char *r = s, *w = s;
    while(*r) {
        if(r[0] == '%' && r[1] && r[2] && r[1] == '0' &&
           (r[2] == 'D' || r[2] == 'd')) {
            *w++ = '\r';
            r += 3;
        }
        else if(r[0] == '%' && r[1] && r[2] && r[1] == '0' &&
                (r[2] == 'A' || r[2] == 'a')) {
            *w++ = '\n';
            r += 3;
        }
        else
            *w++ = *r++;
    }
    *w = '\0';
}

static char *normalize_manifest_path(const char *raw)
{
    while(*raw && isspace((unsigned char)*raw))
        raw++;
    while(*raw == '*')
        raw++;
    if(!*raw || *raw == '/')
        return NULL;

    char *work = strdup(raw);
    if(!work)
        return NULL;
    percent_decode(work);

    size_t len = strlen(work);
    while(len > 0 && isspace((unsigned char)work[len - 1]))
        work[--len] = '\0';

    char *out = malloc(strlen(work) + 1);
    if(!out) {
        free(work);
        return NULL;
    }
    size_t outlen = 0;
    char *save = NULL;
    for(char *tok = strtok_r(work, "/", &save); tok;
        tok = strtok_r(NULL, "/", &save)) {
        if(strcmp(tok, ".") == 0)
            continue;
        if(strcmp(tok, "..") == 0) {
            if(outlen == 0) {
                free(work);
                free(out);
                return NULL;
            }
            char *slash = NULL;
            for(size_t i = outlen; i > 0; i--) {
                if(out[i - 1] == '/') {
                    slash = out + i - 1;
                    break;
                }
            }
            outlen = slash ? (size_t)(slash - out) : 0;
            continue;
        }
        if(outlen > 0)
            out[outlen++] = '/';
        size_t tlen = strlen(tok);
        memcpy(out + outlen, tok, tlen);
        outlen += tlen;
    }
    free(work);
    if(outlen == 0) {
        free(out);
        return NULL;
    }
    out[outlen] = '\0';
    return out;
}

static int parse_manifest_text(const char *text, struct mmap *m,
                               char *err, size_t errlen)
{
    const char *p = text;
    while(*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = malloc(len + 1);
        if(!line) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if(len > 0 && line[len - 1] == '\r')
            line[len - 1] = '\0';
        char *s = line;
        while(*s && isspace((unsigned char)*s))
            s++;
        char *end = s + strlen(s);
        while(end > s && isspace((unsigned char)end[-1]))
            *--end = '\0';
        if(*s && *s != '#') {
            char *hash = s;
            char *path = s;
            while(*path && !isspace((unsigned char)*path))
                path++;
            if(*path) {
                *path++ = '\0';
                while(*path && isspace((unsigned char)*path))
                    path++;
            }
            if(!*path) {
                set_err(err, errlen, "invalid manifest entry: %s", line);
                free(line);
                return -1;
            }
            char *norm = normalize_manifest_path(path);
            if(!norm) {
                set_err(err, errlen, "unsafe manifest path: %s", path);
                free(line);
                return -1;
            }
            if(strncmp(norm, "data/", 5) != 0) {
                free(norm);
                free(line);
                continue;
            }
            char *rel = strdup(norm + 5);
            free(norm);
            if(!rel) {
                free(line);
                set_err(err, errlen, "out of memory");
                return -1;
            }
            if(mmap_find(m, rel) >= 0) {
                set_err(err, errlen, "duplicate manifest entry: %s", rel);
                free(rel);
                free(line);
                return -1;
            }
            char *h = strdup(hash);
            if(!h || mmap_push(m, rel, h) != 0) {
                free(rel);
                free(h);
                free(line);
                set_err(err, errlen, "out of memory");
                return -1;
            }
        }
        free(line);
        if(!nl)
            break;
        p = nl + 1;
    }
    return 0;
}

static int load_remote_manifest(struct remote *r, const char *base_path,
                                const char *snapshot_name, struct mmap *m,
                                char *err, size_t errlen)
{
    if(!snapshot_name_is_valid(snapshot_name)) {
        set_err(err, errlen, "invalid snapshot name: %s", snapshot_name);
        return -1;
    }
    char *snap = snapshot_path_join(base_path, snapshot_name);
    char *manifest = snap ? snapshot_path_join(snap, "manifest-sha256.txt")
                          : NULL;
    free(snap);
    if(!manifest) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char *text = NULL;
    int rc = read_remote_text(r, manifest, &text, err, errlen);
    free(manifest);
    if(rc != 0)
        return -1;
    rc = parse_manifest_text(text, m, err, errlen);
    free(text);
    return rc;
}

static int hash_local_file(const char *path, char hex[65],
                           char *err, size_t errlen)
{
    FILE *fp = fopen(path, "rb");
    if(!fp) {
        set_err(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if(!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        fclose(fp);
        set_err(err, errlen, "cannot init sha256");
        return -1;
    }
    char buf[32768];
    int rc = 0;
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if(EVP_DigestUpdate(ctx, buf, n) != 1) {
            rc = -1;
            break;
        }
    }
    if(ferror(fp)) {
        set_err(err, errlen, "cannot read %s: %s", path, strerror(errno));
        rc = -1;
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    if(rc == 0 && EVP_DigestFinal_ex(ctx, md, &mdlen) != 1)
        rc = -1;
    EVP_MD_CTX_free(ctx);
    fclose(fp);
    if(rc != 0) {
        if(!err || !err[0])
            set_err(err, errlen, "cannot hash %s", path);
        return -1;
    }
    static const char digits[] = "0123456789abcdef";
    for(unsigned int i = 0; i < mdlen && i < 32; i++) {
        hex[i * 2] = digits[md[i] >> 4];
        hex[i * 2 + 1] = digits[md[i] & 0xf];
    }
    hex[mdlen * 2 < 65 ? mdlen * 2 : 64] = '\0';
    return 0;
}

static int walk_local(struct mmap *m, const char *dir, const char *prefix,
                      char *err, size_t errlen)
{
    DIR *d = opendir(dir);
    if(!d) {
        set_err(err, errlen, "cannot open %s: %s", dir, strerror(errno));
        return -1;
    }
    struct dirent *de;
    int rc = 0;
    while(rc == 0 && (de = readdir(d)) != NULL) {
        if(strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char *full = path_join(dir, de->d_name);
        char *rel = (prefix && *prefix) ? path_join(prefix, de->d_name)
                                        : strdup(de->d_name);
        if(!full || !rel) {
            free(full);
            free(rel);
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        struct stat st;
        if(lstat(full, &st) != 0) {
            set_err(err, errlen, "cannot stat %s: %s", full, strerror(errno));
            rc = -1;
        }
        else if(S_ISDIR(st.st_mode)) {
            rc = walk_local(m, full, rel, err, errlen);
        }
        else {
            if(S_ISLNK(st.st_mode)) {
                struct stat target;
                if(stat(full, &target) == 0 && S_ISDIR(target.st_mode)) {
                    free(full);
                    free(rel);
                    continue;
                }
            }
            char hex[65];
            if(hash_local_file(full, hex, err, errlen) != 0)
                rc = -1;
            else if(mmap_find(m, rel) >= 0) {
                set_err(err, errlen, "duplicate source path: %s", rel);
                rc = -1;
            }
            else {
                char *h = strdup(hex);
                if(!h || mmap_push(m, rel, h) != 0) {
                    free(rel);
                    free(h);
                    set_err(err, errlen, "out of memory");
                    rc = -1;
                    rel = NULL;
                }
                else
                    rel = NULL;
            }
        }
        free(full);
        free(rel);
    }
    closedir(d);
    return rc;
}

struct change {
    char action; /* 'a', 'r', 'c' */
    const char *path;
};

static int cmp_change(const void *a, const void *b)
{
    const struct change *ca = a;
    const struct change *cb = b;
    return strcmp(ca->path, cb->path);
}

static int print_changes(const struct mmap *oldm, const struct mmap *newm,
                         FILE *out, char *err, size_t errlen)
{
    size_t cap = oldm->count + newm->count;
    struct change *changes = calloc(cap ? cap : 1, sizeof(*changes));
    if(!changes) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    size_t n = 0;
    for(size_t i = 0; i < oldm->count; i++) {
        const struct mentry *e = &oldm->items[i];
        ssize_t j = mmap_find(newm, e->path);
        if(j < 0)
            changes[n++] = (struct change){'r', e->path};
        else if(strcasecmp(e->hash, newm->items[j].hash) != 0)
            changes[n++] = (struct change){'c', e->path};
    }
    for(size_t i = 0; i < newm->count; i++) {
        const struct mentry *e = &newm->items[i];
        if(mmap_find(oldm, e->path) < 0)
            changes[n++] = (struct change){'a', e->path};
    }
    qsort(changes, n, sizeof(*changes), cmp_change);
    for(size_t i = 0; i < n; i++) {
        const char *label = changes[i].action == 'a' ? "added"
                          : changes[i].action == 'r' ? "removed"
                                                     : "changed";
        fprintf(out, "%-9s%s\n", label, changes[i].path);
    }
    free(changes);
    return 0;
}

int diff_snapshots(struct remote *r, const char *base_path,
                   const char *snap_old, const char *snap_new,
                   FILE *out, char *err, size_t errlen)
{
    struct mmap oldm = {0};
    struct mmap newm = {0};
    int rc = load_remote_manifest(r, base_path, snap_old, &oldm, err, errlen);
    if(rc == 0)
        rc = load_remote_manifest(r, base_path, snap_new, &newm, err, errlen);
    if(rc == 0)
        rc = print_changes(&oldm, &newm, out, err, errlen);
    mmap_free(&oldm);
    mmap_free(&newm);
    return rc;
}

int diff_source_snapshot(struct remote *r, const char *base_path,
                         const char *snapshot_name, const char *local_dir,
                         FILE *out, char *err, size_t errlen)
{
    struct mmap snap = {0};
    struct mmap src = {0};
    int rc = load_remote_manifest(r, base_path, snapshot_name, &snap,
                                  err, errlen);
    if(rc == 0) {
        struct stat st;
        if(stat(local_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            set_err(err, errlen, "source is not a directory: %s", local_dir);
            rc = -1;
        }
        else
            rc = walk_local(&src, local_dir, "", err, errlen);
    }
    if(rc == 0)
        rc = print_changes(&snap, &src, out, err, errlen);
    mmap_free(&snap);
    mmap_free(&src);
    return rc;
}
