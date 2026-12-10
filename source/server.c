// s2xfer server: a small binary protocol over TCP or USB with a two-thread pipeline
// (network <-> storage) for large files. Portable between libounce and POSIX.
//
// Protocol (all integers big-endian), see PROTOCOL.md:
//   request : "S2X1" u8 cmd, u8 flags, u16 pathlen, u64 a1, u64 a2, path[pathlen]
//   response: u32 status (0 = OK, else errno), u32 plen, u64 v1, u64 v2, payload[plen]
//             (on error the payload is a UTF-8 message)
#include "server.h"
#include "crc32.h"
#include "usb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>

enum {
    CMD_HELLO = 1, CMD_STAT = 2, CMD_LIST = 3, CMD_MKDIR = 4, CMD_PUT = 5,
    CMD_GET = 6, CMD_DEL = 7, CMD_HASH = 8, CMD_RENAME = 9, CMD_QUIT = 10,
};
#define FLAG_RECURSIVE 1

#define MAX_PATH_IN    4096
#define MAX_FULL       1024
#define NET_CHUNK      (1024 * 1024)          // max bytes per send()/recv() call
#define IDLE_DATA_MS   (60 * 1000)            // stalled transfer -> drop client
#define IDLE_CMD_MS    (15 * 60 * 1000)       // idle between commands
#define PART_SUFFIX    ".s2xpart"
#define MAX_BUFS       16
#define USB_FD         (-1000)                // pseudo socket: the USB cable link

s2x_status g_st;

static FILE    *g_logf;
static uint64_t g_t0;
static char     g_root[256];
static int      g_port;
static int      g_lsock = -1, g_usock = -1;
static volatile int g_csock = -1;
static s2_thread g_srv_thr, g_disc_thr;
static bool     g_srv_started, g_disc_started, g_usb_started;
static s2_thread g_usb_thr;
static s2_mutex g_cmd_lock;               // one command at a time across TCP and USB
static bool     g_cmd_lock_init;
static uint8_t *g_bufs[MAX_BUFS];
static size_t   g_bufsz;
static int      g_nbuf;
static int      g_sockbuf_logged;

// ---------------------------------------------------------------------------
// logging

void s2x_log_open(const char *path) {
    // Keep the log from growing forever: start fresh when it passes 2 MiB.
    struct stat st;
    const char *mode = (stat(path, &st) == 0 && st.st_size > 2 * 1024 * 1024) ? "w" : "a";
    g_logf = fopen(path, mode);
}
void s2x_log_close(void) { if (g_logf) { fclose(g_logf); g_logf = NULL; } }

void s2x_log(const char *fmt, ...) {
    char msg[S2X_LOG_WIDTH];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (!g_t0) g_t0 = s2_now_ms();
    uint64_t t = s2_now_ms() - g_t0;

    s2_mutex_lock(&g_st.lock);
    char *line = g_st.log[g_st.log_head];
    snprintf(line, S2X_LOG_WIDTH, "[%5u.%01u] %.140s", (unsigned)(t / 1000), (unsigned)(t % 1000 / 100), msg);
    g_st.log_head = (g_st.log_head + 1) % S2X_LOG_LINES;
    if (g_st.log_count < S2X_LOG_LINES) g_st.log_count++;
    g_st.log_seq++;
    if (g_logf) { fputs(line, g_logf); fputc('\n', g_logf); fflush(g_logf); }
#ifndef __SWITCH__
    fputs(line, stdout); fputc('\n', stdout); fflush(stdout);
#endif
    s2_mutex_unlock(&g_st.lock);
}

static void set_op(const char *op, const char *path, uint64_t done, uint64_t total) {
    s2_mutex_lock(&g_st.lock);
    snprintf(g_st.op, sizeof g_st.op, "%s", op);
    snprintf(g_st.path, sizeof g_st.path, "%s", path ? path : "");
    g_st.cur_done = done;
    g_st.cur_total = total;
    g_st.cur_start_ms = s2_now_ms();
    s2_mutex_unlock(&g_st.lock);
}

static void fmt_size(char *out, size_t n, uint64_t b) {
    if (b >= (1ULL << 30))      snprintf(out, n, "%.2f GB", b / 1073741824.0);
    else if (b >= (1ULL << 20)) snprintf(out, n, "%.1f MB", b / 1048576.0);
    else if (b >= 1024)         snprintf(out, n, "%.1f KB", b / 1024.0);
    else                        snprintf(out, n, "%u B", (unsigned)b);
}

// ---------------------------------------------------------------------------
// byte order helpers

static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void be64(uint8_t *p, uint64_t v) { be32(p, v >> 32); be32(p + 4, (uint32_t)v); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }

// ---------------------------------------------------------------------------
// socket I/O

static bool is_timeout(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == ETIMEDOUT || e == EINTR; }

