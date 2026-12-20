#ifndef LIFESAVER_INSPECT_H
#define LIFESAVER_INSPECT_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

/* Print snapshot bag names under base_path, newest first, one per line.
 * Returns 0 on success, -1 on error (err filled). */
int snapshots_print(struct remote *r, const char *base_path, FILE *out,
                    char *err, size_t errlen);

/* Print payload files inside snapshot_name (relative to its data/ dir),
 * sorted, one per line. Returns 0 on success, -1 on error (err filled). */
int snapshot_files_print(struct remote *r, const char *base_path,
                         const char *snapshot_name, FILE *out,
                         char *err, size_t errlen);

#endif
