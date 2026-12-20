#ifndef LIFESAVER_TRANSFER_H
#define LIFESAVER_TRANSFER_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

struct transfer_stats {
    unsigned long files;
    unsigned long transferred;
    unsigned long hardlinked;
    unsigned long long bytes;
};

struct transfer_filters {
    const char *const *exclude;
    size_t exclude_count;
    const char *const *exclude_from;
    size_t exclude_from_count;
    const char *bwlimit;
};

/* Populate bag_path/data from local_root with one rsync command over ssh.
 * If prev_bag_path is non-NULL, --link-dest points at prev_bag_path/data so
 * unchanged files are hardlinked instead of transferred.
 * Returns 0 on success, -1 on error (err filled). */
int transfer_tree(struct remote *r, const struct dest *d,
                  const char *local_root, const char *bag_path,
                  const char *prev_bag_path,
                  const struct transfer_filters *filters,
                  struct transfer_stats *stats, char *err, size_t errlen);

/* Dry-run preview: run rsync --dry-run --itemize-changes (-ii) without
 * writing to the destination, printing readable transfer/hardlink/delete
 * actions to out. Returns 0 on success, -1 on error (err filled). */
int transfer_preview(struct remote *r, const struct dest *d,
                     const char *local_root, const char *base_path,
                     const char *prev_bag_path,
                     const struct transfer_filters *filters, FILE *out,
                     char *err, size_t errlen);

#endif