static int recv_all(int s, void *buf, size_t len, uint32_t idle_limit_ms) {
    if (s == USB_FD) return s2u_read(buf, len, idle_limit_ms == IDLE_CMD_MS ? 0 : idle_limit_ms, &g_st.quit);
    uint8_t *p = buf;
    size_t got = 0;
    uint64_t last = s2_now_ms();
    while (got < len) {
        size_t want = len - got;
        if (want > NET_CHUNK) want = NET_CHUNK;
        ssize_t r = recv(s, p + got, want, 0);
        if (r > 0) { got += (size_t)r; last = s2_now_ms(); continue; }
        if (r == 0) return -1;  // peer closed
        if (!is_timeout(errno)) return -1;
        if (g_st.quit) return -1;
        if (s2_now_ms() - last > idle_limit_ms) { s2x_log("Timed out waiting for data"); return -1; }
    }
    return 0;
}

static int send_all(int s, const void *buf, size_t len) {
    if (s == USB_FD) return s2u_write(buf, len, IDLE_DATA_MS, &g_st.quit);
    const uint8_t *p = buf;
    size_t sent = 0;
    uint64_t last = s2_now_ms();
    while (sent < len) {
        size_t want = len - sent;
        if (want > NET_CHUNK) want = NET_CHUNK;
        ssize_t r = send(s, p + sent, want, 0);
        if (r > 0) { sent += (size_t)r; last = s2_now_ms(); continue; }
        if (r < 0 && !is_timeout(errno)) return -1;
        if (g_st.quit) return -1;
        if (s2_now_ms() - last > IDLE_DATA_MS) { s2x_log("Timed out sending data"); return -1; }
    }
    return 0;
}

static int send_resp(int s, uint32_t status, uint64_t v1, uint64_t v2, const void *payload, uint32_t plen) {
    uint8_t h[24];
    be32(h, status); be32(h + 4, plen); be64(h + 8, v1); be64(h + 16, v2);
    if (send_all(s, h, sizeof h)) return -1;
    if (plen && send_all(s, payload, plen)) return -1;
    return 0;
}

static int send_err(int s, int err, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int send_err(int s, int err, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    s2x_log("ERROR: %s", msg);
    g_st.sess_errors++;
    return send_resp(s, err ? (uint32_t)err : (uint32_t)EIO, 0, 0, msg, (uint32_t)strlen(msg));
}

// ---------------------------------------------------------------------------
// paths

// Maps a protocol path ("/switch/x.nro") to a real path ("sdmc:/switch/x.nro").
static int map_path(const char *in, char *out, size_t outsz) {
    if (in[0] != '/') return -1;
    if (strchr(in, '\\') || strchr(in, ':')) return -1;
    // reject ".." path components
    const char *p = in;
    while ((p = strstr(p, "..")) != NULL) {
        bool start = (p == in) || p[-1] == '/';
        bool end = p[2] == '\0' || p[2] == '/';
        if (start && end) return -1;
        p += 2;
    }
    int n = snprintf(out, outsz, "%s%s", g_root, in);
    if (n < 0 || (size_t)n >= outsz) return -1;
    // strip trailing slashes but keep "<root>/"
    size_t rl = strlen(g_root);
    size_t l = strlen(out);
    while (l > rl + 1 && out[l - 1] == '/') out[--l] = '\0';
    return 0;
}

static int mkdir_upto(char *full, size_t end) {
    // creates every directory component of full[0..end)
    size_t start = strlen(g_root) + 1;
    for (size_t i = start; i <= end; i++) {
        if (i == end || full[i] == '/') {
            char c = full[i];
            full[i] = '\0';
            if (i > start && mkdir(full, 0777) != 0 && errno != EEXIST) {
                struct stat st;
                if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) { full[i] = c; return -1; }
            }
            full[i] = c;
        }
    }
    return 0;
}
static int mkdir_p(char *full) { return mkdir_upto(full, strlen(full)); }
static int mkdir_parents(char *full) {
    char *slash = strrchr(full, '/');
    if (!slash) return 0;
    return mkdir_upto(full, (size_t)(slash - full));
}

// 0 = missing, 1 = file, 2 = dir
static int path_type(const char *full, uint64_t *size) {
    struct stat st;
    if (stat(full, &st) != 0) { if (size) *size = 0; return 0; }
    if (size) *size = S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
}

// ---------------------------------------------------------------------------
// directory walking (reads names first, then closes the handle before
// recursing, so deep trees never hold many directory handles open)

typedef struct { uint8_t *d; size_t len, cap; } dbuf;

static int dbuf_add(dbuf *b, const void *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 65536;
        while (nc < b->len + n) nc *= 2;
        if (nc > 256u * 1024 * 1024) return -1;
        uint8_t *nd = realloc(b->d, nc);
        if (!nd) return -1;
        b->d = nd; b->cap = nc;
    }
    memcpy(b->d + b->len, p, n);
    b->len += n;
    return 0;
}

