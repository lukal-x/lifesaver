#ifndef LIFESAVER_SNAPSHOT_H
#define LIFESAVER_SNAPSHOT_H
#include <stddef.h>
#include <time.h>
#include "ssh.h"
/* Format a dated snapshot directory name, e.g. "2026-12-20_153000". */
void snapshot_name(time_t when, char *buf, size_t buflen);
/* Format BagIt Bagging-Date, "YYYY-MM-DD". */
void snapshot_bagging_date(time_t when, char *buf, size_t buflen);
/* True if name looks like a dated snapshot directory name. */
int snapshot_name_is_valid(const char *name);
/* True if name is a safe snapshot reference (dated or renamed). */
int snapshot_ref_is_valid(const char *name);
/* Allocate "<base_path>/<name>" (trailing slash on base is collapsed). */
char *snapshot_path_join(const char *base_path, const char *name);
/* Create a BagIt skeleton (bagit.txt, bag-info.txt, data/) at bag_path via
 * SFTP. Returns 0 on success, -1 on error (err filled). */
int bag_skeleton_create(LIBSSH2_SFTP *sftp, const char *bag_path,
                        const char *bagging_date, int archive,
                        const char *encryption, const char *encryption_mode,
                        char *err, size_t errlen);
/* Create the dated snapshot directory under base_path on the remote and
 * initialize it as a BagIt bag skeleton. Returns 0 on success, -1 on error. */
int snapshot_create(struct remote *r, const char *base_path,
                    const char *name, time_t when, char *err, size_t errlen);
/* Find the newest existing dated snapshot directory under base_path, skipping
 * current_name. Returns 1 if found (name copied to out_name), 0 if none,
 * -1 on error. */
int snapshot_find_previous(LIBSSH2_SFTP *sftp, const char *base_path,
                           const char *current_name,
                           char *out_name, size_t outlen);
/* Ensure the destination base directory exists. */
int snapshot_ensure_base(LIBSSH2_SFTP *sftp, const char *base_path,
                         char *err, size_t errlen);
/* Atomically rename temp_path to final_path on the remote. */
int snapshot_publish(LIBSSH2_SFTP *sftp, const char *temp_path,
                     const char *final_path, char *err, size_t errlen);
/* Best-effort recursive removal of a remote tree. */
int snapshot_remove_tree(LIBSSH2_SFTP *sftp, const char *path,
                         char *err, size_t errlen);
#endif
