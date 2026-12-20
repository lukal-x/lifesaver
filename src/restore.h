#ifndef LIFESAVER_RESTORE_H
#define LIFESAVER_RESTORE_H

#include <stddef.h>
#include "ssh.h"

/* Restore the whole snapshot bag's data/ tree to local_dir over SFTP,
 * preserving file and directory permissions and timestamps.
 * Returns 0 on success, -1 on error (err filled). */
int restore_snapshot(struct remote *r, const char *base_path,
                     const char *snapshot_name, const char *local_dir,
                     char *err, size_t errlen);

/* Restore one file or subdirectory (path relative to snapshot data/) from
 * snapshot_name into local_dir, preserving its relative path and attrs.
 * Returns 0 on success, -1 on error (err filled). */
int restore_snapshot_path(struct remote *r, const char *base_path,
                          const char *snapshot_name, const char *path,
                          const char *local_dir,
                          char *err, size_t errlen);

#endif