// Collects the entry names of a directory as consecutive NUL-terminated strings.
static int read_names(const char *full, dbuf *names, int *count) {
    DIR *d = opendir(full);
    if (!d) return -1;
    struct dirent *e;
    *count = 0;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (dbuf_add(names, e->d_name, strlen(e->d_name) + 1)) { closedir(d); errno = ENOMEM; return -1; }
        (*count)++;
    }
    closedir(d);
    return 0;
}

static int list_add(dbuf *out, int type, uint64_t size, const char *rel) {
    uint8_t h[11];
    size_t nl = strlen(rel);
    if (nl > 0xFFFF) return -1;
    h[0] = (uint8_t)type;
    be64(h + 1, size);
    h[9] = (uint8_t)(nl >> 8); h[10] = (uint8_t)nl;
    if (dbuf_add(out, h, sizeof h)) return -1;
    return dbuf_add(out, rel, nl);
}

static int list_dir(const char *full, const char *rel, bool rec, dbuf *out, int depth) {
    dbuf names = {0};
    int n;
    if (read_names(full, &names, &n)) { free(names.d); return -1; }
    const char *nm = (const char *)names.d;
    for (int i = 0; i < n; i++, nm += strlen(nm) + 1) {
        char cf[MAX_FULL], cr[MAX_FULL];
        snprintf(cf, sizeof cf, "%s/%s", full, nm);
        if (rel[0]) snprintf(cr, sizeof cr, "%s/%s", rel, nm);
        else snprintf(cr, sizeof cr, "%s", nm);
        uint64_t sz;
        int t = path_type(cf, &sz);
        if (list_add(out, t, sz, cr)) { free(names.d); errno = ENOMEM; return -1; }
        if (t == 2 && rec && depth < 64 && list_dir(cf, cr, rec, out, depth + 1)) { free(names.d); return -1; }
    }
    free(names.d);
    return 0;
}

static int delete_tree(const char *full, int depth, uint64_t *count) {
    uint64_t sz;
    int t = path_type(full, &sz);
    if (t == 0) { errno = ENOENT; return -1; }
    if (t == 1) { if (unlink(full)) return -1; (*count)++; return 0; }
    if (depth > 64) { errno = ELOOP; return -1; }
    dbuf names = {0};
    int n;
    if (read_names(full, &names, &n)) { free(names.d); return -1; }
    const char *nm = (const char *)names.d;
    for (int i = 0; i < n; i++, nm += strlen(nm) + 1) {
        char cf[MAX_FULL];
        snprintf(cf, sizeof cf, "%s/%s", full, nm);
        if (delete_tree(cf, depth + 1, count)) { free(names.d); return -1; }
    }
    free(names.d);
    if (rmdir(full)) return -1;
    (*count)++;
    return 0;
}

// ---------------------------------------------------------------------------
// pipeline: a bounded ring of buffers between a producer and a consumer

typedef struct {
    s2_mutex m;
    s2_cond  cv;
    size_t   len[MAX_BUFS];
    int      n, prod, cons, count;
    bool     eof, abort;
} pipe_t;

