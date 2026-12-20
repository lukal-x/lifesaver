#ifndef LIFESAVER_SSH_H
#define LIFESAVER_SSH_H

#include <stddef.h>
#include <libssh2.h>
#include <libssh2_sftp.h>

/* Parsed remote destination: user@host:path */
struct dest {
    char *user;
    char *host;
    char *path;
    int port;
};

/* Active SSH connection with an open SFTP session. */
struct remote {
    libssh2_socket_t sock;
    LIBSSH2_SESSION *session;
    LIBSSH2_SFTP *sftp;
};

/* Parse "user@host:path". Returns 0 on success, -1 on error (err filled). */
int dest_parse(const char *spec, struct dest *out, char *err, size_t errlen);
void dest_free(struct dest *d);

/* Connect, verify host key against ~/.ssh/known_hosts, authenticate via
 * ssh-agent, and open an SFTP session. Returns 0 on success, -1 on error. */
int remote_open(const struct dest *d, struct remote *r, char *err, size_t errlen);
void remote_close(struct remote *r);

#endif
