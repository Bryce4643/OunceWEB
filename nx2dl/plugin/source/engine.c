// SPDX-License-Identifier: GPL-2.0-only
// The download engine. One mutex guards the job list; a pool of worker
// threads takes work from it: a job to start (find its size and name), or a
// 16 MiB chunk of a running job. Chunks make resuming cheap (a chunk map in
// the job's file) and spread one download over several connections. A server
// that answers 429 or 503 gets one connection fewer.
#include "engine.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "net.h"

#define MAX_JOBS 64
#define MAX_WORKERS 8
#define CHUNK_SIZE (16ULL << 20)
#define MAX_REDIRECTS 8
#define MAX_FAILURES 12  // chunk attempts in a row that fail before the job does
#define MAX_BUSY 40      // "too busy" answers in a row (with growing waits, about 30 minutes)
#define BIG_FILE (4ULL << 30)
#define SAVE_NS 3000000000ULL
#define LOG_MAX 0x80000

typedef struct {
    bool used;
    u32 id;
    u32 state;
    char url[2048];   // as asked for
    char eff[2048];   // after redirects
    char dir[512];
    char name[256];
    char path[768];   // dir/name, the finished file; path + ".part" while it downloads
    char headers[2048];  // extra request headers, "Name: value\r\n" each
    s64 size;
    bool ranged;
    char etag[128];
    char lastmod[64];
    u32 chunks;
    u8* map;          // per chunk: 0 to do, 1 being fetched, 2 done
    u32* part;        // per chunk not done: bytes of it already on the card (a pause keeps them)
    volatile u64 done;
    u32 speed;
    u64 last_done;
    u32 conn_limit;
    u32 active;       // workers on this job
    bool probing;
    bool cancel;
    u32 failures;
    u32 busy;         // 429/503 answers in a row
    u64 last_moved;   // when done last grew
    char error[64];
    FsFile file;
    bool file_open;
    u64 last_save;
} Job;

typedef struct {
    Thread thread;
    NetConn conn;
    Job* job;         // the job it works on, for aborting
    char* buf;
} Worker;

static FsFileSystem* g_sd;
static Mutex g_lock;
static CondVar g_cv;
static Job g_jobs[MAX_JOBS];
static u32 g_next_id = 1;
static Worker g_workers[MAX_WORKERS];
static Thread g_scheduler;
static volatile bool g_quit;
static volatile bool g_scan_now = true;
static SslContext g_ssl;
static bool g_ssl_ok;
static Mutex g_log_lock;

static struct {
    u32 max_conns;
    u32 max_running;
    char download_dir[512];
} g_cfg = {4, 1, NX2DL_DEFAULT_DIR};

// ---------- small file helpers ----------

void engineLog(const char* fmt, ...) {
    if (!g_sd) return;
    char line[512];
    u64 s = armTicksToNs(armGetSystemTick()) / 1000000000ULL;
    int n = snprintf(line, sizeof(line), "[%llu] ", (unsigned long long)s);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    mutexLock(&g_log_lock);
    FsFile f;
    if (R_FAILED(fsFsOpenFile(g_sd, NX2DL_LOG, FsOpenMode_Write | FsOpenMode_Append, &f))) {
        fsFsCreateFile(g_sd, NX2DL_LOG, 0, 0);
        if (R_FAILED(fsFsOpenFile(g_sd, NX2DL_LOG, FsOpenMode_Write | FsOpenMode_Append, &f))) {
            mutexUnlock(&g_log_lock);
            return;
        }
    }
    s64 size = 0;
    fsFileGetSize(&f, &size);
    if (size > LOG_MAX) {
        fsFileSetSize(&f, 0);
        size = 0;
    }
    fsFileWrite(&f, size, line, len, FsWriteOption_Flush);
    fsFileClose(&f);
    mutexUnlock(&g_log_lock);
}

// Reads a whole small file; returns its length or -1. Adds a 0.
static s64 readFile(const char* path, char* buf, size_t max) {
    FsFile f;
    if (R_FAILED(fsFsOpenFile(g_sd, path, FsOpenMode_Read, &f))) return -1;
    u64 got = 0;
    Result rc = fsFileRead(&f, 0, buf, max - 1, FsReadOption_None, &got);
    fsFileClose(&f);
    if (R_FAILED(rc)) return -1;
    buf[got] = 0;
    return (s64)got;
}

// Writes a file through path.tmp and a rename, so a crash leaves the old one.
static bool writeFile(const char* path, const char* data, size_t len) {
    char tmp[800];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fsFsDeleteFile(g_sd, tmp);
    if (R_FAILED(fsFsCreateFile(g_sd, tmp, (s64)len, 0))) return false;
    FsFile f;
    if (R_FAILED(fsFsOpenFile(g_sd, tmp, FsOpenMode_Write, &f))) return false;
    Result rc = fsFileWrite(&f, 0, data, len, FsWriteOption_Flush);
    fsFileClose(&f);
    if (R_FAILED(rc)) return false;
    fsFsDeleteFile(g_sd, path);
    return R_SUCCEEDED(fsFsRenameFile(g_sd, tmp, path));
}

static bool exists(const char* path) {
    FsDirEntryType type;
    return R_SUCCEEDED(fsFsGetEntryType(g_sd, path, &type));
}

static void mkdirs(const char* path) {
    char p[768];
    snprintf(p, sizeof(p), "%s", path);
    for (char* s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            fsFsCreateDirectory(g_sd, p);
            *s = '/';
        }
    fsFsCreateDirectory(g_sd, p);
}

