#ifndef LIFESAVER_TRANSFER_H
#define LIFESAVER_TRANSFER_H

#include <stddef.h>
#include "ssh.h"

struct transfer_stats {
    unsigned long files;
    unsigned long transferred;
    unsigned long hardlinked;
    unsigned long long bytes;
};

/* Walk local_root and populate bag_path/data over SFTP. If prev_bag_path is
 * non-NULL, files whose size and mtime match the previous snapshot are
 * hardlinked from prev_bag_path/data instead of uploaded.
 * Returns 0 on success, -1 on error (err filled). */
int transfer_tree(struct remote *r, const char *local_root,
                  const char *bag_path, const char *prev_bag_path,
                  struct transfer_stats *stats, char *err, size_t errlen);

#endif
