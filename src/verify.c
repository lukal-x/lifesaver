#define _POSIX_C_SOURCE 200809L

/* Remote BagIt verification over SFTP.
 * from the reference: ../lifesaver-references/bagit-python/src/bagit/__init__.py
 *   - lines 600-632 validate() order (structure, bagit.txt, contents)
 *   - lines 634-742 _load_manifests() entry parsing (FILENAME *CHECKSUM
 *     whitespace split, # comments, duplicate detection, unsafe paths)
 *   - lines 792-873 _validate_oxum / _validate_completeness semantics
 *   - lines 874-922 _validate_entries checksum comparison wording
 *   - lines 1310-1331 _make_tagmanifest_file tagmanifest format
 * my inference: reading manifest/tagmanifest and payload over SFTP and
 * hashing with OpenSSL EVP_sha256. */

#include "verify.h"
#include "archive.h"
#include "snapshot.h"

#include <ctype.h>
#include <errno.h>
#include <openssl/evp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct vctx {
    struct remote *r;
    const char *base_path;
    const char *snapshot_name;
    char *err;
    size_t errlen;
    int failures;
};

static void v_failf(struct vctx *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "verify: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    c->failures++;
}

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

struct entry {
    char *path;
    char *hash;
};

struct elist {
    struct entry *items;
    size_t count;
    size_t cap;
};

struct pfile {
    char *path;
    libssh2_uint64_t size;
};

struct plist {
    struct pfile *items;
    size_t count;
    size_t cap;
};

