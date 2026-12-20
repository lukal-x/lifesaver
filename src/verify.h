#ifndef LIFESAVER_VERIFY_H
#define LIFESAVER_VERIFY_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

/* Verify snapshot bag: check manifest-sha256.txt and tagmanifest-sha256.txt
 * against remote files, check payload completeness and Payload-Oxum.
 * Prints problems to stderr; on success prints a summary line to out.
 * Returns 0 if valid, -1 on any problem/error (err filled).
 *
 * from the reference: ../lifesaver-references/bagit-python/src/bagit/__init__.py:600
 * (validate/_validate_contents/_validate_oxum/_validate_entries) */
int verify_snapshot(struct remote *r, const char *base_path,
                    const char *snapshot_name, FILE *out,
                    char *err, size_t errlen);

#endif
