#define _POSIX_C_SOURCE 200809L

#include "snapshot.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

void snapshot_name(time_t when, char *buf, size_t buflen)
{
    struct tm tm;
    localtime_r(&when, &tm);
    strftime(buf, buflen, "%Y-%m-%d_%H%M%S", &tm);
}

void snapshot_bagging_date(time_t when, char *buf, size_t buflen)
{
    struct tm tm;
    localtime_r(&when, &tm);
    strftime(buf, buflen, "%Y-%m-%d", &tm);
}

char *snapshot_path_join(const char *base_path, const char *name)
{
    size_t blen = strlen(base_path);
    while(blen > 1 && base_path[blen - 1] == '/')
        blen--;
    size_t nlen = strlen(name);
    size_t plen = blen + 1 + nlen + 1;
    char *out = malloc(plen);
    if(!out)
        return NULL;
    if(blen == 1 && base_path[0] == '/')
        snprintf(out, plen, "/%s", name);
    else if(blen == 0)
        snprintf(out, plen, "%s", name);
    else
        snprintf(out, plen, "%.*s/%s", (int)blen, base_path, name);
    return out;
}

static int sftp_error(LIBSSH2_SFTP *sftp, const char *what, const char *path,
                      char *err, size_t errlen)
{
    unsigned long code = libssh2_sftp_last_error(sftp);
    set_err(err, errlen, "%s %s: SFTP error %lu", what, path, code);
    return -1;
}

