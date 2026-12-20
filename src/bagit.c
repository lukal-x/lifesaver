#define _POSIX_C_SOURCE 200809L

#include "bagit.h"

#include <Python.h>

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

static int download_file(LIBSSH2_SFTP *sftp, const char *remote_path,
                         const char *local_path, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *handle = libssh2_sftp_open(
        sftp, remote_path, LIBSSH2_FXF_READ, 0);
    if(!handle)
        return sftp_error(sftp, "cannot open", remote_path, err, errlen);

    FILE *fp = fopen(local_path, "wb");
    if(!fp) {
        libssh2_sftp_close(handle);
        set_err(err, errlen, "cannot create %s: %s",
                local_path, strerror(errno));
        return -1;
    }

    char buf[32768];
    int rc = 0;
    for(;;) {
        ssize_t n = libssh2_sftp_read(handle, buf, sizeof(buf));
        if(n == 0)
            break;
        if(n == LIBSSH2_ERROR_EAGAIN)
            continue;
        if(n < 0) {
            set_err(err, errlen, "cannot read %s: SFTP error %ld",
                    remote_path, (long)n);
            rc = -1;
            break;
        }
        if(fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            set_err(err, errlen, "cannot write %s: %s",
                    local_path, strerror(errno));
            rc = -1;
            break;
        }
    }
    fclose(fp);
    int close_rc = libssh2_sftp_close(handle);
    if(rc == 0 && close_rc)
        return sftp_error(sftp, "cannot close", remote_path, err, errlen);
    return rc;
}