// "key=value" lines; calls fn for each.
static void parseLines(char* text, void (*fn)(void* ctx, const char* key, const char* value),
                       void* ctx) {
    char* save = NULL;
    for (char* line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t n = strlen(line);
        if (n && line[n - 1] == '\r') line[--n] = 0;
        if (!n || line[0] == ';' || line[0] == '#') continue;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = line;
        char* value = eq + 1;
        while (*key == ' ') key++;
        for (char* e = eq - 1; e >= key && *e == ' '; e--) *e = 0;
        while (*value == ' ') value++;
        fn(ctx, key, value);
    }
}

// ---------- names ----------

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// A file name the SD card takes: %XX decoded, no / \ : * ? " < > |.
static void cleanName(char* out, size_t size, const char* in) {
    size_t n = 0;
    for (const char* p = in; *p && n < size - 1; p++) {
        char c = *p;
        if (c == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
            c = (char)(hexval(p[1]) * 16 + hexval(p[2]));
            p += 2;
        }
        if (c == '?' || c == '#') {
            if (p == in || *p == '?' || *p == '#') break;
        }
        if ((unsigned char)c < 32 || strchr("/\\:*?\"<>|", c)) c = '_';
        out[n++] = c;
    }
    out[n] = 0;
    while (n && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = 0;
    if (!n) snprintf(out, size, "download");
}

static void nameFromUrl(char* out, size_t size, const char* path) {
    char p[2048];
    snprintf(p, sizeof(p), "%s", path);
    char* q = strchr(p, '?');
    if (q) *q = 0;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    char* slash = strrchr(p, '/');
    cleanName(out, size, slash ? slash + 1 : p);
}

// Is `path` (or its .part) taken by a file or another job?
static bool pathTaken(const Job* self, const char* path) {
    char part[800];
    snprintf(part, sizeof(part), "%s.part", path);
    if (exists(path) || exists(part)) return true;
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && &g_jobs[i] != self && !strcmp(g_jobs[i].path, path)) return true;
    return false;
}

// Sets job->path to dir/name, adding " (2)" and so on before the extension
// while it is taken.
static void choosePath(Job* job) {
    char base[256], ext[64] = "";
    snprintf(base, sizeof(base), "%s", job->name);
    char* dot = strrchr(base, '.');
    if (dot && dot != base && strlen(dot) < sizeof(ext)) {
        snprintf(ext, sizeof(ext), "%s", dot);
        *dot = 0;
    }
    // The card's root is "/": no second slash after it.
    const size_t dl = strlen(job->dir);
    const char* sep = dl && job->dir[dl - 1] == '/' ? "" : "/";
    for (int i = 1; i < 1000; i++) {
        if (i == 1)
            snprintf(job->path, sizeof(job->path), "%s%s%s%s", job->dir, sep, base, ext);
        else
            snprintf(job->path, sizeof(job->path), "%s%s%s (%d)%s", job->dir, sep, base, i, ext);
        if (!pathTaken(job, job->path)) break;
    }
    const char* slash = strrchr(job->path, '/');
    char name[256];
    snprintf(name, sizeof(name), "%s", slash ? slash + 1 : job->path);
    memcpy(job->name, name, sizeof(name));
}

// ---------- job files ----------

// The chunk map and the bytes kept of each chunk, `chunks` long, empty.
static bool newMap(Job* job) {
    free(job->map);
    free(job->part);
    job->map = job->chunks ? calloc(job->chunks, 1) : NULL;
    job->part = job->chunks ? calloc(job->chunks, sizeof(u32)) : NULL;
    if (job->chunks && (!job->map || !job->part)) {
        free(job->map);
        free(job->part);
        job->map = NULL;
        job->part = NULL;
        job->chunks = 0;
        return false;
    }
    return true;
}

static void jobFilePath(const Job* job, char* out, size_t size) {
    snprintf(out, size, NX2DL_JOBS "/%u.ini", job->id);
}

static u64 doneFromMap(const Job* job) {
    if (!job->ranged || job->size < 0) return 0;
    u64 done = 0;
    for (u32 i = 0; i < job->chunks; i++)
        if (job->map[i] == 2) {
            u64 start = (u64)i * CHUNK_SIZE;
            u64 end = start + CHUNK_SIZE;
            if (end > (u64)job->size) end = (u64)job->size;
            done += end - start;
        } else if (job->part) {
            done += job->part[i];
        }
    return done;
}

// Called with g_lock held.
static void saveJob(Job* job) {
    size_t cap = 8192 + job->chunks * 2 + 16;
    char* text = malloc(cap);
    if (!text) return;
    int n = snprintf(text, cap,
                     "id=%u\nstate=%u\nurl=%s\neff=%s\ndir=%s\nname=%s\npath=%s\nsize=%lld\n"
                     "ranged=%d\netag=%s\nlastmod=%s\nerror=%s\nchunks=%u\nmap=",
                     job->id, job->state, job->url, job->eff, job->dir, job->name, job->path,
                     (long long)job->size, job->ranged, job->etag, job->lastmod, job->error,
                     job->chunks);
    for (u32 i = 0; i < job->chunks && (size_t)n < cap - 2; i++)
        text[n++] = job->map[i] == 2 ? '1' : '0';
    text[n++] = '\n';
    // The chunks begun: "parts=<chunk>:<bytes>,..."
    bool any = false;
    for (u32 i = 0; i < job->chunks && job->part && (size_t)n < cap - 40; i++)
        if (job->map[i] != 2 && job->part[i]) {
            n += snprintf(text + n, cap - n, "%s%u:%u", any ? "," : "parts=", i, job->part[i]);
            any = true;
        }
    if (any) text[n++] = '\n';
    const char* h = job->headers;
    while (*h && (size_t)n < cap - 16) {
        size_t len = strcspn(h, "\r\n");
        if (len) n += snprintf(text + n, cap - n, "header=%.*s\n", (int)len, h);
        h += len;
        while (*h == '\r' || *h == '\n') h++;
    }
    char path[64];
    jobFilePath(job, path, sizeof(path));
    writeFile(path, text, (size_t)n);
    free(text);
    job->last_save = armGetSystemTick();
}

