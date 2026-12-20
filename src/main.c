#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "bagit.h"
#include "archive.h"
#include "cleanup.h"
#include "config.h"
#include "diff.h"
#include "export.h"
#include "inspect.h"
#include "lock.h"
#include "log.h"
#include "prune.h"
#include "restore.h"
#include "snapshot.h"
#include "snapops.h"
#include "ssh.h"
#include "transfer.h"
#include "verify.h"

static int usage(void)
{
    fprintf(stderr,
            "usage:\n"
            "  lifesaver backup  [--dry-run] [--archive [--encrypt-key KEY]... | --encrypt] [--exclude PAT]... [--exclude-from FILE] [--bwlimit KB/s] <dir> <user@host:path>\n"
            "  lifesaver restore <user@host:path> <snapshot> <dir>\n"
            "  lifesaver restore <user@host:path> <snapshot> <path> <dir>\n"
            "  lifesaver list    <user@host:path> [snapshot]\n"
            "  lifesaver export-tar <user@host:path> <snapshot> <file|-> [path...]\n"
            "  lifesaver diff    <user@host:path> <snap1> <snap2>\n"
            "  lifesaver diff    <dir> <user@host:path> <snapshot>\n"
            "  lifesaver prune   <user@host:path> [--keep N | --strategy STR] [--dry-run]\n"
            "  lifesaver delete  <user@host:path> <snapshot> [--dry-run] [--force]\n"
            "  lifesaver rename  <user@host:path> <snapshot> <new-snapshot>\n"
            "  lifesaver [-c FILE] jobs              list configured backup jobs\n"
            "  lifesaver [-c FILE] configtest        validate config file\n"
            "  lifesaver verify  <user@host:path> <snapshot>\n");
    return 2;
}

static int parse_or_report(const char *spec, struct dest *d)
{
    char err[512];
    if(dest_parse(spec, d, err, sizeof(err)) != 0) {
        fprintf(stderr, "lifesaver: %s\n", err);
        return -1;
    }
    return 0;
}

static int parse_keep_value(const char *s, unsigned long *out)
{
    if(!s || !*s)
        return -1;
    for(const char *p = s; *p; p++)
        if(*p < '0' || *p > '9')
            return -1;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if(!end || *end)
        return -1;
    *out = v;
    return 0;
}

static struct job *job_find(struct config *cfg, const char *name)
{
    for(size_t i = 0; i < cfg->job_count; i++)
        if(cfg->jobs[i].name && strcmp(cfg->jobs[i].name, name) == 0)
            return &cfg->jobs[i];
    return NULL;
}

static int job_find_cfg(const char *config_path, const char *name,
                        struct config *cfg, struct job **job)
{
    char cerr[256];
    *job = NULL;
    if(config_load(config_path, cfg, cerr, sizeof(cerr)) != 0)
        return -1;
    *job = job_find(cfg, name);
    if(!*job) {
        fprintf(stderr, "lifesaver: unknown job: %s\n", name);
        config_free(cfg);
        memset(cfg, 0, sizeof(*cfg));
        return -1;
    }
    return 0;
}

