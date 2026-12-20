#ifndef LIFESAVER_ARCHIVE_H
#define LIFESAVER_ARCHIVE_H

#include <stddef.h>
#include <stdio.h>
#include "ssh.h"
#include "transfer.h"

/* Name of the single payload file inside an archive bag's data/. */
#define LIFESAVER_ARCHIVE_NAME "archive.tar.zst"
#define LIFESAVER_ARCHIVE_ENC_NAME "archive.tar.zst.gpg"

struct archive_meta {
    int is_archive;
    int encrypted;
    int symmetric;
};

/* Build a tar.zst of local_root at out_path using tar --zstd. */
int archive_create(const char *local_root, const char *out_path,
                   const struct transfer_filters *filters,
                   unsigned long long *size_out, char *err, size_t errlen);

/* Encrypt in_path to out_path with gpg (public-key recipients or symmetric
 * using PASSPHRASE environment), following duplicity's gpg backend. */
int archive_encrypt_file(const char *in_path, const char *out_path,
                         const char *const *recipients,
                         size_t recipient_count, int symmetric,
                         char *err, size_t errlen);

/* Upload tar.zst (or encrypted .gpg when encrypted=1) into bag_path/data/. */
int archive_upload(struct remote *r, const char *local_path,
                   const char *bag_path, int encrypted,
                   char *err, size_t errlen);

/* Detect archive bag and encryption metadata from bag-info.txt. */
int archive_detect(struct remote *r, const char *bag_path,
                   struct archive_meta *meta, char *err, size_t errlen);

/* List files inside an archive bag's tar.zst (relative paths, sorted). */
int archive_list_snapshot(struct remote *r, const char *bag_path,
                          const struct archive_meta *meta, FILE *out,
                          char *err, size_t errlen);

/* Restore whole archive bag to local_dir, or one relative member/subtree. */
int archive_restore_whole(struct remote *r, const char *bag_path,
                          const struct archive_meta *meta,
                          const char *local_dir, char *err, size_t errlen);
int archive_restore_path(struct remote *r, const char *bag_path,
                         const struct archive_meta *meta,
                         const char *rel_path, const char *local_dir,
                         char *err, size_t errlen);

/* For encrypted archive bags, decrypt and verify the tar stream is readable. */
int archive_verify_encrypted(struct remote *r, const char *bag_path,
                             char *err, size_t errlen);

#endif
