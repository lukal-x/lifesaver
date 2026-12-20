#ifndef LIFESAVER_EXPORT_H
#define LIFESAVER_EXPORT_H

#include <stddef.h>
#include "ssh.h"

/* Export a snapshot's whole payload (member_count == 0) or selected members
 * to a local tar file (or "-" for stdout). Follows borg export-tar extension
 * auto-compression and works for plain, archive and encrypted archive bags.
 * Returns 0 on success, -1 on error (err filled). */
int export_tar(struct remote *r, const char *base_path,
               const char *snapshot_name, const char *out_path,
               char *const *members, size_t member_count,
               char *err, size_t errlen);

#endif