static void addHeader(Job* job, const char* value) {
    // Only safe characters: no CR/LF injection.
    if (strpbrk(value, "\r\n") || !strchr(value, ':')) return;
    size_t n = strlen(job->headers);
    snprintf(job->headers + n, sizeof(job->headers) - n, "%s\r\n", value);
}

static void loadKey(void* ctx, const char* key, const char* value) {
    Job* job = ctx;
    if (!strcmp(key, "id")) job->id = (u32)strtoul(value, NULL, 10);
    else if (!strcmp(key, "state")) job->state = (u32)atoi(value);
    else if (!strcmp(key, "url")) snprintf(job->url, sizeof(job->url), "%s", value);
    else if (!strcmp(key, "eff")) snprintf(job->eff, sizeof(job->eff), "%s", value);
    else if (!strcmp(key, "dir")) snprintf(job->dir, sizeof(job->dir), "%s", value);
    else if (!strcmp(key, "name")) snprintf(job->name, sizeof(job->name), "%s", value);
    else if (!strcmp(key, "path")) snprintf(job->path, sizeof(job->path), "%s", value);
    else if (!strcmp(key, "size")) job->size = strtoll(value, NULL, 10);
    else if (!strcmp(key, "ranged")) job->ranged = atoi(value) != 0;
    else if (!strcmp(key, "etag")) snprintf(job->etag, sizeof(job->etag), "%s", value);
    else if (!strcmp(key, "lastmod")) snprintf(job->lastmod, sizeof(job->lastmod), "%s", value);
    else if (!strcmp(key, "error")) snprintf(job->error, sizeof(job->error), "%s", value);
    else if (!strcmp(key, "chunks")) {
        job->chunks = (u32)strtoul(value, NULL, 10);
        newMap(job);
    } else if (!strcmp(key, "parts")) {
        const char* v = value;
        while (*v && job->part) {
            char* end;
            u32 i = (u32)strtoul(v, &end, 10);
            if (*end != ':') break;
            u32 bytes = (u32)strtoul(end + 1, &end, 10);
            if (i < job->chunks && bytes < CHUNK_SIZE) job->part[i] = bytes;
            v = *end == ',' ? end + 1 : end;
            if (!*end) break;
        }
    } else if (!strcmp(key, "map")) {
        for (u32 i = 0; i < job->chunks && value[i]; i++) job->map[i] = value[i] == '1' ? 2 : 0;
    } else if (!strcmp(key, "header")) addHeader(job, value);
}

static Job* freeSlot(void) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (!g_jobs[i].used) {
            memset(&g_jobs[i], 0, sizeof(g_jobs[i]));
            g_jobs[i].size = -1;
            return &g_jobs[i];
        }
    return NULL;
}

static void loadJobs(void) {
    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(g_sd, NX2DL_JOBS, FsDirOpenMode_ReadFiles, &dir))) return;
    FsDirectoryEntry entries[16];
    s64 count = 0;
    char* text = malloc(0x4000);
    while (text && R_SUCCEEDED(fsDirRead(&dir, &count, 16, entries)) && count > 0) {
        for (s64 i = 0; i < count; i++) {
            size_t n = strlen(entries[i].name);
            if (n < 5 || strcmp(entries[i].name + n - 4, ".ini")) continue;
            char path[400];
            snprintf(path, sizeof(path), NX2DL_JOBS "/%s", entries[i].name);
            if (readFile(path, text, 0x4000) < 0) continue;
            Job* job = freeSlot();
            if (!job) break;
            parseLines(text, loadKey, job);
            if (!job->id || !job->url[0]) {
                free(job->map);
                free(job->part);
                continue;
            }
            job->used = true;
            if (job->state == Nx2dlState_Running || job->state == Nx2dlState_Starting)
                job->state = Nx2dlState_Queued;  // carries on where it stopped
            job->done = job->state == Nx2dlState_Done && job->size > 0 ? (u64)job->size
                                                                       : doneFromMap(job);
            if (job->id >= g_next_id) g_next_id = job->id + 1;
        }
    }
    free(text);
    fsDirClose(&dir);
}

// ---------- the inbox ----------

static void inboxKey(void* ctx, const char* key, const char* value) {
    Job* job = ctx;
    if (!strcmp(key, "url")) snprintf(job->url, sizeof(job->url), "%s", value);
    else if (!strcmp(key, "dir") && value[0] == '/') snprintf(job->dir, sizeof(job->dir), "%s", value);
    else if (!strcmp(key, "name")) cleanName(job->name, sizeof(job->name), value);
    else if (!strcmp(key, "header")) addHeader(job, value);
}

static void scanInbox(void) {
    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(g_sd, NX2DL_INBOX, FsDirOpenMode_ReadFiles, &dir))) return;
    FsDirectoryEntry entries[8];
    s64 count = 0;
    char names[32][64];
    int name_count = 0;
    while (name_count < 32 && R_SUCCEEDED(fsDirRead(&dir, &count, 8, entries)) && count > 0)
        for (s64 i = 0; i < count && name_count < 32; i++) {
            size_t n = strlen(entries[i].name);
            if (n > 4 && n < 64 && !strcmp(entries[i].name + n - 4, ".job"))
                snprintf(names[name_count++], 64, "%s", entries[i].name);
        }
    fsDirClose(&dir);

    char* text = malloc(0x2000);
    for (int i = 0; text && i < name_count; i++) {
        char path[128];
        snprintf(path, sizeof(path), NX2DL_INBOX "/%s", names[i]);
        s64 len = readFile(path, text, 0x2000);
        fsFsDeleteFile(g_sd, path);
        if (len < 0) continue;
        mutexLock(&g_lock);
        Job* job = freeSlot();
        if (job) {
            parseLines(text, inboxKey, job);
            NetUrl check;
            if (!netParseUrl(job->url, &check)) {
                engineLog("inbox %s: not an http(s) URL, skipped", names[i]);
            } else {
                if (!job->dir[0]) snprintf(job->dir, sizeof(job->dir), "%s", g_cfg.download_dir);
                job->used = true;
                job->id = g_next_id++;
                job->state = Nx2dlState_Queued;
                snprintf(job->eff, sizeof(job->eff), "%s", job->url);
                engineLog("job %u queued: %s", job->id, job->url);
                saveJob(job);
                condvarWakeAll(&g_cv);
            }
        }
        mutexUnlock(&g_lock);
    }
    free(text);
}