static void pipe_init(pipe_t *p, int n) {
    memset(p, 0, sizeof *p);
    s2_mutex_init(&p->m);
    s2_cond_init(&p->cv);
    p->n = n;
}
static int pipe_get_free(pipe_t *p) {
    s2_mutex_lock(&p->m);
    while (p->count == p->n && !p->abort) s2_cond_wait(&p->cv, &p->m);
    int idx = p->abort ? -1 : p->prod;
    s2_mutex_unlock(&p->m);
    return idx;
}
static void pipe_put_full(pipe_t *p, size_t len) {
    s2_mutex_lock(&p->m);
    p->len[p->prod] = len;
    p->prod = (p->prod + 1) % p->n;
    p->count++;
    s2_cond_broadcast(&p->cv);
    s2_mutex_unlock(&p->m);
}
static int pipe_get_full(pipe_t *p, size_t *len) {
    s2_mutex_lock(&p->m);
    while (p->count == 0 && !p->eof && !p->abort) s2_cond_wait(&p->cv, &p->m);
    int idx = -1;
    if (!p->abort && p->count > 0) { idx = p->cons; *len = p->len[idx]; }
    s2_mutex_unlock(&p->m);
    return idx;
}
static void pipe_put_free(pipe_t *p) {
    s2_mutex_lock(&p->m);
    p->cons = (p->cons + 1) % p->n;
    p->count--;
    s2_cond_broadcast(&p->cv);
    s2_mutex_unlock(&p->m);
}
static void pipe_close(pipe_t *p) { s2_mutex_lock(&p->m); p->eof = true; s2_cond_broadcast(&p->cv); s2_mutex_unlock(&p->m); }
static void pipe_abort(pipe_t *p) { s2_mutex_lock(&p->m); p->abort = true; s2_cond_broadcast(&p->cv); s2_mutex_unlock(&p->m); }

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; if (w == 0) errno = EIO; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}
static int read_all(int fd, uint8_t *p, size_t n) {
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; if (r == 0) errno = EIO; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

typedef struct {
    pipe_t  *pipe;
    int      fd;
    uint32_t crc;
    int      err;        // errno of the first storage error
    uint64_t remaining;  // reader only
} io_job;

static void writer_thread(void *arg) {
    io_job *j = arg;
    size_t len;
    int idx;
    while ((idx = pipe_get_full(j->pipe, &len)) >= 0) {
        if (write_all(j->fd, g_bufs[idx], len)) {
            j->err = errno ? errno : EIO;
            pipe_abort(j->pipe);
            return;
        }
        j->crc = s2_crc32(j->crc, g_bufs[idx], len);
        g_st.cur_done += len;
        pipe_put_free(j->pipe);
    }
}

static void reader_thread(void *arg) {
    io_job *j = arg;
    while (j->remaining) {
        int idx = pipe_get_free(j->pipe);
        if (idx < 0) return;
        size_t n = j->remaining < g_bufsz ? (size_t)j->remaining : g_bufsz;
        if (read_all(j->fd, g_bufs[idx], n)) {
            j->err = errno ? errno : EIO;
            pipe_abort(j->pipe);
            return;
        }
        j->remaining -= n;
        pipe_put_full(j->pipe, n);
    }
    pipe_close(j->pipe);
}

// Reads and throws away n bytes so the stream stays in sync after an error.
static int drain(int s, uint64_t n) {
    while (n) {
        size_t c = n < g_bufsz ? (size_t)n : g_bufsz;
        if (recv_all(s, g_bufs[0], c, IDLE_DATA_MS)) return -1;
        n -= c;
    }
    return 0;
}

static void log_done(const char *op, const char *rpath, uint64_t bytes, uint64_t ms) {
    char sz[32];
    fmt_size(sz, sizeof sz, bytes);
    double mbs = ms ? (bytes / 1048576.0) / (ms / 1000.0) : 0;
    s2x_log("%s %s  %s in %.1fs (%.1f MB/s)", op, rpath, sz, ms / 1000.0, mbs);
}

// ---------------------------------------------------------------------------
// commands

static int cmd_put(int s, const char *rpath, char *full, uint64_t total, uint64_t offset) {
    char part[MAX_FULL + 16];
    snprintf(part, sizeof part, "%s%s", full, PART_SUFFIX);
    if (offset > total) return send_err(s, EINVAL, "resume offset beyond file size: %s", rpath);
    if (path_type(full, NULL) == 2) return send_err(s, EISDIR, "a folder exists with that name: %s", rpath);
    if (mkdir_parents(full)) return send_err(s, errno, "cannot create folders for %s: %s", rpath, strerror(errno));

    int fd;
    if (offset == 0) {
        fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    } else {
        struct stat st;
        if (stat(part, &st) != 0 || (uint64_t)st.st_size < offset)
            return send_err(s, ESPIPE, "partial file is shorter than the resume offset: %s", rpath);
        fd = open(part, O_WRONLY);
        if (fd >= 0 && (uint64_t)st.st_size > offset && ftruncate(fd, (off_t)offset) != 0) {
            close(fd);
            return send_err(s, errno, "cannot truncate partial file %s: %s", rpath, strerror(errno));
        }
        if (fd >= 0 && lseek(fd, (off_t)offset, SEEK_SET) < 0) {
            close(fd);
            return send_err(s, errno, "cannot seek in %s: %s", rpath, strerror(errno));
        }
    }
    if (fd < 0) return send_err(s, errno, "cannot open %s for writing: %s", rpath, strerror(errno));

    if (send_resp(s, 0, offset, 0, NULL, 0)) { close(fd); return -1; }  // "ready"

    uint64_t remaining = total - offset;
    uint64_t t0 = s2_now_ms();
    set_op("PUT", rpath, offset, total);
    if (offset) {
        char o[32];
        fmt_size(o, sizeof o, offset);
        s2x_log("Resuming %s at %s", rpath, o);
    }

    io_job job = { .fd = fd };
    if (remaining <= g_bufsz) {
        // small file: no thread, write inline
        if (remaining && recv_all(s, g_bufs[0], (size_t)remaining, IDLE_DATA_MS)) { close(fd); set_op("", "", 0, 0); return -1; }
        if (remaining && write_all(fd, g_bufs[0], (size_t)remaining)) job.err = errno ? errno : EIO;
        else { job.crc = s2_crc32(0, g_bufs[0], (size_t)remaining); g_st.cur_done += remaining; }
    } else {
        pipe_t pipe;
        pipe_init(&pipe, g_nbuf);
        job.pipe = &pipe;
        s2_thread wt;
        if (s2_thread_start(&wt, writer_thread, &job, 2)) {
            close(fd);
            s2x_log("ERROR: cannot start the SD writer thread");
            return -1;
        }
        while (remaining) {
            int idx = pipe_get_free(&pipe);
            if (idx < 0) break;  // writer failed
            size_t n = remaining < g_bufsz ? (size_t)remaining : g_bufsz;
            if (recv_all(s, g_bufs[idx], n, IDLE_DATA_MS)) {
                pipe_abort(&pipe);
                s2_thread_join(&wt);
                close(fd);
                set_op("", "", 0, 0);
                s2x_log("Connection lost during PUT %s (partial file kept for resume)", rpath);
                return -1;
            }
            pipe_put_full(&pipe, n);
            remaining -= n;
        }
        pipe_close(&pipe);
        s2_thread_join(&wt);
        if (job.err && remaining && drain(s, remaining)) { close(fd); set_op("", "", 0, 0); return -1; }
    }

    s2_fsync(fd);
    if (close(fd) != 0 && !job.err) job.err = errno ? errno : EIO;
    set_op("", "", 0, 0);
    if (job.err) {
        int e = job.err;
        return send_err(s, e, "write failed for %s: %s%s", rpath, strerror(e),
                        e == EFBIG ? " (FAT32 cannot hold files over 4 GB)" : e == ENOSPC ? " (SD card full)" : "");
    }

    if (path_type(full, NULL) == 1 && unlink(full) != 0)
        return send_err(s, errno, "cannot replace %s: %s", rpath, strerror(errno));
    if (rename(part, full) != 0)
        return send_err(s, errno, "cannot rename %s into place: %s", rpath, strerror(errno));

    uint64_t ms = s2_now_ms() - t0;
    g_st.sess_bytes += total - offset;
    g_st.sess_files++;
    g_st.sess_busy_ms += ms;
    log_done("PUT", rpath, total - offset, ms);
    return send_resp(s, 0, total - offset, job.crc, NULL, 0);
}

static int cmd_get(int s, const char *rpath, const char *full, uint64_t offset) {
    int fd = open(full, O_RDONLY);
    if (fd < 0) return send_err(s, errno, "cannot open %s: %s", rpath, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return send_err(s, EISDIR, "not a file: %s", rpath); }
    uint64_t size = (uint64_t)st.st_size;
    if (offset > size) { close(fd); return send_err(s, EINVAL, "offset beyond end of %s", rpath); }
    if (offset && lseek(fd, (off_t)offset, SEEK_SET) < 0) { close(fd); return send_err(s, errno, "seek failed: %s", rpath); }
    if (send_resp(s, 0, size, offset, NULL, 0)) { close(fd); return -1; }

    uint64_t remaining = size - offset;
    uint64_t t0 = s2_now_ms();
    set_op("GET", rpath, offset, size);
    int rc = 0;
    if (remaining <= g_bufsz) {
        if (remaining && read_all(fd, g_bufs[0], (size_t)remaining)) {
            s2x_log("ERROR: read failed for %s: %s (dropping connection)", rpath, strerror(errno));
            rc = -1;
        } else if (remaining && send_all(s, g_bufs[0], (size_t)remaining)) {
            rc = -1;
        } else {
            g_st.cur_done += remaining;
        }
    } else {
        pipe_t pipe;
        pipe_init(&pipe, g_nbuf);
        io_job job = { .pipe = &pipe, .fd = fd, .remaining = remaining };
        s2_thread rt;
        if (s2_thread_start(&rt, reader_thread, &job, 2)) { close(fd); set_op("", "", 0, 0); return -1; }
        size_t len;
        int idx;
        while ((idx = pipe_get_full(&pipe, &len)) >= 0) {
            if (send_all(s, g_bufs[idx], len)) { pipe_abort(&pipe); rc = -1; break; }
            g_st.cur_done += len;
            pipe_put_free(&pipe);
        }
        s2_thread_join(&rt);
        if (job.err) {
            s2x_log("ERROR: read failed for %s: %s (dropping connection)", rpath, strerror(job.err));
            rc = -1;
        }
    }
    close(fd);
    set_op("", "", 0, 0);
    if (rc == 0) {
        uint64_t ms = s2_now_ms() - t0;
        g_st.sess_bytes += remaining;
        g_st.sess_files++;
        g_st.sess_busy_ms += ms;
        log_done("GET", rpath, remaining, ms);
    }
    return rc;
}

static int cmd_hash(int s, const char *rpath, const char *full) {
    int fd = open(full, O_RDONLY);
    if (fd < 0) return send_err(s, errno, "cannot open %s: %s", rpath, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return send_err(s, EISDIR, "not a file: %s", rpath); }
    uint64_t size = (uint64_t)st.st_size, left = size;
    uint32_t crc = 0;
    set_op("HASH", rpath, 0, size);
    while (left) {
        size_t n = left < g_bufsz ? (size_t)left : g_bufsz;
        if (read_all(fd, g_bufs[0], n)) {
            int e = errno;
            close(fd);
            set_op("", "", 0, 0);
            return send_err(s, e, "read failed for %s: %s", rpath, strerror(e));
        }
        crc = s2_crc32(crc, g_bufs[0], n);
        left -= n;
        g_st.cur_done += n;
    }
    close(fd);
    set_op("", "", 0, 0);
    return send_resp(s, 0, crc, size, NULL, 0);
}

static int cmd_list(int s, const char *rpath, const char *full, bool rec) {
    uint64_t sz;
    int t = path_type(full, &sz);
    if (t == 0) return send_err(s, ENOENT, "not found: %s", rpath);
    dbuf out = {0};
    if (t == 1) {
        list_add(&out, 1, sz, "");
    } else {
        set_op("LIST", rpath, 0, 0);
        int r = list_dir(full, "", rec, &out, 0);
        set_op("", "", 0, 0);
        if (r) { free(out.d); return send_err(s, errno, "cannot list %s: %s", rpath, strerror(errno)); }
    }
    int rc = send_resp(s, 0, (uint64_t)t, 0, out.d, (uint32_t)out.len);
    free(out.d);
    return rc;
}

static int handle_cmd(int s, int cmd, int flags, const char *path, uint64_t a1, uint64_t a2) {
    char full[MAX_FULL];
    if (cmd != CMD_HELLO && cmd != CMD_QUIT && map_path(path, full, sizeof full))
        return send_err(s, EINVAL, "bad path: '%s' (must start with / and not contain .. or :)", path);

    switch (cmd) {
    case CMD_HELLO: {
        char info[128];
#ifdef __SWITCH__
        snprintf(info, sizeof info, "s2xfer %s Switch2 bufs=%dx%uKB", S2X_VERSION, g_nbuf, (unsigned)(g_bufsz / 1024));
#else
        snprintf(info, sizeof info, "s2xfer %s host bufs=%dx%uKB", S2X_VERSION, g_nbuf, (unsigned)(g_bufsz / 1024));
#endif
        return send_resp(s, 0, S2X_PROTO, s2_free_space(g_root[0] ? g_root : "/"), info, (uint32_t)strlen(info));
    }
    case CMD_STAT: {
        uint64_t sz;
        int t = path_type(full, &sz);
        return send_resp(s, 0, sz, (uint64_t)t, NULL, 0);
    }
    case CMD_LIST:
        return cmd_list(s, path, full, flags & FLAG_RECURSIVE);
    case CMD_MKDIR:
        if (mkdir_p(full)) return send_err(s, errno, "mkdir %s: %s", path, strerror(errno));
        return send_resp(s, 0, 0, 0, NULL, 0);
    case CMD_PUT:
        return cmd_put(s, path, full, a1, a2);
    case CMD_GET:
        return cmd_get(s, path, full, a1);
    case CMD_HASH:
        return cmd_hash(s, path, full);
    case CMD_DEL: {
        uint64_t sz, n = 0;
        int t = path_type(full, &sz);
        if (t == 0) return send_err(s, ENOENT, "not found: %s", path);
        if (strlen(full) <= strlen(g_root) + 1) return send_err(s, EPERM, "refusing to delete the SD root");
        int r;
        if (t == 2 && !(flags & FLAG_RECURSIVE)) { r = rmdir(full); n = 1; }
        else if (t == 2) r = delete_tree(full, 0, &n);
        else { r = unlink(full); n = 1; }
        if (r) return send_err(s, errno, "delete %s: %s", path, strerror(errno));
        s2x_log("Deleted %s (%llu entries)", path, (unsigned long long)n);
        return send_resp(s, 0, n, 0, NULL, 0);
    }
    case CMD_RENAME: {
        const char *to = path + strlen(path) + 1;
        char full2[MAX_FULL];
        if (map_path(to, full2, sizeof full2)) return send_err(s, EINVAL, "bad target path '%s'", to);
        if (mkdir_parents(full2) || rename(full, full2))
            return send_err(s, errno, "rename %s -> %s: %s", path, to, strerror(errno));
        s2x_log("Renamed %s -> %s", path, to);
        return send_resp(s, 0, 0, 0, NULL, 0);
    }
    case CMD_QUIT:
        send_resp(s, 0, 0, 0, NULL, 0);
        return -1;
    default:
        return send_err(s, ENOSYS, "unknown command %d", cmd);
    }
}

// ---------------------------------------------------------------------------
// connection handling

static void tune_socket(int s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    static const int sizes[] = { 4 << 20, 2 << 20, 1 << 20, 512 << 10, 256 << 10 };
    int snd = 0, rcv = 0;
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes && !rcv; i++)
        if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sizes[i], sizeof(int)) == 0) rcv = sizes[i];
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes && !snd; i++)
        if (setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sizes[i], sizeof(int)) == 0) snd = sizes[i];
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (!g_sockbuf_logged) {
        g_sockbuf_logged = 1;
        s2x_log("Socket buffers: recv %d KB, send %d KB", rcv / 1024, snd / 1024);
    }
}