static int sftp_write_file(LIBSSH2_SFTP *sftp, const char *path,
                           const char *content, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *handle = libssh2_sftp_open(
        sftp, path,
        LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR |
        LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if(!handle)
        return sftp_error(sftp, "cannot create", path, err, errlen);

    size_t len = strlen(content);
    size_t off = 0;
    int rc = 0;
    while(off < len) {
        ssize_t n = libssh2_sftp_write(handle, content + off, len - off);
        if(n < 0) {
            set_err(err, errlen, "cannot write %s: SFTP error %ld",
                    path, (long)n);
            rc = -1;
            break;
        }
        if(n == 0) {
            set_err(err, errlen, "cannot write %s: short write", path);
            rc = -1;
            break;
        }
        off += (size_t)n;
    }

    int close_rc = libssh2_sftp_close(handle);
    if(rc == 0 && close_rc)
        return sftp_error(sftp, "cannot close", path, err, errlen);
    return rc;
}

int bag_skeleton_create(LIBSSH2_SFTP *sftp, const char *bag_path,
                        const char *bagging_date, int archive,
                        const char *encryption, const char *encryption_mode,
                        char *err, size_t errlen)
{
    if(libssh2_sftp_mkdir(sftp, bag_path,
                          LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP |
                          LIBSSH2_SFTP_S_IXGRP | LIBSSH2_SFTP_S_IROTH |
                          LIBSSH2_SFTP_S_IXOTH) != 0)
        return sftp_error(sftp, "cannot create directory", bag_path,
                          err, errlen);

    char *data_path = snapshot_path_join(bag_path, "data");
    char *bagit_path = snapshot_path_join(bag_path, "bagit.txt");
    char *info_path = snapshot_path_join(bag_path, "bag-info.txt");
    if(!data_path || !bagit_path || !info_path) {
        free(data_path);
        free(bagit_path);
        free(info_path);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    int rc = 0;
    if(libssh2_sftp_mkdir(sftp, data_path,
                          LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP |
                          LIBSSH2_SFTP_S_IXGRP | LIBSSH2_SFTP_S_IROTH |
                          LIBSSH2_SFTP_S_IXOTH) != 0) {
        rc = sftp_error(sftp, "cannot create directory", data_path,
                        err, errlen);
        goto out;
    }

    /* Same bytes as bagit.py's make_bag(). */
    static const char bagit_txt[] =
        "BagIt-Version: 1.0\nTag-File-Character-Encoding: UTF-8\n";
    if(sftp_write_file(sftp, bagit_path, bagit_txt, err, errlen) != 0) {
        rc = -1;
        goto out;
    }

    /* bagit.py's _make_tag_file() writes sorted keys, one "Key: value"
     * line each. Payload-Oxum starts at 0.0 until payload/manifests exist. */
    char info[1024];
    int off = snprintf(info, sizeof(info),
                       "Bag-Software-Agent: lifesaver\n"
                       "Bagging-Date: %s\n",
                       bagging_date);
    if(off > 0 && (size_t)off < sizeof(info))
        off += snprintf(info + off, sizeof(info) - (size_t)off,
                        "Lifesaver-Incomplete: yes\n");
    if(archive && off > 0 && (size_t)off < sizeof(info))
        off += snprintf(info + off, sizeof(info) - (size_t)off,
                        "Lifesaver-Format: archive\n");
    if(encryption && off > 0 && (size_t)off < sizeof(info))
        off += snprintf(info + off, sizeof(info) - (size_t)off,
                        "Lifesaver-Encryption: %s\n", encryption);
    if(encryption_mode && off > 0 && (size_t)off < sizeof(info))
        off += snprintf(info + off, sizeof(info) - (size_t)off,
                        "Lifesaver-Encryption-Mode: %s\n", encryption_mode);
    if(off > 0 && (size_t)off < sizeof(info))
        snprintf(info + off, sizeof(info) - (size_t)off,
                 "Payload-Oxum: 0.0\n");
    if(sftp_write_file(sftp, info_path, info, err, errlen) != 0) {
        rc = -1;
        goto out;
    }

out:
    free(data_path);
    free(bagit_path);
    free(info_path);
    return rc;
}

int snapshot_ensure_base(LIBSSH2_SFTP *sftp, const char *base_path,
                         char *err, size_t errlen)
{
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    if(libssh2_sftp_stat(sftp, base_path, &attrs) == 0)
        return 0;

    size_t blen = strlen(base_path);
    while(blen > 1 && base_path[blen - 1] == '/')
        blen--;
    char *base_copy = malloc(blen + 1);
    if(!base_copy) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    memcpy(base_copy, base_path, blen);
    base_copy[blen] = '\0';
    if(libssh2_sftp_mkdir(sftp, base_copy,
                          LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP |
                          LIBSSH2_SFTP_S_IXGRP | LIBSSH2_SFTP_S_IROTH |
                          LIBSSH2_SFTP_S_IXOTH) != 0) {
        int rc = sftp_error(sftp, "cannot create directory",
                            base_copy, err, errlen);
        free(base_copy);
        return rc;
    }
    free(base_copy);
    return 0;
}

int snapshot_create(struct remote *r, const char *base_path,
                    const char *name, time_t when, char *err, size_t errlen)
{
    if(snapshot_ensure_base(r->sftp, base_path, err, errlen) != 0)
        return -1;
    char *bag_path = snapshot_path_join(base_path, name);
    if(!bag_path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    char date[32];
    snapshot_bagging_date(when, date, sizeof(date));
    int rc = bag_skeleton_create(r->sftp, bag_path, date, 0, NULL, NULL,
                                 err, errlen);
    free(bag_path);
    return rc;
}

int snapshot_publish(LIBSSH2_SFTP *sftp, const char *temp_path,
                     const char *final_path, char *err, size_t errlen)
{
    int rc = libssh2_sftp_rename_ex(
        sftp, temp_path, (unsigned int)strlen(temp_path),
        final_path, (unsigned int)strlen(final_path),
        LIBSSH2_SFTP_RENAME_ATOMIC | LIBSSH2_SFTP_RENAME_NATIVE);
    if(rc != 0) {
        set_err(err, errlen, "cannot rename %s to %s: SFTP error %lu",
                temp_path, final_path, libssh2_sftp_last_error(sftp));
        return -1;
    }
    return 0;
}

int snapshot_remove_tree(LIBSSH2_SFTP *sftp, const char *path,
                         char *err, size_t errlen)
{
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    if(libssh2_sftp_lstat(sftp, path, &attrs) != 0)
        return 0;

    if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
       LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
        LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(sftp, path);
        if(!dh)
            return sftp_error(sftp, "cannot open directory", path, err, errlen);
        int rc = 0;
        char name[512];
        LIBSSH2_SFTP_ATTRIBUTES entry_attrs;
        for(;;) {
            ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                                NULL, 0, &entry_attrs);
            if(n == 0)
                break;
            if(n < 0) {
                rc = sftp_error(sftp, "cannot read directory", path,
                                err, errlen);
                break;
            }
            name[sizeof(name) - 1] = '\0';
            if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                continue;
            char *child = snapshot_path_join(path, name);
            if(!child) {
                set_err(err, errlen, "out of memory");
                rc = -1;
                break;
            }
            if(snapshot_remove_tree(sftp, child, err, errlen) != 0)
                rc = -1;
            free(child);
            if(rc != 0)
                break;
        }
        libssh2_sftp_closedir(dh);
        if(rc != 0)
            return rc;
        if(libssh2_sftp_rmdir_ex(sftp, path, (unsigned int)strlen(path)) != 0)
            return sftp_error(sftp, "cannot remove directory", path,
                              err, errlen);
        return 0;
    }

    if(libssh2_sftp_unlink_ex(sftp, path, (unsigned int)strlen(path)) != 0)
        return sftp_error(sftp, "cannot remove", path, err, errlen);
    return 0;
}

int snapshot_ref_is_valid(const char *name)
{
    if(!name || !*name || strlen(name) > 255 || name[0] == '.')
        return 0;
    for(const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if(!isalnum(c) && c != '.' && c != '_' && c != '-')
            return 0;
    }
    if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    return 1;
}

int snapshot_name_is_valid(const char *name)
{
    if(strlen(name) < 10)
        return 0;
    for(int i = 0; i < 4; i++)
        if(!isdigit((unsigned char)name[i]))
            return 0;
    if(name[4] != '-' || !isdigit((unsigned char)name[5]) ||
       !isdigit((unsigned char)name[6]) || name[7] != '-' ||
       !isdigit((unsigned char)name[8]) || !isdigit((unsigned char)name[9]))
        return 0;
    return 1;
}

int snapshot_find_previous(LIBSSH2_SFTP *sftp, const char *base_path,
                           const char *current_name,
                           char *out_name, size_t outlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(sftp, base_path);
    if(!dh) {
        LIBSSH2_SFTP_ATTRIBUTES base_attrs;
        if(libssh2_sftp_stat(sftp, base_path, &base_attrs) != 0)
            return 0;
        return -1;
    }

    int found = 0;
    char best[512];
    best[0] = '\0';
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    for(;;) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &attrs);
        if(n == 0)
            break;
        if(n < 0) {
            libssh2_sftp_closedir(dh);
            return -1;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if(current_name && strcmp(name, current_name) == 0)
            continue;
        if(!snapshot_name_is_valid(name))
            continue;
        if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
           !LIBSSH2_SFTP_S_ISDIR(attrs.permissions))
            continue;
        if(!found || strcmp(name, best) > 0) {
            strncpy(best, name, sizeof(best) - 1);
            best[sizeof(best) - 1] = '\0';
            found = 1;
        }
    }
    libssh2_sftp_closedir(dh);
    if(found) {
        if(strlen(best) + 1 > outlen)
            return -1;
        strcpy(out_name, best);
    }
    return found;
}