// ---------- starting a job ----------

static void closeFile(Job* job) {
    if (job->file_open) {
        fsFileFlush(&job->file);
        fsFileClose(&job->file);
        job->file_open = false;
    }
}

static void abortJobConns(Job* job);

static void failJob(Job* job, const char* why) {
    snprintf(job->error, sizeof(job->error), "%s", why);
    job->state = Nx2dlState_Failed;
    job->speed = 0;
    abortJobConns(job);
    if (!job->active) closeFile(job);  // else the scheduler closes it
    engineLog("job %u failed: %s", job->id, why);
    saveJob(job);
}

// Finds the size, the name and whether ranges work: GET bytes=0-0, following
// redirects. Runs on a worker without the lock; `snapshot` is a copy.
typedef struct {
    int status;
    char eff[2048];
    s64 size;
    bool ranged;
    char etag[128], lastmod[64], filename[256];
    char error[64];
} Probe;

static void probe(NetConn* conn, const char* url_text, const char* headers, Probe* out) {
    memset(out, 0, sizeof(*out));
    out->size = -1;
    NetUrl url;
    if (!netParseUrl(url_text, &url)) {
        snprintf(out->error, sizeof(out->error), "bad URL");
        return;
    }
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        NetResponse r;
        if (!netConnOpen(conn, &url, &g_ssl) || !netSendGet(conn, &url, 0, 0, headers) ||
            !netReadResponse(conn, &r)) {
            snprintf(out->error, sizeof(out->error), "%s", conn->error);
            netConnClose(conn);
            return;
        }
        out->status = r.status;
        if (r.status >= 300 && r.status < 400 && r.location[0]) {
            NetUrl next;
            bool ok = netResolve(&url, r.location, &next);
            if (!r.keep_alive || !netDrainBody(conn, &r)) netConnClose(conn);
            if (!ok) {
                snprintf(out->error, sizeof(out->error), "bad redirect");
                return;
            }
            url = next;
            continue;
        }
        netUrlString(&url, out->eff, sizeof(out->eff));
        snprintf(out->etag, sizeof(out->etag), "%s", r.etag);
        snprintf(out->lastmod, sizeof(out->lastmod), "%s", r.last_modified);
        snprintf(out->filename, sizeof(out->filename), "%s", r.filename);
        if (r.status == 206) {
            out->ranged = r.range_total >= 0;
            out->size = r.range_total;
        } else if (r.status == 200) {
            out->size = r.content_length;
        } else if (r.status == 416) {
            out->size = r.range_total >= 0 ? r.range_total : 0;
            out->status = 200;
        } else {
            snprintf(out->error, sizeof(out->error), "the server answered %d", r.status);
        }
        // A 200 would send the whole file now: close instead of reading it.
        if (r.status == 206 && r.keep_alive && netDrainBody(conn, &r)) {
            // kept open for the first chunk
        } else {
            netConnClose(conn);
        }
        return;
    }
    snprintf(out->error, sizeof(out->error), "too many redirects");
}

// With the lock held: applies a probe's result and opens the .part file.
static void startJob(Job* job, const Probe* p) {
    closeFile(job);
    if (p->error[0]) {
        failJob(job, p->error);
        return;
    }
    bool same = job->chunks && job->ranged && p->ranged && job->size == p->size &&
                (!job->etag[0] || !strcmp(job->etag, p->etag));
    snprintf(job->eff, sizeof(job->eff), "%s", p->eff);
    if (!same) {
        // New, or the file changed on the server: start from zero.
        if (job->path[0]) {
            char part[800];
            snprintf(part, sizeof(part), "%s.part", job->path);
            fsFsDeleteFile(g_sd, part);
        }
        job->size = p->size;
        job->ranged = p->ranged && p->size > 0;
        snprintf(job->etag, sizeof(job->etag), "%s", p->etag);
        snprintf(job->lastmod, sizeof(job->lastmod), "%s", p->lastmod);
        job->chunks = job->ranged ? (u32)((p->size + CHUNK_SIZE - 1) / CHUNK_SIZE) : 1;
        if (!newMap(job)) {
            failJob(job, "out of memory");
            return;
        }
        job->done = 0;
        if (!job->name[0]) {
            if (p->filename[0])
                cleanName(job->name, sizeof(job->name), p->filename);
            else {
                NetUrl u;
                netParseUrl(p->eff, &u);
                nameFromUrl(job->name, sizeof(job->name), u.path);
            }
        }
        mkdirs(job->dir);
        if (!job->path[0] || pathTaken(job, job->path)) choosePath(job);
    } else {
        job->done = doneFromMap(job);
    }
    for (u32 i = 0; i < job->chunks; i++)
        if (job->map[i] == 1) job->map[i] = 0;

    char part[800];
    snprintf(part, sizeof(part), "%s.part", job->path);
    if (!same || !exists(part)) {
        fsFsDeleteFile(g_sd, part);
        s64 initial = job->ranged ? job->size : 0;
        u32 option = job->size >= 0 && (u64)job->size >= BIG_FILE ? FsCreateOption_BigFile : 0;
        Result rc = fsFsCreateFile(g_sd, part, initial, option);
        if (R_FAILED(rc)) {
            char why[64];
            snprintf(why, sizeof(why), "can't create the file (%08x)", rc);
            failJob(job, why);
            return;
        }
        if (same) {  // the .part was lost: everything again
            memset(job->map, 0, job->chunks);
            memset(job->part, 0, job->chunks * sizeof(u32));
            job->done = 0;
        }
    }
    if (!job->ranged) {
        // One stream from the start: nothing to resume.
        job->map[0] = 0;
        job->part[0] = 0;
        job->done = 0;
    }
    Result rc = fsFsOpenFile(g_sd, part, FsOpenMode_Write | FsOpenMode_Append, &job->file);
    if (R_FAILED(rc)) {
        char why[64];
        snprintf(why, sizeof(why), "can't open the file (%08x)", rc);
        failJob(job, why);
        return;
    }
    if (!job->ranged) fsFileSetSize(&job->file, 0);
    job->file_open = true;
    job->conn_limit = job->ranged ? g_cfg.max_conns : 1;
    job->failures = 0;
    job->error[0] = 0;
    job->state = Nx2dlState_Running;
    job->last_done = job->done;
    engineLog("job %u: %s, %lld bytes, %s, %u chunks", job->id, job->name, (long long)job->size,
              job->ranged ? "ranges" : "one stream", job->chunks);
    saveJob(job);
}

