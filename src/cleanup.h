#ifndef LIFESAVER_CLEANUP_H
#define LIFESAVER_CLEANUP_H

#include <stddef.h>
#include "ssh.h"

/* Clean stale .tmp-* entries in base_path. When allow_resume is non-zero
 * and a valid incomplete bag (Lifesaver-Incomplete marker in bag-info.txt +
 * data/) exists, keep the newest such temp directory and copy its name to
 * resume_name for the caller to resume into; all other .tmp-* entries are
 * removed. Published snapshot directories are never touched. Missing
 * base_path is treated as nothing to clean. Returns 0 on success, -1 error. */
int cleanup_stale_temps(struct remote *r, const char *base_path,
                        int allow_resume, char *resume_name, size_t resume_len,
                        char *err, size_t errlen);

/* After resuming a temp bag, promote leftover rsync partial temp files
 * (".<name>.XXXXXX") left by a hard-killed run to their final destination
 * names when the corresponding local source file exists, so rsync can use
 * them as delta bases on the resumed transfer. */
int promote_rsync_temp_files(struct remote *r, const char *temp_bag_path,
                             const char *local_source,
                             char *err, size_t errlen);

#endif