// Serves commands until the peer goes away. Returns the last command seen
// (CMD_QUIT on a clean goodbye), or 0 if none.
static int handle_client(int s) {
    int last = 0;
    if (s != USB_FD) tune_socket(s);
    for (;;) {
        uint8_t h[24];
        if (recv_all(s, h, sizeof h, IDLE_CMD_MS)) break;
        if (memcmp(h, "S2X1", 4) != 0) { s2x_log("Bad request magic; closing connection"); break; }
        int cmd = h[4], flags = h[5];
        size_t plen = (size_t)h[6] << 8 | h[7];
        uint64_t a1 = rd64(h + 8), a2 = rd64(h + 16);
        if (plen > MAX_PATH_IN) break;
        char path[MAX_PATH_IN + 2];
        if (plen && recv_all(s, path, plen, IDLE_DATA_MS)) break;
        path[plen] = '\0';
        path[plen + 1] = '\0';
        last = cmd;
        s2_mutex_lock(&g_cmd_lock);
        int rc = handle_cmd(s, cmd, flags, path, a1, a2);
        s2_mutex_unlock(&g_cmd_lock);
        if (rc || cmd == CMD_QUIT) break;
    }
    return last;
}

static void server_thread(void *arg) {
    (void)arg;
    while (!g_st.quit) {
        struct pollfd pfd = { .fd = g_lsock, .events = POLLIN };
        int pr = poll(&pfd, 1, 250);
        if (pr <= 0) continue;
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int c = accept(g_lsock, (struct sockaddr *)&peer, &pl);
        if (c < 0) { s2_sleep_ms(100); continue; }
        s2_mutex_lock(&g_st.lock);
        snprintf(g_st.client, sizeof g_st.client, "%s", inet_ntoa(peer.sin_addr));
        g_st.connected = true;
        s2_mutex_unlock(&g_st.lock);
        s2x_log("Client connected: %s", g_st.client);
        uint64_t b0 = g_st.sess_bytes, f0 = g_st.sess_files, ms0 = g_st.sess_busy_ms;
        g_csock = c;
        handle_client(c);
        g_csock = -1;
        close(c);
        g_st.connected = false;
        uint64_t b = g_st.sess_bytes - b0, ms = g_st.sess_busy_ms - ms0;
        char sz[32];
        fmt_size(sz, sizeof sz, b);
        s2x_log("Client disconnected: %llu files, %s, avg %.1f MB/s",
                (unsigned long long)(g_st.sess_files - f0), sz, ms ? (b / 1048576.0) / (ms / 1000.0) : 0.0);
    }
}