// With the lock held, when every chunk is done and no worker is on it.
static void finishJob(Job* job) {
    closeFile(job);
    char part[800];
    snprintf(part, sizeof(part), "%s.part", job->path);
    if (exists(job->path)) choosePath(job);  // something took the name meanwhile
    Result rc = fsFsRenameFile(g_sd, part, job->path);
    if (R_FAILED(rc)) {
        char why[64];
        snprintf(why, sizeof(why), "can't rename the file (%08x)", rc);
        failJob(job, why);
        return;
    }
    job->state = Nx2dlState_Done;
    if (job->size < 0) job->size = (s64)job->done;
    job->speed = 0;
    engineLog("job %u done: %s", job->id, job->path);
    saveJob(job);
}

static void deleteJob(Job* job) {
    char path[64];
    jobFilePath(job, path, sizeof(path));
    fsFsDeleteFile(g_sd, path);
    closeFile(job);
    free(job->map);
    free(job->part);
    job->map = NULL;
    job->part = NULL;
    job->used = false;
}

// ---------- workers ----------

static bool chunkRange(const Job* job, u32 i, s64* start, s64* end) {
    if (!job->ranged) {
        *start = -1;
        *end = -1;
        return true;
    }
    *start = (s64)((u64)i * CHUNK_SIZE);
    *end = *start + (s64)CHUNK_SIZE - 1;
    if (*end >= job->size) *end = job->size - 1;
    if (job->part && job->part[i] && *start + (s64)job->part[i] <= *end)
        *start += job->part[i];  // carries on in the chunk where it stopped
    return true;
}

typedef enum { Fetch_Ok, Fetch_Retry, Fetch_Busy, Fetch_Stopped, Fetch_Moved } FetchResult;

// Fetches one chunk without the lock. `eff` and `headers` are copies.
static FetchResult fetchChunk(Worker* w, Job* job, u32 index, const char* eff,
                              const char* headers, u64* got_out, u32* retry_after,
                              char* moved_to, size_t moved_size, char* why, size_t why_size) {
    NetUrl url;
    *got_out = 0;
    if (!netParseUrl(eff, &url)) {
        snprintf(why, why_size, "bad URL");
        return Fetch_Retry;
    }
    s64 start, end;
    chunkRange(job, index, &start, &end);
    NetResponse r;
    // A kept-alive connection may have been closed by the server meanwhile:
    // one more try on a new one.
    for (int attempt = 0;; attempt++) {
        bool reused = w->conn.open;
        if (netConnOpen(&w->conn, &url, &g_ssl) && netSendGet(&w->conn, &url, start, end, headers) &&
            netReadResponse(&w->conn, &r))
            break;
        snprintf(why, why_size, "%s", w->conn.error);
        netConnClose(&w->conn);
        if (!reused || attempt) return Fetch_Retry;
    }
    if (r.status == 429 || r.status == 503) {
        *retry_after = r.retry_after;
        netConnClose(&w->conn);
        snprintf(why, why_size, "server busy (%d)", r.status);
        return Fetch_Busy;
    }
    if (r.status >= 300 && r.status < 400 && r.location[0]) {
        NetUrl next;
        if (netResolve(&url, r.location, &next)) netUrlString(&next, moved_to, moved_size);
        netConnClose(&w->conn);
        return Fetch_Moved;
    }
    bool want_partial = job->ranged;
    if ((want_partial && r.status != 206) || (!want_partial && r.status != 200)) {
        snprintf(why, why_size, "the server answered %d", r.status);
        netConnClose(&w->conn);
        return Fetch_Retry;
    }
    if (want_partial && r.range_start >= 0 && r.range_start != start) {
        snprintf(why, why_size, "the server sent the wrong part");
        netConnClose(&w->conn);
        return Fetch_Retry;
    }

    u64 pos = want_partial ? (u64)start : 0;
    u64 expect = want_partial ? (u64)(end - start + 1) : 0;
    for (;;) {
        if (job->state != Nx2dlState_Running || job->cancel || g_quit) {
            netConnClose(&w->conn);
            return Fetch_Stopped;
        }
        size_t want = NET_BUF_SIZE;
        if (want_partial && expect - *got_out < want) want = (size_t)(expect - *got_out);
        if (want_partial && !want) break;
        int got = netReadBody(&w->conn, &r, w->buf, want);
        if (got < 0) {
            snprintf(why, why_size, "%s", w->conn.error);
            netConnClose(&w->conn);
            return Fetch_Retry;
        }
        if (got == 0) break;
        Result rc = fsFileWrite(&job->file, (s64)pos, w->buf, (u64)got, FsWriteOption_None);
        if (R_FAILED(rc)) {
            snprintf(why, why_size, "SD write failed (%08x)", rc);
            netConnClose(&w->conn);
            return Fetch_Retry;
        }
        pos += (u64)got;
        *got_out += (u64)got;
        __atomic_fetch_add(&job->done, (u64)got, __ATOMIC_RELAXED);
    }
    if (want_partial && *got_out != expect) {
        snprintf(why, why_size, "the server stopped early");
        netConnClose(&w->conn);
        return Fetch_Retry;
    }
    if (!r.keep_alive || !r.body_done) netConnClose(&w->conn);
    return Fetch_Ok;
}

