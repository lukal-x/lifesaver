#define _POSIX_C_SOURCE 200809L

#include "ssh.h"

#include <errno.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

int dest_parse(const char *spec, struct dest *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    out->port = 22;
    /* Test hook: allow a local sshd on a non-default port without changing
     * the user@host:path destination syntax. */
    const char *portenv = getenv("LIFESAVER_SSH_PORT");
    if(portenv && *portenv) {
        char *end = NULL;
        long p = strtol(portenv, &end, 10);
        if(end && *end == '\0' && p > 0 && p <= 65535)
            out->port = (int)p;
    }

    if(!spec || !*spec) {
        set_err(err, errlen, "empty destination");
        return -1;
    }

    const char *at = strchr(spec, '@');
    if(!at || at == spec) {
        set_err(err, errlen, "destination must be user@host:path: %s", spec);
        return -1;
    }
    const char *host = at + 1;
    const char *colon = strchr(host, ':');
    if(!colon || colon == host) {
        set_err(err, errlen, "destination must be user@host:path: %s", spec);
        return -1;
    }
    if(colon[1] == '\0') {
        set_err(err, errlen, "destination path is empty: %s", spec);
        return -1;
    }
    if(strchr(host, '@') && strchr(host, '@') < colon) {
        set_err(err, errlen, "invalid destination: %s", spec);
        return -1;
    }

    size_t ulen = (size_t)(at - spec);
    size_t hlen = (size_t)(colon - host);
    out->user = malloc(ulen + 1);
    out->host = malloc(hlen + 1);
    out->path = strdup(colon + 1);
    if(!out->user || !out->host || !out->path) {
        dest_free(out);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    memcpy(out->user, spec, ulen);
    out->user[ulen] = '\0';
    memcpy(out->host, host, hlen);
    out->host[hlen] = '\0';
    return 0;
}

void dest_free(struct dest *d)
{
    if(!d)
        return;
    free(d->user);
    free(d->host);
    free(d->path);
    memset(d, 0, sizeof(*d));
}

static int tcp_connect(const char *host, int port, libssh2_socket_t *out,
                       char *err, size_t errlen)
{
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if(gai != 0) {
        set_err(err, errlen, "resolve %s: %s", host, gai_strerror(gai));
        return -1;
    }

    libssh2_socket_t sock = LIBSSH2_INVALID_SOCKET;
    for(struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if(sock == LIBSSH2_INVALID_SOCKET)
            continue;
        if(connect(sock, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        LIBSSH2_SOCKET_CLOSE(sock);
        sock = LIBSSH2_INVALID_SOCKET;
    }
    freeaddrinfo(res);

    if(sock == LIBSSH2_INVALID_SOCKET) {
        set_err(err, errlen, "connect to %s:%d failed: %s", host, port,
                strerror(errno));
        return -1;
    }
    *out = sock;
    return 0;
}

static void session_error(LIBSSH2_SESSION *session, const char *what,
                          char *err, size_t errlen)
{
    char *msg = NULL;
    int len = 0;
    int rc = libssh2_session_last_error(session, &msg, &len, 0);
    if(msg && len > 0)
        set_err(err, errlen, "%s: %.*s (libssh2 %d)", what, len, msg, rc);
    else
        set_err(err, errlen, "%s: libssh2 error %d", what, rc);
}

static int check_known_host(LIBSSH2_SESSION *session, const char *host,
                            int port, char *err, size_t errlen)
{
    const char *home = getenv("HOME");
    if(!home || !*home) {
        set_err(err, errlen, "HOME is not set; cannot locate known_hosts");
        return -1;
    }
    char path[4096];
    int n = snprintf(path, sizeof(path), "%s/.ssh/known_hosts", home);
    if(n < 0 || (size_t)n >= sizeof(path)) {
        set_err(err, errlen, "known_hosts path too long");
        return -1;
    }

    LIBSSH2_KNOWNHOSTS *nh = libssh2_knownhost_init(session);
    if(!nh) {
        session_error(session, "knownhost_init", err, errlen);
        return -1;
    }

    int rc = libssh2_knownhost_readfile(nh, path,
                                        LIBSSH2_KNOWNHOST_FILE_OPENSSH);
    if(rc < 0) {
        libssh2_knownhost_free(nh);
        set_err(err, errlen, "cannot read known_hosts %s (libssh2 %d)",
                path, rc);
        return -1;
    }

    size_t keylen = 0;
    int keytype = 0;
    const char *key = libssh2_session_hostkey(session, &keylen, &keytype);
    (void)keytype;
    if(!key) {
        session_error(session, "hostkey", err, errlen);
        libssh2_knownhost_free(nh);
        return -1;
    }

    struct libssh2_knownhost *known = NULL;
    int check = libssh2_knownhost_checkp(
        nh, host, port, key, keylen,
        LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW,
        &known);

    if(check == LIBSSH2_KNOWNHOST_CHECK_MATCH) {
        libssh2_knownhost_free(nh);
        return 0;
    }

    if(check == LIBSSH2_KNOWNHOST_CHECK_MISMATCH)
        set_err(err, errlen, "host key mismatch for %s:%d in %s",
                host, port, path);
    else if(check == LIBSSH2_KNOWNHOST_CHECK_NOTFOUND)
        set_err(err, errlen, "host key for %s:%d not found in %s",
                host, port, path);
    else
        set_err(err, errlen, "host key check for %s:%d failed (%d)",
                host, port, check);
    libssh2_knownhost_free(nh);
    return -1;
}

static int agent_auth(LIBSSH2_SESSION *session, const char *username,
                      char *err, size_t errlen)
{
    char *authlist = libssh2_userauth_list(
        session, username, (unsigned int)strlen(username));
    if(authlist) {
        if(!strstr(authlist, "publickey")) {
            set_err(err, errlen,
                    "server does not allow publickey auth (offers: %s)",
                    authlist);
            return -1;
        }
    }
    else if(libssh2_userauth_authenticated(session)) {
        return 0;
    }

    LIBSSH2_AGENT *agent = libssh2_agent_init(session);
    if(!agent) {
        session_error(session, "ssh-agent init", err, errlen);
        return -1;
    }
    if(libssh2_agent_connect(agent)) {
        set_err(err, errlen, "cannot connect to ssh-agent");
        libssh2_agent_free(agent);
        return -1;
    }
    if(libssh2_agent_list_identities(agent)) {
        set_err(err, errlen, "cannot list ssh-agent identities");
        libssh2_agent_disconnect(agent);
        libssh2_agent_free(agent);
        return -1;
    }

    struct libssh2_agent_publickey *identity = NULL;
    struct libssh2_agent_publickey *prev = NULL;
    int ok = 0;
    int loop_err = 0;
    for(;;) {
        int rc = libssh2_agent_get_identity(agent, &identity, prev);
        if(rc == 1)
            break;
        if(rc < 0) {
            set_err(err, errlen, "cannot get identity from ssh-agent (%d)", rc);
            loop_err = 1;
            break;
        }
        if(libssh2_agent_userauth(agent, username, identity) == 0) {
            ok = 1;
            break;
        }
        prev = identity;
    }

    libssh2_agent_disconnect(agent);
    libssh2_agent_free(agent);

    if(!ok) {
        if(!loop_err)
            set_err(err, errlen, "ssh-agent authentication failed for %s",
                    username);
        return -1;
    }
    return 0;
}

int remote_open(const struct dest *d, struct remote *r, char *err, size_t errlen)
{
    memset(r, 0, sizeof(*r));
    r->sock = LIBSSH2_INVALID_SOCKET;
    if(err && errlen)
        err[0] = '\0';

    int rc = libssh2_init(0);
    if(rc) {
        set_err(err, errlen, "libssh2_init failed (%d)", rc);
        return -1;
    }

    if(tcp_connect(d->host, d->port, &r->sock, err, errlen) != 0)
        goto fail;

    r->session = libssh2_session_init();
    if(!r->session) {
        set_err(err, errlen, "cannot initialize SSH session");
        goto fail;
    }
    libssh2_session_set_blocking(r->session, 1);

    rc = libssh2_session_handshake(r->session, r->sock);
    if(rc) {
        session_error(r->session, "SSH handshake", err, errlen);
        goto fail;
    }

    if(check_known_host(r->session, d->host, d->port, err, errlen) != 0)
        goto fail;

    if(agent_auth(r->session, d->user, err, errlen) != 0)
        goto fail;

    r->sftp = libssh2_sftp_init(r->session);
    if(!r->sftp) {
        session_error(r->session, "SFTP init", err, errlen);
        goto fail;
    }
    return 0;

fail:
    remote_close(r);
    return -1;
}

void remote_close(struct remote *r)
{
    if(!r)
        return;
    if(r->sftp) {
        libssh2_sftp_shutdown(r->sftp);
        r->sftp = NULL;
    }
    if(r->session) {
        libssh2_session_disconnect(r->session, "Normal Shutdown");
        libssh2_session_free(r->session);
        r->session = NULL;
    }
    if(r->sock != LIBSSH2_INVALID_SOCKET) {
        shutdown(r->sock, SHUT_RDWR);
        LIBSSH2_SOCKET_CLOSE(r->sock);
        r->sock = LIBSSH2_INVALID_SOCKET;
    }
    libssh2_exit();
}
