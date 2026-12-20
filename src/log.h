#ifndef LIFESAVER_LOG_H
#define LIFESAVER_LOG_H

#include <stddef.h>
#include "ssh.h"

struct runlog {
    int enabled;
    int remote;
    int append;
    char *dir;
    char *path;
    char *buf;
    size_t len;
    size_t cap;
};

/* Start a run log. Options:
 *   log_dir != NULL : local explicit --log-dir (timestamped file per run)
 *   log_to_dest     : log inside <destination base>/.lifesaver (remote SFTP)
 *   job != NULL with neither option: local $HOME/.lifesaver/<job>.log append
 * Returns 0 on success (including disabled), -1 on error. */
int runlog_start(struct runlog *l, const char *log_dir, int log_to_dest,
                 const char *job, const char *source,
                 const char *destination_spec, const char *remote_base_path,
                 const char *mode, char *err, size_t errlen);

/* Append outcome line and write/flush the log (local file or remote SFTP).
 * detail is an optional summary string; error_msg is included on failure. */
void runlog_finish(struct runlog *l, int ok, struct remote *r,
                   const char *detail, const char *error_msg);

#endif