static void workerThread(void* arg) {
    Worker* w = arg;
    char* eff = malloc(2048);
    char* headers = malloc(2048);
    char* moved = malloc(2048);
    Probe* p = malloc(sizeof(Probe));
    if (!eff || !headers || !moved || !p) return;

    mutexLock(&g_lock);
    while (!g_quit) {
        Job* job = NULL;
        u32 chunk = 0;
        bool do_probe = false;
        // Starting a job comes first, then chunks of running jobs.
        for (int i = 0; i < MAX_JOBS && !job; i++) {
            Job* j = &g_jobs[i];
            if (j->used && j->state == Nx2dlState_Starting && !j->probing) {
                j->probing = true;
                job = j;
                do_probe = true;
            }
        }
        for (int i = 0; i < MAX_JOBS && !job; i++) {
            Job* j = &g_jobs[i];
            if (!j->used || j->state != Nx2dlState_Running || j->cancel || j->active >= j->conn_limit)
                continue;
            for (u32 c = 0; c < j->chunks; c++)
                if (j->map[c] == 0) {
                    j->map[c] = 1;
                    job = j;
                    chunk = c;
                    break;
                }
        }
        if (!job) {
            condvarWaitTimeout(&g_cv, &g_lock, 500000000ULL);
            continue;
        }
        job->active++;
        w->job = job;
        snprintf(eff, 2048, "%s", do_probe ? job->url : job->eff);
        snprintf(headers, 2048, "%s", job->headers);
        mutexUnlock(&g_lock);

        if (do_probe) {
            probe(&w->conn, eff, headers, p);
            mutexLock(&g_lock);
            job->probing = false;
            job->active--;
            w->job = NULL;
            if (job->cancel || job->state != Nx2dlState_Starting) {
                // Paused or cancelled meanwhile.
            } else {
                startJob(job, p);
            }
            condvarWakeAll(&g_cv);
            continue;
        }

        u64 got = 0;
        u32 retry_after = 0;
        char why[64] = "";
        moved[0] = 0;
        FetchResult fr = fetchChunk(w, job, chunk, eff, headers, &got, &retry_after, moved, 2048,
                                    why, sizeof(why));
        mutexLock(&g_lock);
        job->active--;
        w->job = NULL;
        if (fr == Fetch_Ok) {
            job->map[chunk] = 2;
            job->part[chunk] = 0;
            job->failures = 0;
            job->busy = 0;
            job->error[0] = 0;
        } else {
            job->map[chunk] = 0;
            // What was written stays: the chunk goes on from there
            // (a pause, a dropped connection), unless one stream.
            if (job->ranged) {
                s64 cs = (s64)((u64)chunk * CHUNK_SIZE), ce = cs + (s64)CHUNK_SIZE - 1;
                if (ce >= job->size) ce = job->size - 1;
                job->part[chunk] += (u32)got;
                if ((s64)job->part[chunk] > ce - cs) {  // all of it, yet not ended well: again
                    __atomic_fetch_sub(&job->done, job->part[chunk], __ATOMIC_RELAXED);
                    job->part[chunk] = 0;
                }
                // Paused or failed: kept with the job, for after a restart too.
                if (job->state == Nx2dlState_Paused || job->state == Nx2dlState_Failed) saveJob(job);
            } else {
                __atomic_fetch_sub(&job->done, got, __ATOMIC_RELAXED);
            }
        }
        if (fr == Fetch_Moved && moved[0]) {
            snprintf(job->eff, sizeof(job->eff), "%s", moved);
        } else if (fr == Fetch_Busy) {
            if (job->conn_limit > 1) {
                job->conn_limit--;
                engineLog("job %u: %s, now %u connections", job->id, why, job->conn_limit);
            }
            job->busy++;
            snprintf(job->error, sizeof(job->error), "the server is busy, trying again");
            if (job->busy > MAX_BUSY) failJob(job, why);
        } else if (fr == Fetch_Retry) {
            engineLog("job %u chunk %u: %s", job->id, chunk, why);
            if (++job->failures > MAX_FAILURES) failJob(job, why);
        }
        if (job->state == Nx2dlState_Running && !job->active) {
            bool all = true;
            for (u32 c = 0; c < job->chunks && all; c++) all = job->map[c] == 2;
            if (all) finishJob(job);
        }
        condvarWakeAll(&g_cv);
        if (fr == Fetch_Busy || fr == Fetch_Retry) {
            // Back off before this worker takes more work.
            // Busy: what the server asks, else 5 s doubling to a minute.
            u64 busy_wait = 5ULL << (job->busy < 4 ? job->busy : 4);
            u64 wait = fr == Fetch_Busy ? (retry_after ? retry_after : busy_wait)
                                        : (job->failures < 4 ? 1 : 5);
            if (wait > 120) wait = 120;
            condvarWaitTimeout(&g_cv, &g_lock, wait * 1000000000ULL);
        }
    }
    mutexUnlock(&g_lock);
    netConnClose(&w->conn);
    free(eff);
    free(headers);
    free(moved);
    free(p);
}

