#ifndef LIFESAVER_DIFF_H
#define LIFESAVER_DIFF_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

/* Compare manifest-sha256.txt of two remote snapshots and print added,
 * removed and changed payload paths. Returns 0 on success, -1 on error. */
int diff_snapshots(struct remote *r, const char *base_path,
                   const char *snap_old, const char *snap_new,
                   FILE *out, char *err, size_t errlen);

/* Compare local source directory against a remote snapshot manifest.
 * For this view source is the new state and the snapshot is the old state;
 * prints added, removed and changed payload paths. Returns 0 or -1. */
int diff_source_snapshot(struct remote *r, const char *base_path,
                         const char *snapshot_name, const char *local_dir,
                         FILE *out, char *err, size_t errlen);

#endif
