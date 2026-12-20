#ifndef LIFESAVER_ARCHIVE_H
#define LIFESAVER_ARCHIVE_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"
#include "transfer.h"

/* Name of the single payload file inside an archive bag's data/. */
#define LIFESAVER_ARCHIVE_NAME "archive.tar.zst"

/* Build a tar.zst of local_root at out_path using tar --zstd. */
int archive_create(const char *local_root, const char *out_path,
                   const struct transfer_filters *filters,
                   unsigned long long *size_out, char *err, size_t errlen);

/* Upload the local tar.zst into bag_path/data/archive.tar.zst. */
int archive_upload(struct remote *r, const char *local_path,
                   const char *bag_path, char *err, size_t errlen);

/* Return 1 in *is_archive if bag-info.txt marks the bag as archive format. */
int archive_detect(struct remote *r, const char *bag_path, int *is_archive,
                   char *err, size_t errlen);

/* List files inside an archive bag's tar.zst (relative paths, sorted). */
int archive_list_snapshot(struct remote *r, const char *bag_path, FILE *out,
                          char *err, size_t errlen);

/* Restore whole archive bag to local_dir, or one relative member/subtree. */
int archive_restore_whole(struct remote *r, const char *bag_path,
                          const char *local_dir, char *err, size_t errlen);
int archive_restore_path(struct remote *r, const char *bag_path,
                         const char *rel_path, const char *local_dir,
                         char *err, size_t errlen);

#endif
