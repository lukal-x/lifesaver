#ifndef LIFESAVER_CLEANUP_H
#define LIFESAVER_CLEANUP_H

#include <stddef.h>
#include "ssh.h"

/* Remove stale .tmp-* entries left in base_path by an interrupted backup.
 * Published snapshot directories are never touched. Missing base_path is
 * treated as nothing to clean. Returns 0 on success, -1 on error. */
int cleanup_stale_temps(struct remote *r, const char *base_path,
                        char *err, size_t errlen);

#endif
