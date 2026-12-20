#ifndef LIFESAVER_LOCK_H
#define LIFESAVER_LOCK_H

#include <stddef.h>
#include "ssh.h"

struct dest_lock {
    char *path;
};

/* Acquire a per-destination lock file (base_path/.lifesaver.lock) over SFTP,
 * following rsnapshot's lockfile behavior: existing live PID fails cleanly,
 * stale lockfile is removed and retried, creation uses exclusive create.
 * Returns 0 on success, -1 on error (err filled). */
int lock_acquire(struct remote *r, const char *base_path,
                 struct dest_lock *lock, char *err, size_t errlen);

/* Remove a lock acquired by lock_acquire. */
void lock_release(struct remote *r, struct dest_lock *lock);

#endif
