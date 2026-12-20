#ifndef LIFESAVER_BAGIT_H
#define LIFESAVER_BAGIT_H

#include <stddef.h>
#include "ssh.h"

/* Generate manifest-sha256.txt and tagmanifest-sha256.txt for the remote
 * snapshot bag using the embedded Python runtime and vendor/bagit/bagit.py,
 * update Payload-Oxum in bag-info.txt, and upload the result over SFTP.
 * local_source is the backed-up source tree whose bytes are in bag/data.
 * Returns 0 on success, -1 on error (err filled). */
int bagit_write_manifests(struct remote *r, const char *bag_path,
                          const char *local_source,
                          const char *archive_local,
                          char *err, size_t errlen);

#endif
