// SPDX-License-Identifier: GPL-2.0-only
// nx2dl's HTTP/1.1 client: plain sockets for http, Horizon's ssl service for
// https. One NetConn is one keep-alive connection to one host.
#pragma once

#include <stdbool.h>
#include <switch.h>

typedef struct {
    bool https;
    char host[256];
    char port[8];
    char path[2048];
} NetUrl;

typedef struct {
    NetUrl url;            // the host this connection is open to
    int fd;                // our copy of the socket (-1 when closed)
    int ssl_fd;            // the descriptor the ssl service gave back, if any
    SslConnection ssl;
    bool ssl_open;
    bool open;
    // Bytes read past the headers, not yet handed out.
    char* buf;
    size_t buf_have, buf_pos;
    char error[128];
} NetConn;

typedef struct {
    int status;
    s64 content_length;    // -1 when not given
    s64 range_start, range_end, range_total;  // from Content-Range; -1 when not given
    bool chunked;
    bool keep_alive;
    bool accept_ranges;
    u32 retry_after;       // seconds, 0 when not given
    char location[2048];
    char etag[128];
    char last_modified[64];
    char filename[256];    // from Content-Disposition
    // Body reading state.
    s64 body_left;         // bytes left of a Content-Length body; -1 until EOF
    s64 chunk_left;        // bytes left in the current chunk (chunked bodies)
    bool body_done;
} NetResponse;

#define NET_BUF_SIZE 0x40000

bool netParseUrl(const char* text, NetUrl* out);
// Resolves `location` against `base` into `out`.
bool netResolve(const NetUrl* base, const char* location, NetUrl* out);
void netUrlString(const NetUrl* url, char* out, size_t size);

void netConnInit(NetConn* c);
// Opens (or keeps) a connection to url's host. Timeouts: 10 s connect,
// 20 s per read or write.
bool netConnOpen(NetConn* c, const NetUrl* url, SslContext* ssl_ctx);
void netConnClose(NetConn* c);
// Shuts the socket down from another thread, so a blocked read returns.
void netConnAbort(NetConn* c);

// Sends a GET. `range_end` < 0 means "to the end"; range_start < 0 means no
// Range header. `headers` are extra "Name: value\r\n" lines (may be NULL).
bool netSendGet(NetConn* c, const NetUrl* url, s64 range_start, s64 range_end,
                const char* headers);
bool netReadResponse(NetConn* c, NetResponse* r);
// Reads body bytes. Returns >0 bytes, 0 at the end of the body, <0 on error.
int netReadBody(NetConn* c, NetResponse* r, void* out, size_t size);
// Reads and drops the rest of the body, so the connection can be reused.
bool netDrainBody(NetConn* c, NetResponse* r);
