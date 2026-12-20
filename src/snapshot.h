#ifndef LIFESAVER_SNAPSHOT_H
#define LIFESAVER_SNAPSHOT_H

#include <stddef.h>
#include <time.h>
#include "ssh.h"

/* Format a dated snapshot directory name, e.g. "2026-12-20_153000". */
void snapshot_name(time_t when, char *buf, size_t buflen);

/* Format BagIt Bagging-Date, "YYYY-MM-DD". */
void snapshot_bagging_date(time_t when, char *buf, size_t buflen);

/* Create a BagIt skeleton (bagit.txt, bag-info.txt, data/) at bag_path via
 * SFTP. Returns 0 on success, -1 on error (err filled). */
int bag_skeleton_create(LIBSSH2_SFTP *sftp, const char *bag_path,
                        const char *bagging_date, char *err, size_t errlen);

/* Create the dated snapshot directory under base_path on the remote and
 * initialize it as a BagIt bag skeleton. Returns 0 on success, -1 on error. */
int snapshot_create(struct remote *r, const char *base_path,
                    const char *name, time_t when, char *err, size_t errlen);

#endif
