// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CONNECT_TIMEOUT_MS 10000
#define IO_TIMEOUT_S 20
#define USER_AGENT "nx2dl/0.1 (Nintendo Switch 2; kaiHEN)"

// ---------- URLs ----------

bool netParseUrl(const char* text, NetUrl* url) {
    memset(url, 0, sizeof(*url));
    const char* rest;
    if (!strncasecmp(text, "https://", 8)) {
        url->https = true;
        rest = text + 8;
    } else if (!strncasecmp(text, "http://", 7)) {
        rest = text + 7;
    } else {
        return false;
    }
    size_t host_len = strcspn(rest, "/?#");
    if (!host_len || host_len >= sizeof(url->host)) return false;
    memcpy(url->host, rest, host_len);
    char* at = strrchr(url->host, '@');  // drop user:pass@
    if (at) memmove(url->host, at + 1, strlen(at));
    char* colon = strchr(url->host, ':');
    if (colon) {
        *colon = 0;
        snprintf(url->port, sizeof(url->port), "%s", colon + 1);
    } else {
        snprintf(url->port, sizeof(url->port), "%s", url->https ? "443" : "80");
    }
    const char* path = rest + host_len;
    if (*path == '/')
        snprintf(url->path, sizeof(url->path), "%s", path);
    else
        snprintf(url->path, sizeof(url->path), "/%s", path);
    char* hash = strchr(url->path, '#');
    if (hash) *hash = 0;
    return url->host[0] != 0;
}

bool netResolve(const NetUrl* base, const char* location, NetUrl* out) {
    if (!strncasecmp(location, "http://", 7) || !strncasecmp(location, "https://", 8))
        return netParseUrl(location, out);
    *out = *base;
    if (location[0] == '/' && location[1] == '/') {  // scheme-relative
        char full[2100];
        snprintf(full, sizeof(full), "%s:%s", base->https ? "https" : "http", location);
        return netParseUrl(full, out);
    }
    if (location[0] == '/') {
        snprintf(out->path, sizeof(out->path), "%s", location);
        return true;
    }
    // Relative to the base path's directory.
    char dir[2048];
    snprintf(dir, sizeof(dir), "%s", base->path);
    char* q = strchr(dir, '?');
    if (q) *q = 0;
    char* slash = strrchr(dir, '/');
    if (slash) slash[1] = 0;
    snprintf(out->path, sizeof(out->path), "%s%s", dir, location);
    return true;
}

void netUrlString(const NetUrl* url, char* out, size_t size) {
    bool default_port = !strcmp(url->port, url->https ? "443" : "80");
    snprintf(out, size, "%s://%s%s%s%s", url->https ? "https" : "http", url->host,
             default_port ? "" : ":", default_port ? "" : url->port, url->path);
}

// ---------- connections ----------

void netConnInit(NetConn* c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->ssl_fd = -1;
}

void netConnClose(NetConn* c) {
    if (c->ssl_fd >= 0) close(c->ssl_fd);
    c->ssl_fd = -1;
    int fd = c->fd;
    c->fd = -1;
    if (fd >= 0) close(fd);
    if (c->ssl_open) sslConnectionClose(&c->ssl);
    c->ssl_open = false;
    c->open = false;
    c->buf_have = c->buf_pos = 0;
}

void netConnAbort(NetConn* c) {
    int fd = c->fd;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
}

static bool sameHost(const NetUrl* a, const NetUrl* b) {
    return a->https == b->https && !strcasecmp(a->host, b->host) && !strcmp(a->port, b->port);
}