static int resolve_dest_spec(const char *config_path, const char *arg,
                             char *out, size_t outlen)
{
    struct dest tmp;
    char derr[256];
    if(dest_parse(arg, &tmp, derr, sizeof(derr)) == 0) {
        dest_free(&tmp);
        if(strlen(arg) + 1 > outlen)
            return -1;
        strcpy(out, arg);
        return 0;
    }
    struct config cfg;
    struct job *job = NULL;
    if(job_find_cfg(config_path, arg, &cfg, &job) != 0)
        return -1;
    if(strlen(job->destination) + 1 > outlen) {
        fprintf(stderr, "lifesaver: destination too long\n");
        config_free(&cfg);
        return -1;
    }
    strcpy(out, job->destination);
    config_free(&cfg);
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    const char *config_path = getenv("LIFESAVER_CONFIG");
    if(!config_path || !*config_path)
        config_path = "/etc/lifesaver.conf";
    const char *log_dir_opt = NULL;
    int log_to_dest_opt = 0;
    char *clean_argv[256];
    int clean_argc = 0;
    if(argc > 256)
        return usage();
    clean_argv[clean_argc++] = argv[0];
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if(i + 1 >= argc)
                return usage();
            config_path = argv[++i];
        }
        else if(strncmp(argv[i], "--config=", 9) == 0) {
            config_path = argv[i] + 9;
        }
        else if(strcmp(argv[i], "--log-dir") == 0) {
            if(i + 1 >= argc)
                return usage();
            log_dir_opt = argv[++i];
        }
        else if(strncmp(argv[i], "--log-dir=", 10) == 0) {
            log_dir_opt = argv[i] + 10;
        }
        else if(strcmp(argv[i], "--log-to-destination") == 0) {
            log_to_dest_opt = 1;
        }
        else {
            if(clean_argc >= 256)
                return usage();
            clean_argv[clean_argc++] = argv[i];
        }
    }
    argv = clean_argv;
    argc = clean_argc;

    if(argc < 2)
        return usage();

    if(strcmp(argv[1], "configtest") == 0) {
        if(argc == 3)
            config_path = argv[2];
        else if(argc != 2)
            return usage();
        struct config cfg;
        char cerr[256];
        if(config_load(config_path, &cfg, cerr, sizeof(cerr)) != 0)
            return 1;
        printf("Syntax OK\n");
        config_free(&cfg);
        return 0;
    }
    if(strcmp(argv[1], "jobs") == 0) {
        if(argc == 3)
            config_path = argv[2];
        else if(argc != 2)
            return usage();
        struct config cfg;
        char cerr[256];
        if(config_load(config_path, &cfg, cerr, sizeof(cerr)) != 0)
            return 1;
        for(size_t i = 0; i < cfg.job_count; i++) {
            struct job *j = &cfg.jobs[i];
            printf("%s\t%s\t%s", j->name, j->source ? j->source : "",
                   j->destination ? j->destination : "");
            if(j->archive)
                printf("\tarchive");
            if(j->encrypt)
                printf("\tencrypt");
            for(size_t k = 0; k < j->exclude_count; k++)
                printf("\texclude=%s", j->excludes[k]);
            for(size_t k = 0; k < j->exclude_from_count; k++)
                printf("\texclude_from=%s", j->exclude_from[k]);
            for(size_t k = 0; k < j->encrypt_key_count; k++)
                printf("\tencrypt_key=%s", j->encrypt_keys[k]);
            if(j->has_keep)
                printf("\tkeep=%lu", j->keep);
            if(j->strategy)
                printf("\tstrategy=%s", j->strategy);
            if(j->bwlimit)
                printf("\tbwlimit=%s", j->bwlimit);
            putchar('\n');
        }
        config_free(&cfg);
        return 0;
    }

    if(strcmp(argv[1], "backup") == 0) {
        int dry_run = 0;
        int archive_mode = 0;
        const char *src_arg = NULL;
        const char *dest_arg = NULL;
        const char *exclude_list[64];
        size_t n_exclude = 0;
        const char *exclude_from_list[64];
        size_t n_exclude_from = 0;
        const char *bwlimit = NULL;
        const char *encrypt_keys[64];
        size_t n_encrypt_keys = 0;
        int encrypt_flag = 0;
        for(int i = 2; i < argc; i++) {
            if(strcmp(argv[i], "--dry-run") == 0 ||
               strcmp(argv[i], "-n") == 0)
                dry_run = 1;
            else if(strcmp(argv[i], "--archive") == 0 ||
                    strcmp(argv[i], "--archive-bag") == 0)
                archive_mode = 1;
            else if(strcmp(argv[i], "--exclude") == 0) {
                if(i + 1 >= argc || n_exclude >= 64)
                    return usage();
                exclude_list[n_exclude++] = argv[++i];
            }
            else if(strncmp(argv[i], "--exclude=", 10) == 0) {
                if(n_exclude >= 64)
                    return usage();
                exclude_list[n_exclude++] = argv[i] + 10;
            }
            else if(strcmp(argv[i], "--exclude-from") == 0) {
                if(i + 1 >= argc || n_exclude_from >= 64)
                    return usage();
                exclude_from_list[n_exclude_from++] = argv[++i];
            }
            else if(strncmp(argv[i], "--exclude-from=", 15) == 0) {
                if(n_exclude_from >= 64)
                    return usage();
                exclude_from_list[n_exclude_from++] = argv[i] + 15;
            }
            else if(strcmp(argv[i], "--bwlimit") == 0) {
                if(i + 1 >= argc)
                    return usage();
                bwlimit = argv[++i];
            }
            else if(strncmp(argv[i], "--bwlimit=", 10) == 0) {
                bwlimit = argv[i] + 10;
            }
            else if(strcmp(argv[i], "--encrypt") == 0) {
                encrypt_flag = 1;
            }
            else if(strcmp(argv[i], "--encrypt-key") == 0 ||
                    strcmp(argv[i], "--encrypt-to") == 0) {
                if(i + 1 >= argc || n_encrypt_keys >= 64)
                    return usage();
                encrypt_keys[n_encrypt_keys++] = argv[++i];
            }
            else if(strncmp(argv[i], "--encrypt-key=", 14) == 0) {
                if(n_encrypt_keys >= 64)
                    return usage();
                encrypt_keys[n_encrypt_keys++] = argv[i] + 14;
            }
            else if(strncmp(argv[i], "--encrypt-to=", 13) == 0) {
                if(n_encrypt_keys >= 64)
                    return usage();
                encrypt_keys[n_encrypt_keys++] = argv[i] + 13;
            }
            else if(!src_arg)
                src_arg = argv[i];
            else if(!dest_arg)
                dest_arg = argv[i];
            else
                return usage();
        }
        struct config jcfg;
        int cfg_loaded = 0;
        const char *job_name = NULL;
        if(src_arg && !dest_arg) {
            char cerr[256];
            if(config_load(config_path, &jcfg, cerr, sizeof(cerr)) != 0)
                return 1;
            cfg_loaded = 1;
            struct job *jb = job_find(&jcfg, src_arg);
            if(!jb) {
                fprintf(stderr, "lifesaver: unknown job: %s\n", src_arg);
                config_free(&jcfg);
                return 1;
            }
            job_name = src_arg;
            src_arg = jb->source;
            dest_arg = jb->destination;
            if(jb->archive)
                archive_mode = 1;
            if(!bwlimit && jb->bwlimit)
                bwlimit = jb->bwlimit;
            if(jb->encrypt)
                encrypt_flag = 1;
            for(size_t k = 0; k < jb->encrypt_key_count; k++) {
                if(n_encrypt_keys >= 64)
                    return usage();
                encrypt_keys[n_encrypt_keys++] = jb->encrypt_keys[k];
            }
            for(size_t k = 0; k < jb->exclude_count; k++) {
                if(n_exclude >= 64)
                    return usage();
                exclude_list[n_exclude++] = jb->excludes[k];
            }
            for(size_t k = 0; k < jb->exclude_from_count; k++) {
                if(n_exclude_from >= 64)
                    return usage();
                exclude_from_list[n_exclude_from++] = jb->exclude_from[k];
            }
        }
        if(!src_arg || !dest_arg) {
            if(cfg_loaded)
                config_free(&jcfg);
            return usage();
        }
        if(bwlimit && !*bwlimit) {
            fprintf(stderr, "lifesaver: invalid --bwlimit value\n");
            return 2;
        }
        int want_encrypt = (n_encrypt_keys > 0) || encrypt_flag;
        if(want_encrypt && !archive_mode) {
            fprintf(stderr, "lifesaver: encryption requires --archive\n");
            if(cfg_loaded)
                config_free(&jcfg);
            return 2;
        }
        const char *encryption_tag = NULL;
        const char *encryption_mode = NULL;
        int encrypt_symmetric = 0;
        if(archive_mode && want_encrypt) {
            encryption_tag = "gpg";
            if(n_encrypt_keys > 0)
                encryption_mode = "public";
            else {
                encryption_mode = "symmetric";
                encrypt_symmetric = 1;
            }
        }
        struct transfer_filters filters = {
            .exclude = exclude_list,
            .exclude_count = n_exclude,
            .exclude_from = exclude_from_list,
            .exclude_from_count = n_exclude_from,
            .bwlimit = bwlimit,
        };
        struct dest d;
        if(parse_or_report(dest_arg, &d) != 0) {
            if(cfg_loaded)
                config_free(&jcfg);
            return 2;
        }
        char err[512];
        struct runlog rlog;
        memset(&rlog, 0, sizeof(rlog));
        char mode[48];
        snprintf(mode, sizeof(mode), "%s%s",
                 archive_mode ? "archive" : "plain",
                 dry_run ? "-dry-run" : "");
        if(runlog_start(&rlog, log_dir_opt, log_to_dest_opt, job_name,
                        src_arg, dest_arg, d.path, mode,
                        err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            if(cfg_loaded)
                config_free(&jcfg);
            return 1;
        }
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            runlog_finish(&rlog, 0, NULL, NULL, err);
            dest_free(&d);
            if(cfg_loaded)
                config_free(&jcfg);
            return 1;
        }
        if(dry_run) {
            if(archive_mode) {
                if(filters.bwlimit)
                    fprintf(stdout, "bwlimit  %s KB/s\n", filters.bwlimit);
                fprintf(stdout, "transfer  %s\n",
                        want_encrypt ? LIFESAVER_ARCHIVE_ENC_NAME
                                     : LIFESAVER_ARCHIVE_NAME);
                runlog_finish(&rlog, 1, &r, "dry-run=true", NULL);
                remote_close(&r);
                dest_free(&d);
                if(cfg_loaded)
                    config_free(&jcfg);
                return 0;
            }
            char prev_name[512];
            int has_prev = snapshot_find_previous(r.sftp, d.path, NULL,
                                                  prev_name,
                                                  sizeof(prev_name));
            if(has_prev < 0) {
                fprintf(stderr, "lifesaver: cannot list destination %s\n",
                        d.path);
                runlog_finish(&rlog, 0, &r, "dry-run=true",
                              "cannot list destination");
                remote_close(&r);
                dest_free(&d);
                if(cfg_loaded)
                    config_free(&jcfg);
                return 1;
            }
            char *prev_path = has_prev > 0
                                ? snapshot_path_join(d.path, prev_name)
                                : NULL;
            if(has_prev > 0 && !prev_path) {
                fprintf(stderr, "lifesaver: out of memory\n");
                runlog_finish(&rlog, 0, &r, "dry-run=true", "out of memory");
                remote_close(&r);
                dest_free(&d);
                if(cfg_loaded)
                    config_free(&jcfg);
                return 1;
            }
            int rc = transfer_preview(&r, &d, src_arg, d.path, prev_path,
                                      &filters, stdout, err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
            free(prev_path);
            runlog_finish(&rlog, rc == 0, &r, "dry-run=true",
                          rc == 0 ? NULL : (err[0] ? err : "dry-run failed"));
            remote_close(&r);
            dest_free(&d);
            if(cfg_loaded)
                config_free(&jcfg);
            return rc == 0 ? 0 : 1;
        }

        time_t now = time(NULL);
        char name[64];
        snapshot_name(now, name, sizeof(name));
        char tmp_name[128];
        snprintf(tmp_name, sizeof(tmp_name), ".tmp-%s-%ld",
                 name, (long)getpid());
        char *bag_path = snapshot_path_join(d.path, name);
        char *tmp_path = snapshot_path_join(d.path, tmp_name);
        if(!bag_path || !tmp_path) {
            fprintf(stderr, "lifesaver: out of memory\n");
            free(bag_path);
            free(tmp_path);
            runlog_finish(&rlog, 0, &r, NULL, "out of memory");
            remote_close(&r);
            dest_free(&d);
            if(cfg_loaded)
                config_free(&jcfg);
            return 1;
        }

        int rc = snapshot_ensure_base(r.sftp, d.path, err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        struct dest_lock lock = {0};
        int locked = 0;
        if(rc == 0) {
            if(lock_acquire(&r, d.path, &lock, err, sizeof(err)) != 0) {
                fprintf(stderr, "lifesaver: %s\n", err);
                rc = -1;
            }
            else
                locked = 1;
        }
        char resume_name[512] = "";
        if(rc == 0) {
            rc = cleanup_stale_temps(&r, d.path, !archive_mode,
                                     resume_name, sizeof(resume_name),
                                     err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
            else if(resume_name[0]) {
                char *resume_path = snapshot_path_join(d.path, resume_name);
                if(!resume_path) {
                    fprintf(stderr, "lifesaver: out of memory\n");
                    rc = -1;
                }
                else {
                    free(tmp_path);
                    tmp_path = resume_path;
                }
            }
        }
        int resumed = resume_name[0] != '\0';
        int keep_temp = resumed;

        char prev_name[512];
        int has_prev = 0;
        if(rc == 0) {
            has_prev = snapshot_find_previous(r.sftp, d.path, name,
                                              prev_name, sizeof(prev_name));
            if(has_prev < 0) {
                fprintf(stderr, "lifesaver: cannot list destination %s\n",
                        d.path);
                rc = -1;
            }
        }
        char *prev_path = NULL;
        if(has_prev > 0)
            prev_path = snapshot_path_join(d.path, prev_name);
        if(has_prev > 0 && !prev_path) {
            fprintf(stderr, "lifesaver: out of memory\n");
            rc = -1;
        }

        char date[32];
        snapshot_bagging_date(now, date, sizeof(date));
        if(rc == 0 && !resumed) {
            rc = bag_skeleton_create(r.sftp, tmp_path, date, archive_mode,
                                     encryption_tag, encryption_mode,
                                     err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }

        if(rc == 0 && resumed && !archive_mode) {
            rc = promote_rsync_temp_files(&r, tmp_path, src_arg,
                                          err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }

        struct transfer_stats stats;
        memset(&stats, 0, sizeof(stats));
        char *local_plain = NULL;
        char *local_archive = NULL;
        if(rc == 0 && archive_mode) {
            const char *tmpbase = getenv("TMPDIR");
            if(!tmpbase || !*tmpbase)
                tmpbase = "/tmp";
            size_t tlen = strlen(tmpbase) +
                          strlen("/lifesaver-archive-XXXXXX") + 1;
            local_plain = malloc(tlen);
            if(!local_plain) {
                fprintf(stderr, "lifesaver: out of memory\n");
                rc = -1;
            }
            else {
                snprintf(local_plain, tlen,
                         "%s/lifesaver-archive-XXXXXX", tmpbase);
                int fd = mkstemp(local_plain);
                if(fd < 0) {
                    fprintf(stderr,
                            "lifesaver: cannot create temporary archive: %s\n",
                            strerror(errno));
                    free(local_plain);
                    local_plain = NULL;
                    rc = -1;
                }
                else
                    close(fd);
            }
            unsigned long long asize = 0;
            if(rc == 0) {
                rc = archive_create(src_arg, local_plain, &filters,
                                    &asize, err, sizeof(err));
                if(rc != 0)
                    fprintf(stderr, "lifesaver: %s\n", err);
            }
            if(rc == 0 && want_encrypt) {
                local_archive = malloc(tlen);
                if(!local_archive) {
                    fprintf(stderr, "lifesaver: out of memory\n");
                    rc = -1;
                }
                else {
                    snprintf(local_archive, tlen,
                             "%s/lifesaver-archive-XXXXXX", tmpbase);
                    int fd = mkstemp(local_archive);
                    if(fd < 0) {
                        fprintf(stderr,
                                "lifesaver: cannot create temporary archive: "
                                "%s\n", strerror(errno));
                        free(local_archive);
                        local_archive = NULL;
                        rc = -1;
                    }
                    else
                        close(fd);
                }
                if(rc == 0) {
                    rc = archive_encrypt_file(local_plain, local_archive,
                                              encrypt_keys, n_encrypt_keys,
                                              encrypt_symmetric,
                                              err, sizeof(err));
                    if(rc != 0)
                        fprintf(stderr, "lifesaver: %s\n", err);
                }
                unlink(local_plain);
                free(local_plain);
                local_plain = NULL;
                if(rc == 0) {
                    struct stat ast;
                    if(stat(local_archive, &ast) != 0)
                        asize = 0;
                    else
                        asize = (unsigned long long)ast.st_size;
                }
            }
            else if(rc == 0) {
                local_archive = local_plain;
                local_plain = NULL;
            }
            if(rc == 0) {
                rc = archive_upload(&r, local_archive, tmp_path,
                                    want_encrypt, err, sizeof(err));
                if(rc != 0)
                    fprintf(stderr, "lifesaver: %s\n", err);
            }
            if(rc == 0) {
                stats.files = 1;
                stats.transferred = 1;
                stats.hardlinked = 0;
                stats.bytes = asize;
            }
        }
        if(rc == 0 && !archive_mode) {
            rc = transfer_tree(&r, &d, src_arg, tmp_path, prev_path,
                               &filters, &stats, err, sizeof(err));
            if(rc != 0) {
                fprintf(stderr, "lifesaver: %s\n", err);
                keep_temp = 1;
            }
        }
        if(rc == 0) {
            rc = bagit_write_manifests(&r, tmp_path, src_arg,
                                       archive_mode ? local_archive : NULL,
                                       err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }
        if(rc == 0) {
            rc = snapshot_publish(r.sftp, tmp_path, bag_path,
                                  err, sizeof(err));
            if(rc != 0)
                fprintf(stderr, "lifesaver: %s\n", err);
        }
        if(rc != 0) {
            if(!keep_temp) {
                char ignore[256];
                snapshot_remove_tree(r.sftp, tmp_path, ignore, sizeof(ignore));
            }
        }
        else {
            fprintf(stderr,
                    "lifesaver: created snapshot bag %s "
                    "(%lu files, %lu transferred, %lu hardlinked, %llu bytes)\n",
                    bag_path, stats.files, stats.transferred,
                    stats.hardlinked, stats.bytes);
        }

        if(locked)
            lock_release(&r, &lock);
        if(local_plain) {
            unlink(local_plain);
            free(local_plain);
        }
        if(local_archive) {
            unlink(local_archive);
            free(local_archive);
        }
        if(rc == 0) {
            char detail[1024];
            snprintf(detail, sizeof(detail),
                     "snapshot=%s files=%lu transferred=%lu hardlinked=%lu bytes=%llu",
                     bag_path, stats.files, stats.transferred,
                     stats.hardlinked, stats.bytes);
            runlog_finish(&rlog, 1, &r, detail, NULL);
        }
        else {
            runlog_finish(&rlog, 0, &r, NULL,
                          err[0] ? err : "backup failed");
        }
        free(bag_path);
        free(tmp_path);
        free(prev_path);
        remote_close(&r);
        dest_free(&d);
        if(cfg_loaded)
            config_free(&jcfg);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "list") == 0) {
        if(argc != 3 && argc != 4)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, argv[2], dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc;
        if(argc == 3)
            rc = snapshots_print(&r, d.path, stdout, err, sizeof(err));
        else
            rc = snapshot_files_print(&r, d.path, argv[3], stdout,
                                      err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "restore") == 0) {
        if(argc != 5 && argc != 6)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, argv[2], dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc;
        if(argc == 5)
            rc = restore_snapshot(&r, d.path, argv[3], argv[4],
                                  err, sizeof(err));
        else
            rc = restore_snapshot_path(&r, d.path, argv[3], argv[4],
                                       argv[5], err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "diff") == 0) {
        if(argc != 4 && argc != 5)
            return usage();
        char dest_spec[4096];
        char source_spec[4096];
        const char *source_dir = NULL;
        const char *snap_name = NULL;
        int snapshot_pair = 0;
        if(argc == 4) {
            struct config cfg;
            struct job *jb = NULL;
            if(job_find_cfg(config_path, argv[2], &cfg, &jb) != 0)
                return 1;
            if(strlen(jb->destination) + 1 > sizeof(dest_spec) ||
               strlen(jb->source) + 1 > sizeof(source_spec)) {
                fprintf(stderr, "lifesaver: job path too long\n");
                config_free(&cfg);
                return 1;
            }
            strcpy(dest_spec, jb->destination);
            strcpy(source_spec, jb->source);
            config_free(&cfg);
            source_dir = source_spec;
            snap_name = argv[3];
            snapshot_pair = 0;
        }
        else {
            struct dest tmpd;
            char derr[256];
            struct stat dst;
            if(dest_parse(argv[2], &tmpd, derr, sizeof(derr)) == 0) {
                dest_free(&tmpd);
                if(strlen(argv[2]) + 1 > sizeof(dest_spec))
                    return usage();
                strcpy(dest_spec, argv[2]);
                snapshot_pair = 1;
            }
            else if(stat(argv[2], &dst) == 0 && S_ISDIR(dst.st_mode)) {
                if(strlen(argv[3]) + 1 > sizeof(dest_spec))
                    return usage();
                strcpy(dest_spec, argv[3]);
                strcpy(source_spec, argv[2]);
                source_dir = source_spec;
                snap_name = argv[4];
                snapshot_pair = 0;
            }
            else {
                struct config cfg;
                struct job *jb = NULL;
                if(job_find_cfg(config_path, argv[2], &cfg, &jb) != 0)
                    return 1;
                if(strlen(jb->destination) + 1 > sizeof(dest_spec)) {
                    fprintf(stderr, "lifesaver: job path too long\n");
                    config_free(&cfg);
                    return 1;
                }
                strcpy(dest_spec, jb->destination);
                config_free(&cfg);
                snapshot_pair = 1;
            }
        }
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc;
        if(snapshot_pair)
            rc = diff_snapshots(&r, d.path, argv[3], argv[4],
                                stdout, err, sizeof(err));
        else
            rc = diff_source_snapshot(&r, d.path, snap_name, source_dir,
                                      stdout, err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "prune") == 0) {
        int dry_run = 0;
        int keep_set = 0;
        unsigned long keep = 0;
        int strategy_set = 0;
        const char *strategy = NULL;
        const char *dest_arg = NULL;
        for(int i = 2; i < argc; i++) {
            if(strcmp(argv[i], "--dry-run") == 0 ||
               strcmp(argv[i], "-n") == 0)
                dry_run = 1;
            else if(strcmp(argv[i], "--keep") == 0) {
                if(keep_set || i + 1 >= argc)
                    return usage();
                if(parse_keep_value(argv[++i], &keep) != 0) {
                    fprintf(stderr, "lifesaver: invalid --keep value\n");
                    return 2;
                }
                keep_set = 1;
            }
            else if(strncmp(argv[i], "--keep=", 7) == 0) {
                if(keep_set || parse_keep_value(argv[i] + 7, &keep) != 0) {
                    fprintf(stderr, "lifesaver: invalid --keep value\n");
                    return 2;
                }
                keep_set = 1;
            }
            else if(strcmp(argv[i], "--strategy") == 0) {
                if(strategy_set || i + 1 >= argc)
                    return usage();
                strategy = argv[++i];
                strategy_set = 1;
            }
            else if(strncmp(argv[i], "--strategy=", 11) == 0) {
                if(strategy_set)
                    return usage();
                strategy = argv[i] + 11;
                strategy_set = 1;
            }
            else if(!dest_arg)
                dest_arg = argv[i];
            else
                return usage();
        }
        if(!dest_arg || (keep_set && strategy_set))
            return usage();
        char dest_spec[4096];
        char strategy_buf[1024];
        struct dest tmpd;
        char derr[256];
        if(dest_parse(dest_arg, &tmpd, derr, sizeof(derr)) == 0) {
            dest_free(&tmpd);
            if(strlen(dest_arg) + 1 > sizeof(dest_spec))
                return usage();
            strcpy(dest_spec, dest_arg);
        }
        else {
            struct config cfg;
            struct job *jb = NULL;
            if(job_find_cfg(config_path, dest_arg, &cfg, &jb) != 0)
                return 1;
            if(strlen(jb->destination) + 1 > sizeof(dest_spec)) {
                fprintf(stderr, "lifesaver: destination too long\n");
                config_free(&cfg);
                return 1;
            }
            strcpy(dest_spec, jb->destination);
            if(!keep_set && !strategy_set) {
                if(jb->has_keep) {
                    keep_set = 1;
                    keep = jb->keep;
                }
                else if(jb->strategy) {
                    if(strlen(jb->strategy) + 1 > sizeof(strategy_buf)) {
                        fprintf(stderr, "lifesaver: strategy too long\n");
                        config_free(&cfg);
                        return 1;
                    }
                    strcpy(strategy_buf, jb->strategy);
                    strategy = strategy_buf;
                    strategy_set = 1;
                }
            }
            config_free(&cfg);
        }
        if(!keep_set && !strategy_set) {
            strategy = "1:1 30:7 365:30";
            strategy_set = 1;
        }
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc;
        if(keep_set)
            rc = prune_snapshots(&r, d.path, keep, dry_run, stdout,
                                 err, sizeof(err));
        else
            rc = prune_snapshots_strategy(&r, d.path, strategy, dry_run,
                                          stdout, err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "export-tar") == 0) {
        if(argc < 5)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, argv[2], dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc = export_tar(&r, d.path, argv[3], argv[4],
                            &argv[5], (size_t)(argc - 5),
                            err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "delete") == 0 || strcmp(argv[1], "rm") == 0) {
        int dry_run = 0;
        int force = 0;
        const char *dest_arg = NULL;
        const char *snap_arg = NULL;
        for(int i = 2; i < argc; i++) {
            if(strcmp(argv[i], "--dry-run") == 0 ||
               strcmp(argv[i], "-n") == 0)
                dry_run = 1;
            else if(strcmp(argv[i], "--force") == 0 ||
                    strcmp(argv[i], "-f") == 0 ||
                    strcmp(argv[i], "--yes") == 0)
                force = 1;
            else if(!dest_arg)
                dest_arg = argv[i];
            else if(!snap_arg)
                snap_arg = argv[i];
            else
                return usage();
        }
        if(!dest_arg || !snap_arg)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, dest_arg, dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc = delete_snapshot(&r, d.path, snap_arg, force, dry_run,
                                 stdout, err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "rename") == 0 || strcmp(argv[1], "mv") == 0) {
        if(argc != 5)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, argv[2], dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc = rename_snapshot(&r, d.path, argv[3], argv[4],
                                 stdout, err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    if(strcmp(argv[1], "verify") == 0) {
        if(argc != 4)
            return usage();
        char dest_spec[4096];
        if(resolve_dest_spec(config_path, argv[2], dest_spec,
                             sizeof(dest_spec)) != 0)
            return 1;
        struct dest d;
        if(parse_or_report(dest_spec, &d) != 0)
            return 2;
        char err[512];
        struct remote r;
        if(remote_open(&d, &r, err, sizeof(err)) != 0) {
            fprintf(stderr, "lifesaver: %s\n", err);
            dest_free(&d);
            return 1;
        }
        int rc = verify_snapshot(&r, d.path, argv[3], stdout,
                                 err, sizeof(err));
        if(rc != 0)
            fprintf(stderr, "lifesaver: %s\n", err);
        remote_close(&r);
        dest_free(&d);
        return rc == 0 ? 0 : 1;
    }
    return usage();
}