// USB cable link: waits for the PC to configure the device, then serves the
// same protocol over bulk endpoints. After anything but a clean QUIT the
// interface is reset so no stale transfer is left pending.
static void usb_thread(void *arg) {
    (void)arg;
    bool announced = false;
    while (!g_st.quit) {
        if (s2u_wait_host(&g_st.quit)) break;
        if (!announced) { s2x_log("USB: cable connected, host ready"); announced = true; }
        uint64_t b0 = g_st.sess_bytes, f0 = g_st.sess_files, ms0 = g_st.sess_busy_ms;
        g_st.usb_active = true;
        int last = handle_client(USB_FD);
        g_st.usb_active = false;
        if (g_st.quit) break;
        uint64_t b = g_st.sess_bytes - b0, ms = g_st.sess_busy_ms - ms0;
        if (last) {
            char sz[32];
            fmt_size(sz, sizeof sz, b);
            s2x_log("USB session ended: %llu files, %s, avg %.1f MB/s", (unsigned long long)(g_st.sess_files - f0), sz,
                    ms ? (b / 1048576.0) / (ms / 1000.0) : 0.0);
        }
        if (last != CMD_QUIT) {
            announced = false;
            if (s2u_reset()) { s2x_log("USB: could not restart the interface; cable link stopped"); break; }
        }
    }
}