bool netConnOpen(NetConn* c, const NetUrl* url, SslContext* ssl_ctx) {
    if (c->open && sameHost(&c->url, url)) return true;
    netConnClose(c);
    c->error[0] = 0;
    c->url = *url;
    if (!c->buf) {
        c->buf = malloc(NET_BUF_SIZE);
        if (!c->buf) {
            snprintf(c->error, sizeof(c->error), "out of memory");
            return false;
        }
    }

    struct addrinfo hints = {0}, *ai = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int gai = getaddrinfo(url->host, url->port, &hints, &ai);
    if (gai || !ai) {
        snprintf(c->error, sizeof(c->error), "can't find %s (%d)", url->host, gai);
        return false;
    }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        snprintf(c->error, sizeof(c->error), "socket errno %d", errno);
        freeaddrinfo(ai);
        return false;
    }
    c->fd = fd;
    int rcvbuf = 0x100000;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    struct timeval tv = {IO_TIMEOUT_S, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int crc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (crc < 0 && errno != EINPROGRESS) {
        snprintf(c->error, sizeof(c->error), "connect errno %d", errno);
        netConnClose(c);
        return false;
    }
    if (crc < 0) {
        struct pollfd pfd = {fd, POLLOUT, 0};
        int pr = poll(&pfd, 1, CONNECT_TIMEOUT_MS);
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (pr <= 0 || soerr) {
            if (pr == 0)
                snprintf(c->error, sizeof(c->error), "%s did not answer", url->host);
            else
                snprintf(c->error, sizeof(c->error), "connect failed (%d)", pr < 0 ? errno : soerr);
            netConnClose(c);
            return false;
        }
    }
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

    if (url->https) {
        Result rc = sslContextCreateConnection(ssl_ctx, &c->ssl);
        if (R_FAILED(rc)) {
            snprintf(c->error, sizeof(c->error), "ssl connection %08x", rc);
            netConnClose(c);
            return false;
        }
        c->ssl_open = true;
        c->ssl_fd = socketSslConnectionSetSocketDescriptor(&c->ssl, fd);
        if (c->ssl_fd < 0 && errno != ENOENT) {
            snprintf(c->error, sizeof(c->error), "ssl socket errno %d", errno);
            netConnClose(c);
            return false;
        }
        rc = sslConnectionSetHostName(&c->ssl, url->host, strlen(url->host));
        if (R_SUCCEEDED(rc)) rc = sslConnectionDoHandshake(&c->ssl, NULL, NULL, NULL, 0);
        if (R_FAILED(rc)) {
            snprintf(c->error, sizeof(c->error), "secure connection failed %08x", rc);
            netConnClose(c);
            return false;
        }
    }
    c->open = true;
    c->buf_have = c->buf_pos = 0;
    return true;
}

static int rawRead(NetConn* c, void* out, size_t size) {
    if (c->url.https) {
        // The ssl service's reads block for up to 5 minutes, each holding
        // one of the few IPC sessions to it, so a quiet connection could
        // stall every other one. Read only when the service has data
        // decrypted already, or the socket has new bytes.
        s32 pending = 0;
        if (R_FAILED(sslConnectionPending(&c->ssl, &pending)) || pending <= 0) {
            struct pollfd pfd = {c->fd, POLLIN, 0};
            int pr = poll(&pfd, 1, IO_TIMEOUT_S * 1000);
            if (pr == 0) {
                snprintf(c->error, sizeof(c->error), "timed out");
                return -1;
            }
            if (pr < 0) {
                snprintf(c->error, sizeof(c->error), "poll errno %d", errno);
                return -1;
            }
        }
        u32 got = 0;
        Result rc = sslConnectionRead(&c->ssl, out, (u32)size, &got);
        if (R_FAILED(rc)) {
            snprintf(c->error, sizeof(c->error), "secure read %08x", rc);
            return -1;
        }
        return (int)got;
    }
    ssize_t got = recv(c->fd, out, size, 0);
    if (got < 0)
        snprintf(c->error, sizeof(c->error), errno == EAGAIN ? "timed out" : "recv errno %d", errno);
    return (int)got;
}

static bool rawWrite(NetConn* c, const void* data, size_t size) {
    const char* p = data;
    while (size) {
        if (c->url.https) {
            u32 sent = 0;
            Result rc = sslConnectionWrite(&c->ssl, p, (u32)size, &sent);
            if (R_FAILED(rc) || !sent) {
                snprintf(c->error, sizeof(c->error), "secure write %08x", rc);
                return false;
            }
            p += sent;
            size -= sent;
        } else {
            ssize_t sent = send(c->fd, p, size, 0);
            if (sent <= 0) {
                snprintf(c->error, sizeof(c->error), "send errno %d", errno);
                return false;
            }
            p += sent;
            size -= (size_t)sent;
        }
    }
    return true;
}