static void elist_free(struct elist *l)
{
    for(size_t i = 0; i < l->count; i++) {
        free(l->items[i].path);
        free(l->items[i].hash);
    }
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static int elist_push(struct elist *l, char *path, char *hash)
{
    if(l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 16;
        struct entry *ni = realloc(l->items, ncap * sizeof(*ni));
        if(!ni)
            return -1;
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->count].path = path;
    l->items[l->count].hash = hash;
    l->count++;
    return 0;
}

static ssize_t elist_find(const struct elist *l, const char *path)
{
    for(size_t i = 0; i < l->count; i++)
        if(strcmp(l->items[i].path, path) == 0)
            return (ssize_t)i;
    return -1;
}

static void plist_free(struct plist *l)
{
    for(size_t i = 0; i < l->count; i++)
        free(l->items[i].path);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static int plist_push(struct plist *l, char *path, libssh2_uint64_t size)
{
    if(l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 16;
        struct pfile *ni = realloc(l->items, ncap * sizeof(*ni));
        if(!ni)
            return -1;
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->count].path = path;
    l->items[l->count].size = size;
    l->count++;
    return 0;
}

static ssize_t plist_find(const struct plist *l, const char *path)
{
    for(size_t i = 0; i < l->count; i++)
        if(strcmp(l->items[i].path, path) == 0)
            return (ssize_t)i;
    return -1;
}

static int read_remote_text(struct vctx *c, const char *remote_path,
                            char **out)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        c->r->sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!h) {
        v_failf(c, "cannot read %s: SFTP error %lu", remote_path,
                libssh2_sftp_last_error(c->r->sftp));
        return -1;
    }
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if(!buf) {
        libssh2_sftp_close(h);
        v_failf(c, "out of memory");
        return -1;
    }
    for(;;) {
        if(len + 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if(!nb) {
                free(buf);
                libssh2_sftp_close(h);
                v_failf(c, "out of memory");
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = libssh2_sftp_read(h, buf + len, cap - len - 1);
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            v_failf(c, "cannot read %s: SFTP error %ld", remote_path, (long)n);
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

static int hash_remote_file(struct vctx *c, const char *remote_path,
                            char hex[65], libssh2_uint64_t *size_out)
{
    LIBSSH2_SFTP_HANDLE *h = libssh2_sftp_open(
        c->r->sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!h) {
        v_failf(c, "cannot read %s: SFTP error %lu", remote_path,
                libssh2_sftp_last_error(c->r->sftp));
        return -1;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if(!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        libssh2_sftp_close(h);
        v_failf(c, "cannot initialize sha256 for %s", remote_path);
        return -1;
    }
    char buf[32768];
    libssh2_uint64_t total = 0;
    int rc = 0;
    for(;;) {
        ssize_t n = libssh2_sftp_read(h, buf, sizeof(buf));
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            v_failf(c, "cannot read %s: SFTP error %ld", remote_path, (long)n);
            rc = -1;
            break;
        }
        if(n == 0)
            break;
        total += (libssh2_uint64_t)n;
        if(EVP_DigestUpdate(ctx, buf, (size_t)n) != 1) {
            v_failf(c, "cannot hash %s", remote_path);
            rc = -1;
            break;
        }
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    if(rc == 0 && EVP_DigestFinal_ex(ctx, md, &mdlen) != 1) {
        v_failf(c, "cannot finalize sha256 for %s", remote_path);
        rc = -1;
    }
    EVP_MD_CTX_free(ctx);
    libssh2_sftp_close(h);
    if(rc != 0)
        return -1;
    static const char digits[] = "0123456789abcdef";
    for(unsigned int i = 0; i < mdlen && i < 32; i++) {
        hex[i * 2] = digits[md[i] >> 4];
        hex[i * 2 + 1] = digits[md[i] & 0xf];
    }
    hex[mdlen * 2 < 65 ? mdlen * 2 : 64] = '\0';
    if(size_out)
        *size_out = total;
    return 0;
}

/* from the reference: bagit-python/src/bagit/__init__.py:1437 _encode/_decode_filename */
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

static int parse_entries(struct vctx *c, const char *text,
                         const char *manifest_name, struct elist *out)
{
    const char *p = text;
    while(*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = malloc(len + 1);
        if(!line) {
            v_failf(c, "out of memory");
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
                v_failf(c, "%s: invalid manifest entry", manifest_name);
            }
            else {
                char *norm = normalize_manifest_path(path);
                if(!norm) {
                    v_failf(c, "%s: unsafe or invalid path: %s",
                            manifest_name, path);
                }
                else if(elist_find(out, norm) >= 0) {
                    v_failf(c, "%s: duplicate entry: %s",
                            manifest_name, norm);
                    free(norm);
                }
                else {
                    char *h = strdup(hash);
                    if(!h) {
                        free(norm);
                        free(line);
                        v_failf(c, "out of memory");
                        return -1;
                    }
                    if(elist_push(out, norm, h) != 0) {
                        free(norm);
                        free(h);
                        free(line);
                        v_failf(c, "out of memory");
                        return -1;
                    }
                }
            }
        }
        free(line);
        if(!nl)
            break;
        p = nl + 1;
    }
    return 0;
}

static int walk_payload(struct vctx *c, const char *abs_dir,
                        const char *rel_dir, struct plist *pl)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(c->r->sftp, abs_dir);
    if(!dh) {
        v_failf(c, "cannot open directory %s: SFTP error %lu", abs_dir,
                libssh2_sftp_last_error(c->r->sftp));
        return -1;
    }
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES rdattrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &rdattrs);
        if(n == 0)
            break;
        if(n < 0) {
            v_failf(c, "cannot read directory %s: SFTP error %ld",
                    abs_dir, (long)n);
            libssh2_sftp_closedir(dh);
            return -1;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        char *abs_child = snapshot_path_join(abs_dir, name);
        char *rel_child = snapshot_path_join(rel_dir, name);
        if(!abs_child || !rel_child) {
            free(abs_child);
            free(rel_child);
            libssh2_sftp_closedir(dh);
            v_failf(c, "out of memory");
            return -1;
        }
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        memset(&attrs, 0, sizeof(attrs));
        if(libssh2_sftp_lstat(c->r->sftp, abs_child, &attrs) != 0) {
            v_failf(c, "cannot stat %s: SFTP error %lu", rel_child,
                    libssh2_sftp_last_error(c->r->sftp));
            free(abs_child);
            free(rel_child);
            continue;
        }
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            if(walk_payload(c, abs_child, rel_child, pl) != 0) {
                free(abs_child);
                free(rel_child);
                libssh2_sftp_closedir(dh);
                return -1;
            }
        }
        else {
            LIBSSH2_SFTP_ATTRIBUTES sattrs;
            memset(&sattrs, 0, sizeof(sattrs));
            libssh2_uint64_t size = 0;
            if(libssh2_sftp_stat(c->r->sftp, abs_child, &sattrs) == 0 &&
               (sattrs.flags & LIBSSH2_SFTP_ATTR_SIZE))
                size = sattrs.filesize;
            else
                v_failf(c, "cannot stat payload file %s", rel_child);
            if(plist_push(pl, rel_child, size) != 0) {
                free(abs_child);
                free(rel_child);
                libssh2_sftp_closedir(dh);
                v_failf(c, "out of memory");
                return -1;
            }
            rel_child = NULL;
        }
        free(abs_child);
        free(rel_child);
    }
    libssh2_sftp_closedir(dh);
    return 0;
}

static int find_tag_value(const char *text, const char *tag, char **out)
{
    const char *p = text;
    while(*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = malloc(len + 1);
        if(!line)
            return -1;
        memcpy(line, p, len);
        line[len] = '\0';
        if(len > 0 && line[len - 1] == '\r')
            line[len - 1] = '\0';
        if(*line && !isspace((unsigned char)*line)) {
            char *colon = strchr(line, ':');
            if(colon) {
                *colon = '\0';
                char *key = line;
                char *kend = key + strlen(key);
                while(kend > key && isspace((unsigned char)kend[-1]))
                    *--kend = '\0';
                if(strcmp(key, tag) == 0) {
                    char *val = colon + 1;
                    while(*val && isspace((unsigned char)*val))
                        val++;
                    char *vend = val + strlen(val);
                    while(vend > val && isspace((unsigned char)vend[-1]))
                        *--vend = '\0';
                    *out = strdup(val);
                    free(line);
                    return *out ? 1 : -1;
                }
            }
        }
        free(line);
        if(!nl)
            break;
        p = nl + 1;
    }
    return 0;
}

static int parse_oxum_digits(const char *s, unsigned long long *v)
{
    if(!s || !*s)
        return -1;
    for(const char *p = s; *p; p++)
        if(!isdigit((unsigned char)*p))
            return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long n = strtoull(s, &end, 10);
    if(errno || !end || *end)
        return -1;
    *v = n;
    return 0;
}

static int verify_impl(struct vctx *c, FILE *out)
{
    if(!snapshot_name_is_valid(c->snapshot_name)) {
        v_failf(c, "invalid snapshot name: %s", c->snapshot_name);
        return -1;
    }
    char *bag_path = snapshot_path_join(c->base_path, c->snapshot_name);
    if(!bag_path) {
        set_err(c->err, c->errlen, "out of memory");
        return -1;
    }

    LIBSSH2_SFTP_ATTRIBUTES attrs;
    memset(&attrs, 0, sizeof(attrs));
    if(libssh2_sftp_stat(c->r->sftp, bag_path, &attrs) != 0) {
        v_failf(c, "snapshot not found: %s", c->snapshot_name);
        free(bag_path);
        return -1;
    }
    if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
       !LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        v_failf(c, "snapshot is not a directory: %s", c->snapshot_name);
        free(bag_path);
        return -1;
    }

    char *data_path = snapshot_path_join(bag_path, "data");
    char *bagit_path = snapshot_path_join(bag_path, "bagit.txt");
    char *manifest_path = snapshot_path_join(bag_path, "manifest-sha256.txt");
    char *tagmanifest_path = snapshot_path_join(
        bag_path, "tagmanifest-sha256.txt");
    char *baginfo_path = snapshot_path_join(bag_path, "bag-info.txt");
    if(!data_path || !bagit_path || !manifest_path || !tagmanifest_path ||
       !baginfo_path) {
        set_err(c->err, c->errlen, "out of memory");
        free(data_path);
        free(bagit_path);
        free(manifest_path);
        free(tagmanifest_path);
        free(baginfo_path);
        free(bag_path);
        return -1;
    }

    int fatal = 0;
    memset(&attrs, 0, sizeof(attrs));
    if(libssh2_sftp_stat(c->r->sftp, data_path, &attrs) != 0 ||
       ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
        !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))) {
        v_failf(c, "expected data directory is missing");
        fatal = 1;
    }
    if(!fatal && libssh2_sftp_stat(c->r->sftp, bagit_path, &attrs) != 0) {
        v_failf(c, "missing bagit.txt");
    }

    char *manifest_text = NULL;
    char *tagmanifest_text = NULL;
    char *baginfo_text = NULL;
    if(!fatal && read_remote_text(c, manifest_path, &manifest_text) != 0) {
        fatal = 1;
    }
    if(!fatal &&
       read_remote_text(c, tagmanifest_path, &tagmanifest_text) != 0) {
        fatal = 1;
    }

    struct elist manifest = {0};
    struct elist tagmanifest = {0};
    struct plist payload = {0};
    if(!fatal)
        parse_entries(c, manifest_text, "manifest-sha256.txt", &manifest);
    if(!fatal)
        parse_entries(c, tagmanifest_text, "tagmanifest-sha256.txt",
                      &tagmanifest);
    if(!fatal)
        walk_payload(c, data_path, "data", &payload);

    unsigned long long total_bytes = 0;
    for(size_t i = 0; i < payload.count; i++)
        total_bytes += (unsigned long long)payload.items[i].size;

    if(!fatal) {
        memset(&attrs, 0, sizeof(attrs));
        if(libssh2_sftp_stat(c->r->sftp, baginfo_path, &attrs) == 0) {
            if(read_remote_text(c, baginfo_path, &baginfo_text) == 0) {
                char *oxum = NULL;
                int found = find_tag_value(baginfo_text, "Payload-Oxum",
                                           &oxum);
                if(found < 0) {
                    v_failf(c, "out of memory");
                }
                else if(found > 0) {
                    char *dot = strchr(oxum, '.');
                    unsigned long long exp_bytes = 0, exp_files = 0;
                    if(!dot || strchr(dot + 1, '.')) {
                        v_failf(c, "malformed Payload-Oxum value: %s", oxum);
                    }
                    else {
                        *dot = '\0';
                        if(parse_oxum_digits(oxum, &exp_bytes) != 0 ||
                           parse_oxum_digits(dot + 1, &exp_files) != 0) {
                            v_failf(c, "malformed Payload-Oxum value: %s.%s",
                                    oxum, dot + 1);
                        }
                        else if(exp_files != (unsigned long long)payload.count ||
                                exp_bytes != total_bytes) {
                            v_failf(c,
                                    "Payload-Oxum validation failed: "
                                    "expected %llu files and %llu bytes "
                                    "but found %lu files and %llu bytes",
                                    exp_files, exp_bytes,
                                    (unsigned long)payload.count,
                                    total_bytes);
                        }
                    }
                    free(oxum);
                }
            }
        }
    }

    if(!fatal) {
        for(size_t i = 0; i < manifest.count; i++) {
            struct entry *e = &manifest.items[i];
            char *remote = snapshot_path_join(bag_path, e->path);
            if(!remote) {
                v_failf(c, "out of memory");
                continue;
            }
            int is_payload = strncmp(e->path, "data/", 5) == 0;
            if(is_payload && plist_find(&payload, e->path) < 0) {
                v_failf(c, "missing file: %s (in manifest, not found)", e->path);
                free(remote);
                continue;
            }
            LIBSSH2_SFTP_ATTRIBUTES fattrs;
            memset(&fattrs, 0, sizeof(fattrs));
            if(libssh2_sftp_stat(c->r->sftp, remote, &fattrs) != 0) {
                if(!is_payload)
                    v_failf(c, "missing file: %s (in manifest, not found)",
                            e->path);
                free(remote);
                continue;
            }
            char hex[65];
            if(hash_remote_file(c, remote, hex, NULL) == 0 &&
               strcasecmp(e->hash, hex) != 0) {
                v_failf(c,
                        "checksum mismatch: %s: expected %s found %s",
                        e->path, e->hash, hex);
            }
            free(remote);
        }
        for(size_t i = 0; i < payload.count; i++) {
            if(elist_find(&manifest, payload.items[i].path) < 0)
                v_failf(c, "extra file: %s (on filesystem, not in manifest)",
                        payload.items[i].path);
        }
        for(size_t i = 0; i < tagmanifest.count; i++) {
            struct entry *e = &tagmanifest.items[i];
            char *remote = snapshot_path_join(bag_path, e->path);
            if(!remote) {
                v_failf(c, "out of memory");
                continue;
            }
            LIBSSH2_SFTP_ATTRIBUTES tattrs;
            memset(&tattrs, 0, sizeof(tattrs));
            if(libssh2_sftp_stat(c->r->sftp, remote, &tattrs) != 0) {
                v_failf(c, "missing file: %s (in tagmanifest, not found)",
                        e->path);
                free(remote);
                continue;
            }
            char hex[65];
            if(hash_remote_file(c, remote, hex, NULL) == 0 &&
               strcasecmp(e->hash, hex) != 0) {
                v_failf(c,
                        "checksum mismatch: %s: expected %s found %s",
                        e->path, e->hash, hex);
            }
            free(remote);
        }
    }

    if(!fatal && c->failures == 0) {
        char aerr[256];
        if(archive_verify_encrypted(c->r, bag_path, aerr, sizeof(aerr)) != 0)
            v_failf(c, "archive verification failed: %s", aerr);
    }
    if(!fatal && c->failures == 0) {
        fprintf(out, "snapshot %s: OK (%lu files, %llu bytes)\n",
                c->snapshot_name, (unsigned long)payload.count, total_bytes);
    }

    elist_free(&manifest);
    elist_free(&tagmanifest);
    plist_free(&payload);
    free(manifest_text);
    free(tagmanifest_text);
    free(baginfo_text);
    free(data_path);
    free(bagit_path);
    free(manifest_path);
    free(tagmanifest_path);
    free(baginfo_path);
    free(bag_path);
    return fatal ? -1 : 0;
}

int verify_snapshot(struct remote *r, const char *base_path,
                    const char *snapshot_name, FILE *out,
                    char *err, size_t errlen)
{
    struct vctx c;
    memset(&c, 0, sizeof(c));
    c.r = r;
    c.base_path = base_path;
    c.snapshot_name = snapshot_name;
    c.err = err;
    c.errlen = errlen;

    int rc = verify_impl(&c, out);
    if(c.failures > 0) {
        set_err(err, errlen, "snapshot %s: verification failed (%d problem%s)",
                snapshot_name, c.failures, c.failures == 1 ? "" : "s");
        rc = -1;
    }
    return rc;
}