// ---------- the scheduler ----------

static void schedulerThread(void* arg) {
    (void)arg;
    u64 last_scan = 0, last_tick = armGetSystemTick();
    while (!g_quit) {
        u64 now = armGetSystemTick();
        if (g_scan_now || armTicksToNs(now - last_scan) > 2000000000ULL) {
            g_scan_now = false;
            last_scan = now;
            scanInbox();
        }
        mutexLock(&g_lock);
        u32 running = 0;
        for (int i = 0; i < MAX_JOBS; i++) {
            Job* j = &g_jobs[i];
            if (!j->used) continue;
            if (j->cancel && !j->active && !j->probing) {
                closeFile(j);
                char part[800];
                snprintf(part, sizeof(part), "%s.part", j->path);
                if (j->path[0]) fsFsDeleteFile(g_sd, part);
                engineLog("job %u cancelled", j->id);
                deleteJob(j);
                continue;
            }
            if ((j->state == Nx2dlState_Paused || j->state == Nx2dlState_Failed) && !j->active &&
                !j->probing)
                closeFile(j);
            if (j->state == Nx2dlState_Running || j->state == Nx2dlState_Starting) running++;
        }
        for (int i = 0; i < MAX_JOBS && running < g_cfg.max_running; i++) {
            Job* j = &g_jobs[i];
            if (j->used && j->state == Nx2dlState_Queued && !j->cancel && !j->active &&
                !j->probing) {
                j->state = Nx2dlState_Starting;
                running++;
                condvarWakeAll(&g_cv);
            }
        }
        u64 elapsed = armTicksToNs(now - last_tick);
        if (elapsed >= 1000000000ULL) {
            last_tick = now;
            for (int i = 0; i < MAX_JOBS; i++) {
                Job* j = &g_jobs[i];
                if (!j->used) continue;
                if (j->state != Nx2dlState_Running) {
                    j->speed = 0;
                    j->last_done = j->done;
                    continue;
                }
                u64 d = j->done;
                u64 delta = d > j->last_done ? d - j->last_done : 0;
                // Nothing for a minute while connections are open: they
                // are dropped and their chunks fetched again.
                if (delta || !j->last_moved || !j->active) j->last_moved = now;
                else if (armTicksToNs(now - j->last_moved) > 60000000000ULL) {
                    engineLog("job %u: no data for a minute, reconnecting", j->id);
                    abortJobConns(j);
                    j->last_moved = now;
                }
                j->last_done = d;
                u32 inst = (u32)(delta * 1000000000ULL / elapsed);
                j->speed = j->speed ? (j->speed + inst) / 2 : inst;
                if (armTicksToNs(now - j->last_save) > SAVE_NS) saveJob(j);
            }
        }
        mutexUnlock(&g_lock);
        svcSleepThread(250000000ULL);
    }
}

// ---------- config and the public calls ----------

static void configKey(void* ctx, const char* key, const char* value) {
    (void)ctx;
    if (!strcmp(key, "max_conns")) {
        int v = atoi(value);
        g_cfg.max_conns = v < 1 ? 1 : v > MAX_WORKERS ? MAX_WORKERS : (u32)v;
    } else if (!strcmp(key, "max_running")) {
        int v = atoi(value);
        g_cfg.max_running = v < 1 ? 1 : v > 4 ? 4 : (u32)v;
    } else if (!strcmp(key, "download_dir") && value[0] == '/') {
        snprintf(g_cfg.download_dir, sizeof(g_cfg.download_dir), "%s", value);
    }
}

static const char g_default_config[] =
    "; nx2dl settings. Changes apply when the plugin starts again.\n"
    "; Connections per download (1-8). Servers that refuse more get fewer.\n"
    "max_conns = 4\n"
    "; Downloads at the same time (1-4).\n"
    "max_running = 1\n"
    "; Where new downloads go.\n"
    "download_dir = " NX2DL_DEFAULT_DIR "\n";

Result engineStart(FsFileSystem* sd) {
    g_sd = sd;
    mutexInit(&g_lock);
    mutexInit(&g_log_lock);
    condvarInit(&g_cv);
    mkdirs(NX2DL_INBOX);
    mkdirs(NX2DL_JOBS);

    char text[2048];
    if (readFile(NX2DL_CONFIG, text, sizeof(text)) >= 0)
        parseLines(text, configKey, NULL);
    else
        writeFile(NX2DL_CONFIG, g_default_config, sizeof(g_default_config) - 1);

    Result rc = sslCreateContext(&g_ssl, SslVersion_Auto);
    g_ssl_ok = R_SUCCEEDED(rc);
    engineLog("nx2dl %d started: %u connections, %u at a time, into %s (ssl %08x)", NX2DL_VERSION,
              g_cfg.max_conns, g_cfg.max_running, g_cfg.download_dir, rc);

    mutexLock(&g_lock);
    loadJobs();
    mutexUnlock(&g_lock);

    for (int i = 0; i < MAX_WORKERS; i++) {
        netConnInit(&g_workers[i].conn);
        g_workers[i].buf = malloc(NET_BUF_SIZE);
        if (!g_workers[i].buf) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        rc = threadCreate(&g_workers[i].thread, workerThread, &g_workers[i], NULL, 0x10000, 0x2C, -2);
        if (R_SUCCEEDED(rc)) rc = threadStart(&g_workers[i].thread);
        if (R_FAILED(rc)) return rc;
    }
    rc = threadCreate(&g_scheduler, schedulerThread, NULL, NULL, 0x8000, 0x2C, -2);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_scheduler);
    return rc;
}