// Buffered read of up to `size` bytes.
static int bufRead(NetConn* c, void* out, size_t size) {
    if (c->buf_pos < c->buf_have) {
        size_t n = c->buf_have - c->buf_pos;
        if (n > size) n = size;
        memcpy(out, c->buf + c->buf_pos, n);
        c->buf_pos += n;
        return (int)n;
    }
    return rawRead(c, out, size);
}

// Reads one line (without CRLF) of at most size-1 bytes.
static bool bufReadLine(NetConn* c, char* line, size_t size) {
    size_t n = 0;
    for (;;) {
        if (c->buf_pos >= c->buf_have) {
            int got = rawRead(c, c->buf, NET_BUF_SIZE);
            if (got <= 0) {
                if (!got && !c->error[0]) snprintf(c->error, sizeof(c->error), "connection closed");
                return false;
            }
            c->buf_have = (size_t)got;
            c->buf_pos = 0;
        }
        char ch = c->buf[c->buf_pos++];
        if (ch == '\n') {
            if (n && line[n - 1] == '\r') n--;
            line[n] = 0;
            return true;
        }
        if (n < size - 1) line[n++] = ch;
    }
}

bool netSendGet(NetConn* c, const NetUrl* url, s64 range_start, s64 range_end,
                const char* headers) {
    char request[4096];
    char range[96] = "";
    if (range_start >= 0) {
        if (range_end >= 0)
            snprintf(range, sizeof(range), "Range: bytes=%lld-%lld\r\n", (long long)range_start,
                     (long long)range_end);
        else
            snprintf(range, sizeof(range), "Range: bytes=%lld-\r\n", (long long)range_start);
    }
    bool default_port = !strcmp(url->port, url->https ? "443" : "80");
    int len = snprintf(request, sizeof(request),
                       "GET %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: " USER_AGENT
                       "\r\nAccept: */*\r\nAccept-Encoding: identity\r\n%s%sConnection: keep-alive\r\n\r\n",
                       url->path, url->host, default_port ? "" : ":", default_port ? "" : url->port,
                       range, headers ? headers : "");
    if (len <= 0 || (size_t)len >= sizeof(request)) {
        snprintf(c->error, sizeof(c->error), "request too long");
        return false;
    }
    return rawWrite(c, request, (size_t)len);
}

static void copyQuoted(char* out, size_t size, const char* value) {
    while (*value == ' ') value++;
    if (*value == '"') {
        value++;
        size_t n = strcspn(value, "\"");
        if (n >= size) n = size - 1;
        memcpy(out, value, n);
        out[n] = 0;
    } else {
        size_t n = strcspn(value, ";");
        if (n >= size) n = size - 1;
        memcpy(out, value, n);
        out[n] = 0;
        while (n && out[n - 1] == ' ') out[--n] = 0;
    }
}