// UDP discovery: replies to "S2X?" so the PC client can find the console.
static void discovery_thread(void *arg) {
    (void)arg;
    while (!g_st.quit) {
        struct pollfd pfd = { .fd = g_usock, .events = POLLIN };
        if (poll(&pfd, 1, 250) <= 0) continue;
        char buf[64];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t r = recvfrom(g_usock, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
        if (r < 4 || memcmp(buf, "S2X?", 4) != 0) continue;
        char reply[160];
        int n = snprintf(reply, sizeof reply, "S2X! proto=%d port=%d ver=%s busy=%d", S2X_PROTO, g_port,
                         S2X_VERSION, (g_st.connected || g_st.usb_active) ? 1 : 0);
        sendto(g_usock, reply, (size_t)n, 0, (struct sockaddr *)&from, fl);
    }
}

// ---------------------------------------------------------------------------

static int alloc_buffers(void) {
    static const struct { int n; size_t sz; } tries[] = {
        { 8, 4 << 20 }, { 4, 4 << 20 }, { 8, 1 << 20 }, { 4, 512 << 10 },
    };
    for (size_t t = 0; t < sizeof tries / sizeof *tries; t++) {
        int ok = 1;
        for (int i = 0; i < tries[t].n; i++) {
            g_bufs[i] = aligned_alloc(0x1000, tries[t].sz);
            if (!g_bufs[i]) { ok = 0; break; }
        }
        if (ok) {
            g_nbuf = tries[t].n;
            g_bufsz = tries[t].sz;
            g_st.buf_count = g_nbuf;
            g_st.buf_size = g_bufsz;
            return 0;
        }
        for (int i = 0; i < MAX_BUFS; i++) { free(g_bufs[i]); g_bufs[i] = NULL; }
    }
    return -1;
}

static int start_tcp(int port) {
    g_lsock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_lsock < 0) { s2x_log("ERROR: socket(): %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(g_lsock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(g_lsock, (struct sockaddr *)&a, sizeof a) != 0) {
        s2x_log("ERROR: bind TCP port %d: %s", port, strerror(errno));
        close(g_lsock); g_lsock = -1;
        return -1;
    }
    if (listen(g_lsock, 2) != 0) {
        s2x_log("ERROR: listen: %s", strerror(errno));
        close(g_lsock); g_lsock = -1;
        return -1;
    }

    g_usock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_usock >= 0) {
        setsockopt(g_usock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(g_usock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        if (bind(g_usock, (struct sockaddr *)&a, sizeof a) != 0) {
            s2x_log("Note: UDP discovery unavailable (bind: %s); use --host on the PC", strerror(errno));
            close(g_usock); g_usock = -1;
        }
    }

    if (s2_thread_start(&g_srv_thr, server_thread, NULL, 1)) {
        s2x_log("ERROR: cannot start server thread");
        close(g_lsock); g_lsock = -1;
        return -1;
    }
    g_srv_started = true;
    if (g_usock >= 0 && s2_thread_start(&g_disc_thr, discovery_thread, NULL, -2) == 0) g_disc_started = true;
    g_st.listening = true;
    s2x_log("Listening on TCP port %d%s", port, g_disc_started ? " (+ UDP discovery)" : "");
    return 0;
}

static int start_usb(void) {
    if (s2u_init()) return -1;
    if (s2_thread_start(&g_usb_thr, usb_thread, NULL, 1)) {
        s2x_log("ERROR: cannot start USB thread");
        s2u_exit();
        return -1;
    }
    g_usb_started = true;
    s2x_log("USB: cable link enabled (057e:3000); waiting for the PC");
    return 0;
}

int s2x_server_start(const char *root, int port, int transports) {
    snprintf(g_root, sizeof g_root, "%s", root);
    g_port = port;
    if (!g_cmd_lock_init) { s2_mutex_init(&g_cmd_lock); g_cmd_lock_init = true; }
    if (alloc_buffers()) { s2x_log("ERROR: out of memory for transfer buffers"); return -1; }
    s2x_log("Pipeline: %d x %u KB buffers", g_nbuf, (unsigned)(g_bufsz / 1024));

    int ok = 0;
    if ((transports & S2X_TCP) && start_tcp(port) == 0) ok++;
    if ((transports & S2X_USB) && start_usb() == 0) ok++;
    return ok ? 0 : -1;
}

void s2x_server_stop(void) {
    g_st.quit = true;
    int c = g_csock;
    if (c >= 0) shutdown(c, SHUT_RDWR);  // unblock a transfer in progress
    if (g_srv_started) { s2_thread_join(&g_srv_thr); g_srv_started = false; }
    if (g_disc_started) { s2_thread_join(&g_disc_thr); g_disc_started = false; }
    if (g_usb_started) { s2_thread_join(&g_usb_thr); g_usb_started = false; }  // waits are sliced; exits within ~100 ms
    s2u_exit();
    if (g_lsock >= 0) { close(g_lsock); g_lsock = -1; }
    if (g_usock >= 0) { close(g_usock); g_usock = -1; }
    for (int i = 0; i < MAX_BUFS; i++) { free(g_bufs[i]); g_bufs[i] = NULL; }
    g_st.listening = false;
}