void engineStop(void) {
    g_quit = true;
    mutexLock(&g_lock);
    for (int i = 0; i < MAX_WORKERS; i++) netConnAbort(&g_workers[i].conn);
    condvarWakeAll(&g_cv);
    mutexUnlock(&g_lock);
    for (int i = 0; i < MAX_WORKERS; i++) {
        threadWaitForExit(&g_workers[i].thread);
        threadClose(&g_workers[i].thread);
    }
    threadWaitForExit(&g_scheduler);
    threadClose(&g_scheduler);
    mutexLock(&g_lock);
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used) {
            saveJob(&g_jobs[i]);
            closeFile(&g_jobs[i]);
        }
    mutexUnlock(&g_lock);
    if (g_ssl_ok) sslContextClose(&g_ssl);
}

void engineSummary(Nx2dlSummary* out) {
    memset(out, 0, sizeof(*out));
    out->version = NX2DL_VERSION;
    mutexLock(&g_lock);
    for (int i = 0; i < MAX_JOBS; i++) {
        Job* j = &g_jobs[i];
        if (!j->used) continue;
        out->job_count++;
        if (j->state == Nx2dlState_Running || j->state == Nx2dlState_Starting) {
            out->running++;
            out->speed += j->speed;
        }
        if (j->state == Nx2dlState_Queued) out->queued++;
        if (j->state <= Nx2dlState_Paused) {
            out->done += j->done;
            if (j->size < 0 || out->total < 0)
                out->total = -1;
            else
                out->total += j->size;
        }
    }
    mutexUnlock(&g_lock);
}

bool engineJob(u32 index, Nx2dlJobInfo* out) {
    memset(out, 0, sizeof(*out));
    bool found = false;
    mutexLock(&g_lock);
    // Oldest first: by id.
    u32 n = 0;
    for (u32 id = 0, last = 0; !found; last = id) {
        Job* best = NULL;
        for (int i = 0; i < MAX_JOBS; i++)
            if (g_jobs[i].used && g_jobs[i].id > last && (!best || g_jobs[i].id < best->id))
                best = &g_jobs[i];
        if (!best) break;
        id = best->id;
        if (n++ == index) {
            out->id = best->id;
            out->state = (u8)best->state;
            out->conns = (u8)best->active;
            out->speed = best->speed;
            out->done = best->done;
            out->size = best->size;
            snprintf(out->name, sizeof(out->name), "%s", best->name[0] ? best->name : best->url);
            found = true;
        }
    }
    mutexUnlock(&g_lock);
    return found;
}

static Job* findJob(u32 id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static void abortJobConns(Job* job) {
    if (!g_workers[0].buf) return;  // not started yet
    for (int i = 0; i < MAX_WORKERS; i++)
        if (g_workers[i].job == job) netConnAbort(&g_workers[i].conn);
}

void engineError(u32 id, char out[64]) {
    mutexLock(&g_lock);
    Job* j = findJob(id);
    snprintf(out, 64, "%s", j ? j->error : "");
    mutexUnlock(&g_lock);
}

static Result pauseLocked(Job* j) {
    if (j->state > Nx2dlState_Running) return 0;
    j->state = Nx2dlState_Paused;
    j->speed = 0;
    abortJobConns(j);
    engineLog("job %u paused", j->id);
    saveJob(j);
    return 0;
}

static Result resumeLocked(Job* j) {
    if (j->state != Nx2dlState_Paused && j->state != Nx2dlState_Failed) return 0;
    j->state = Nx2dlState_Queued;
    j->failures = 0;
    j->busy = 0;
    j->error[0] = 0;
    engineLog("job %u resumed", j->id);
    saveJob(j);
    condvarWakeAll(&g_cv);
    return 0;
}

Result enginePause(u32 id) {
    mutexLock(&g_lock);
    Job* j = findJob(id);
    Result rc = j ? pauseLocked(j) : MAKERESULT(Module_Libnx, LibnxError_NotFound);
    mutexUnlock(&g_lock);
    return rc;
}

Result engineResume(u32 id) {
    mutexLock(&g_lock);
    Job* j = findJob(id);
    Result rc = j ? resumeLocked(j) : MAKERESULT(Module_Libnx, LibnxError_NotFound);
    mutexUnlock(&g_lock);
    return rc;
}

Result engineCancel(u32 id) {
    mutexLock(&g_lock);
    Job* j = findJob(id);
    if (j) {
        if (j->state == Nx2dlState_Done) {
            deleteJob(j);  // the file stays: cancel of a finished job only forgets it
        } else {
            j->cancel = true;
            abortJobConns(j);
        }
    }
    mutexUnlock(&g_lock);
    return j ? 0 : MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

Result engineRemove(u32 id) {
    mutexLock(&g_lock);
    Job* j = findJob(id);
    Result rc = 0;
    if (!j)
        rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    else if (j->state == Nx2dlState_Running || j->state == Nx2dlState_Starting || j->active)
        rc = MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);  // pause it first
    else
        deleteJob(j);
    mutexUnlock(&g_lock);
    return rc;
}

void enginePauseAll(void) {
    mutexLock(&g_lock);
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used) pauseLocked(&g_jobs[i]);
    mutexUnlock(&g_lock);
}

void engineResumeAll(void) {
    mutexLock(&g_lock);
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].state == Nx2dlState_Paused) resumeLocked(&g_jobs[i]);
    mutexUnlock(&g_lock);
}

void engineScanInbox(void) {
    g_scan_now = true;
}