bool netReadResponse(NetConn* c, NetResponse* r) {
    memset(r, 0, sizeof(*r));
    r->content_length = r->range_start = r->range_end = r->range_total = -1;
    r->keep_alive = true;
    char line[2200];
    if (!bufReadLine(c, line, sizeof(line))) return false;
    int minor = 1;
    if (sscanf(line, "HTTP/1.%d %d", &minor, &r->status) != 2) {
        snprintf(c->error, sizeof(c->error), "not an HTTP answer");
        return false;
    }
    if (minor == 0) r->keep_alive = false;
    for (;;) {
        if (!bufReadLine(c, line, sizeof(line))) return false;
        if (!line[0]) break;
        char* colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        char* value = colon + 1;
        while (*value == ' ' || *value == '\t') value++;
        if (!strcasecmp(line, "Content-Length")) {
            r->content_length = strtoll(value, NULL, 10);
        } else if (!strcasecmp(line, "Content-Range")) {
            long long a = -1, b = -1, t = -1;
            if (sscanf(value, "bytes %lld-%lld/%lld", &a, &b, &t) >= 2) {
                r->range_start = a;
                r->range_end = b;
                r->range_total = t;
            } else if (sscanf(value, "bytes */%lld", &t) == 1) {
                r->range_total = t;
            }
        } else if (!strcasecmp(line, "Transfer-Encoding")) {
            if (strcasestr(value, "chunked")) r->chunked = true;
        } else if (!strcasecmp(line, "Connection")) {
            if (strcasestr(value, "close")) r->keep_alive = false;
            if (strcasestr(value, "keep-alive")) r->keep_alive = true;
        } else if (!strcasecmp(line, "Accept-Ranges")) {
            if (strcasestr(value, "bytes")) r->accept_ranges = true;
        } else if (!strcasecmp(line, "Retry-After")) {
            r->retry_after = (u32)atoi(value);
        } else if (!strcasecmp(line, "Location")) {
            snprintf(r->location, sizeof(r->location), "%s", value);
        } else if (!strcasecmp(line, "ETag")) {
            snprintf(r->etag, sizeof(r->etag), "%s", value);
        } else if (!strcasecmp(line, "Last-Modified")) {
            snprintf(r->last_modified, sizeof(r->last_modified), "%s", value);
        } else if (!strcasecmp(line, "Content-Disposition")) {
            char* f = strcasestr(value, "filename*=");
            if (f) {  // filename*=UTF-8''name
                f += 10;
                char* q = strstr(f, "''");
                copyQuoted(r->filename, sizeof(r->filename), q ? q + 2 : f);
            } else if ((f = strcasestr(value, "filename="))) {
                copyQuoted(r->filename, sizeof(r->filename), f + 9);
            }
        }
    }
    if (r->status == 204 || r->status == 304 || (r->status >= 100 && r->status < 200)) {
        r->body_left = 0;
        r->body_done = true;
    } else if (r->chunked) {
        r->chunk_left = -1;  // read the first chunk size
    } else if (r->content_length >= 0) {
        r->body_left = r->content_length;
        if (!r->body_left) r->body_done = true;
    } else {
        r->body_left = -1;  // until the server closes
        r->keep_alive = false;
    }
    return true;
}

int netReadBody(NetConn* c, NetResponse* r, void* out, size_t size) {
    if (r->body_done) return 0;
    if (r->chunked) {
        if (r->chunk_left <= 0) {
            char line[64];
            if (r->chunk_left == 0 && !bufReadLine(c, line, sizeof(line))) return -1;  // CRLF after data
            if (!bufReadLine(c, line, sizeof(line))) return -1;
            r->chunk_left = strtoll(line, NULL, 16);
            if (r->chunk_left == 0) {  // last chunk, then trailers
                do {
                    if (!bufReadLine(c, line, sizeof(line))) return -1;
                } while (line[0]);
                r->body_done = true;
                return 0;
            }
        }
        if ((s64)size > r->chunk_left) size = (size_t)r->chunk_left;
        int got = bufRead(c, out, size);
        if (got <= 0) {
            if (!got) snprintf(c->error, sizeof(c->error), "connection closed mid-chunk");
            return -1;
        }
        r->chunk_left -= got;
        return got;
    }
    if (r->body_left >= 0 && (s64)size > r->body_left) size = (size_t)r->body_left;
    int got = bufRead(c, out, size);
    if (got < 0) return -1;
    if (got == 0) {
        if (r->body_left > 0) {
            snprintf(c->error, sizeof(c->error), "connection closed early");
            return -1;
        }
        r->body_done = true;
        return 0;
    }
    if (r->body_left >= 0) {
        r->body_left -= got;
        if (!r->body_left) r->body_done = true;
    }
    return got;
}

bool netDrainBody(NetConn* c, NetResponse* r) {
    // Small bodies only (error pages, redirects); a big one closes instead.
    char scratch[4096];
    size_t total = 0;
    while (!r->body_done) {
        int got = netReadBody(c, r, scratch, sizeof(scratch));
        if (got < 0) return false;
        total += (size_t)got;
        if (total > 0x10000) return false;
    }
    return true;
}
