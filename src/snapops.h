#ifndef LIFESAVER_SNAPOPS_H
#define LIFESAVER_SNAPOPS_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

/* Delete one named snapshot bag. Refuses to delete the newest snapshot
 * unless force is set. With dry_run, only prints "would delete <name>". */
int delete_snapshot(struct remote *r, const char *base_path,
                    const char *snapshot_name, int force, int dry_run,
                    FILE *out, char *err, size_t errlen);

/* Rename one named snapshot bag to a new safe snapshot name (destination
 * must not already exist). */
int rename_snapshot(struct remote *r, const char *base_path,
                    const char *old_name, const char *new_name,
                    FILE *out, char *err, size_t errlen);

#endif
