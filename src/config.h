#ifndef LIFESAVER_CONFIG_H
#define LIFESAVER_CONFIG_H

#include <stddef.h>

struct job {
    char *name;
    char *source;
    char *destination;
    char **excludes;
    size_t exclude_count;
    char **exclude_from;
    size_t exclude_from_count;
    int archive;
    int encrypt;
    char **encrypt_keys;
    size_t encrypt_key_count;
    int has_keep;
    unsigned long keep;
    char *strategy;
    char *bwlimit;
    int line;
};

struct config {
    char *path;
    struct job *jobs;
    size_t job_count;
};

/* Parse and validate a lifesaver config file (rsnapshot-style tab-separated
 * directives). Prints ERROR lines to stderr; returns 0 if valid, -1 on any
 * problem (err filled with a short summary). */
int config_load(const char *path, struct config *cfg,
                char *err, size_t errlen);

void config_free(struct config *cfg);

#endif
