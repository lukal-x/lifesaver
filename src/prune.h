#ifndef LIFESAVER_PRUNE_H
#define LIFESAVER_PRUNE_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"

/* Delete the oldest dated snapshot bags under base_path so that at most keep
 * remain (keep is always treated as at least 1; the newest is never deleted).
 * With dry_run set, only print "would delete <name>" without removing.
 * Returns 0 on success, -1 on error (err filled). */
int prune_snapshots(struct remote *r, const char *base_path,
                    unsigned long keep, int dry_run, FILE *out,
                    char *err, size_t errlen);

/* Age-based retention using rsync-time-backup --strategy semantics:
 * strategy is a space-separated list of X:Y rules ("after X days keep one
 * snapshot every Y days"). Always protects the oldest and newest snapshots.
 * With dry_run set, only print "would delete <name>" without removing.
 * Returns 0 on success, -1 on error (err filled). */
int prune_snapshots_strategy(struct remote *r, const char *base_path,
                             const char *strategy, int dry_run, FILE *out,
                             char *err, size_t errlen);

#endif