static int upload_file(LIBSSH2_SFTP *sftp, const char *local_path,
                       const char *remote_path, char *err, size_t errlen)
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
            if(n <= 0) {
                set_err(err, errlen, "cannot write %s: SFTP error %ld",
                        remote_path, (long)n);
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
    return rc;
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

/* Mirror the actual remote bag data/ tree into the local temp bag as
 * symlinks to the local source files so bagit.py hashes exactly the payload
 * that was transferred (honoring rsync excludes and symlinks). */
static int mirror_tree(struct remote *r, const char *remote_dir,
                       const char *local_src_dir, const char *archive_local,
                       const char *dst_dir, char *err, size_t errlen)
{
    LIBSSH2_SFTP_HANDLE *dh = libssh2_sftp_opendir(r->sftp, remote_dir);
    if(!dh) {
        set_err(err, errlen, "cannot open remote %s: SFTP error %lu",
                remote_dir, libssh2_sftp_last_error(r->sftp));
        return -1;
    }
    int rc = 0;
    char name[512];
    LIBSSH2_SFTP_ATTRIBUTES rdattrs;
    while(rc == 0) {
        ssize_t n = libssh2_sftp_readdir_ex(dh, name, sizeof(name),
                                            NULL, 0, &rdattrs);
        if(n == 0)
            break;
        if(n < 0) {
            set_err(err, errlen, "cannot read remote %s: SFTP error %ld",
                    remote_dir, (long)n);
            rc = -1;
            break;
        }
        name[sizeof(name) - 1] = '\0';
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        char *remote_child = path_join(remote_dir, name);
        char *src = path_join(local_src_dir, name);
        char *dst = path_join(dst_dir, name);
        if(!remote_child || !src || !dst) {
            free(remote_child);
            free(src);
            free(dst);
            set_err(err, errlen, "out of memory");
            rc = -1;
            break;
        }
        LIBSSH2_SFTP_ATTRIBUTES attrs;
        memset(&attrs, 0, sizeof(attrs));
        if(libssh2_sftp_lstat(r->sftp, remote_child, &attrs) != 0) {
            set_err(err, errlen, "cannot stat remote %s: SFTP error %lu",
                    remote_child, libssh2_sftp_last_error(r->sftp));
            rc = -1;
        }
        else if((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            if(mkdir(dst, 0700) != 0) {
                set_err(err, errlen, "cannot create %s: %s",
                        dst, strerror(errno));
                rc = -1;
            }
            else
                rc = mirror_tree(r, remote_child, src, archive_local,
                                 dst, err, errlen);
        }
        else {
            const char *target = src;
            if(archive_local &&
               (strcmp(name, "archive.tar.zst") == 0 ||
                strcmp(name, "archive.tar.zst.gpg") == 0))
                target = archive_local;
            if(symlink(target, dst) != 0) {
                set_err(err, errlen, "cannot symlink %s: %s",
                        dst, strerror(errno));
                rc = -1;
            }
        }
        free(remote_child);
        free(src);
        free(dst);
    }
    libssh2_sftp_closedir(dh);
    return rc;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static char *find_vendor_bagit(void)
{
    char cwd[4096];
    if(!getcwd(cwd, sizeof(cwd)))
        return NULL;

    if(file_exists("vendor/bagit")) {
        size_t len = strlen(cwd) + 1 + strlen("vendor/bagit") + 1;
        char *out = malloc(len);
        if(out)
            snprintf(out, len, "%s/vendor/bagit", cwd);
        return out;
    }

    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if(n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if(slash) {
            *slash = '\0';
            const char *rels[] = { "../vendor/bagit", "vendor/bagit" };
            for(size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
                size_t len = strlen(exe) + 1 + strlen(rels[i]) + 1;
                char *cand = malloc(len);
                if(!cand)
                    return NULL;
                snprintf(cand, len, "%s/%s", exe, rels[i]);
                if(file_exists(cand))
                    return cand;
                free(cand);
            }
        }
    }
    return NULL;
}

static void set_py_error(char *err, size_t errlen)
{
    PyObject *ptype = NULL, *pvalue = NULL, *ptb = NULL;
    PyErr_Fetch(&ptype, &pvalue, &ptb);
    PyErr_NormalizeException(&ptype, &pvalue, &ptb);
    PyObject *str = pvalue ? PyObject_Str(pvalue) : NULL;
    const char *msg = NULL;
    if(str)
        msg = PyUnicode_AsUTF8(str);
    set_err(err, errlen, "bagit: %s", msg ? msg : "Python error");
    Py_XDECREF(str);
    Py_XDECREF(ptype);
    Py_XDECREF(pvalue);
    Py_XDECREF(ptb);
}

int bagit_write_manifests(struct remote *r, const char *bag_path,
                          const char *local_source,
                          const char *archive_local,
                          char *err, size_t errlen)
{
    int rc = -1;
    char *tmpdir = NULL;
    char *abs_source = NULL;
    char *vendor_dir = NULL;
    char *tmp_data = NULL;
    int py_ready = 0;

    const char *tmpbase = getenv("TMPDIR");
    if(!tmpbase || !*tmpbase)
        tmpbase = "/tmp";
    size_t tlen = strlen(tmpbase) + strlen("/lifesaver-bagit-XXXXXX") + 1;
    char *tmpl = malloc(tlen);
    char *tmp_alloc = tmpl;
    if(!tmpl) {
        set_err(err, errlen, "out of memory");
        goto out;
    }
    snprintf(tmpl, tlen, "%s/lifesaver-bagit-XXXXXX", tmpbase);
    tmpdir = mkdtemp(tmpl);
    if(!tmpdir) {
        set_err(err, errlen, "cannot create temporary directory: %s",
                strerror(errno));
        goto out;
    }

    if(local_source[0] == '/')
        abs_source = strdup(local_source);
    else {
        char cwd[4096];
        if(!getcwd(cwd, sizeof(cwd))) {
            set_err(err, errlen, "cannot get cwd: %s", strerror(errno));
            goto out;
        }
        abs_source = path_join(cwd, local_source);
    }
    if(!abs_source) {
        set_err(err, errlen, "out of memory");
        goto out;
    }

    char *remote_bagit = path_join(bag_path, "bagit.txt");
    char *remote_info = path_join(bag_path, "bag-info.txt");
    char *local_bagit = path_join(tmpdir, "bagit.txt");
    char *local_info = path_join(tmpdir, "bag-info.txt");
    if(!remote_bagit || !remote_info || !local_bagit || !local_info) {
        set_err(err, errlen, "out of memory");
        free(remote_bagit);
        free(remote_info);
        free(local_bagit);
        free(local_info);
        goto out;
    }
    int dl1 = download_file(r->sftp, remote_bagit, local_bagit, err, errlen);
    int dl2 = dl1 == 0
                ? download_file(r->sftp, remote_info, local_info, err, errlen)
                : -1;
    free(remote_bagit);
    free(remote_info);
    free(local_bagit);
    free(local_info);
    if(dl2 != 0)
        goto out;

    tmp_data = path_join(tmpdir, "data");
    if(!tmp_data) {
        set_err(err, errlen, "out of memory");
        goto out;
    }
    if(mkdir(tmp_data, 0700) != 0) {
        set_err(err, errlen, "cannot create %s: %s",
                tmp_data, strerror(errno));
        goto out;
    }
    char *remote_data = path_join(bag_path, "data");
    if(!remote_data) {
        set_err(err, errlen, "out of memory");
        goto out;
    }
    int mirror_rc = mirror_tree(r, remote_data, abs_source, archive_local,
                                tmp_data, err, errlen);
    free(remote_data);
    if(mirror_rc != 0)
        goto out;

    vendor_dir = find_vendor_bagit();
    if(!vendor_dir) {
        set_err(err, errlen, "cannot locate vendor/bagit/bagit.py");
        goto out;
    }

    static const char *script =
        "import importlib.metadata, os, sys\n"
        "_orig_version = importlib.metadata.version\n"
        "def _compat_version(name):\n"
        "    try:\n"
        "        return _orig_version(name)\n"
        "    except Exception:\n"
        "        return '0.0.dev0'\n"
        "importlib.metadata.version = _compat_version\n"
        "sys.path.insert(0, VENDOR_DIR)\n"
        "import bagit\n"
        "os.chdir(BAG_DIR)\n"
        "total_bytes, total_files = bagit.make_manifests(\n"
        "    'data', 1, algorithms=['sha256'], encoding='utf-8')\n"
        "if not os.path.exists('manifest-sha256.txt'):\n"
        "    open('manifest-sha256.txt', 'w').close()\n"
        "info = bagit._load_tag_file('bag-info.txt')\n"
        "info.pop('Lifesaver-Incomplete', None)\n"
        "info['Payload-Oxum'] = '%d.%d' % (total_bytes, total_files)\n"
        "bagit._make_tag_file('bag-info.txt', info)\n"
        "bagit._make_tagmanifest_file('sha256', BAG_DIR, encoding='utf-8')\n";

    Py_Initialize();
    py_ready = 1;

    PyObject *globals = PyDict_New();
    PyObject *builtins = PyEval_GetBuiltins();
    if(!globals || !builtins) {
        set_py_error(err, errlen);
        Py_XDECREF(globals);
        goto out;
    }
    PyDict_SetItemString(globals, "__builtins__", builtins);
    PyObject *v = PyUnicode_FromString(vendor_dir);
    PyObject *b = PyUnicode_FromString(tmpdir);
    if(!v || !b) {
        set_py_error(err, errlen);
        Py_XDECREF(v);
        Py_XDECREF(b);
        Py_DECREF(globals);
        goto out;
    }
    PyDict_SetItemString(globals, "VENDOR_DIR", v);
    PyDict_SetItemString(globals, "BAG_DIR", b);
    Py_DECREF(v);
    Py_DECREF(b);

    PyObject *res = PyRun_String(script, Py_file_input, globals, globals);
    if(!res)
        set_py_error(err, errlen);
    Py_XDECREF(res);
    Py_DECREF(globals);
    if(!res)
        goto out;

    if(Py_FinalizeEx() < 0) {
        set_err(err, errlen, "bagit: Python finalization failed");
        py_ready = 0;
        goto out;
    }
    py_ready = 0;

    static const char *files[] = {
        "bag-info.txt", "manifest-sha256.txt", "tagmanifest-sha256.txt"
    };
    for(size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char *local = path_join(tmpdir, files[i]);
        char *remote = path_join(bag_path, files[i]);
        if(!local || !remote) {
            free(local);
            free(remote);
            set_err(err, errlen, "out of memory");
            goto out;
        }
        int urc = upload_file(r->sftp, local, remote, err, errlen);
        free(local);
        free(remote);
        if(urc != 0)
            goto out;
    }

    rc = 0;

out:
    if(py_ready)
        Py_FinalizeEx();
    if(tmpdir)
        rm_rf(tmpdir);
    free(tmp_alloc);
    free(abs_source);
    free(vendor_dir);
    free(tmp_data);
    return rc;
}
