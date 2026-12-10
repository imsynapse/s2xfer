#pragma once
#include "platform.h"

#define S2X_VERSION      "1.0.0"
#define S2X_PROTO        1
#define S2X_PORT         28280      // TCP (commands/data) and UDP (discovery)

#define S2X_LOG_LINES    64
#define S2X_LOG_WIDTH    160

// Shared state read by the UI. Counters are written by worker threads without
// the lock (aligned 64-bit stores); strings and the log ring use the lock.
typedef struct {
    s2_mutex lock;

    volatile bool quit;          // set by the UI to stop everything
    volatile bool listening;
    volatile bool connected;     // a TCP client is connected
    volatile bool usb_active;    // the USB link is serving a host
    char client[64];

    char op[8];                  // "PUT", "GET", "HASH", "LIST", "" = idle
    char path[512];
    volatile uint64_t cur_done, cur_total;
    volatile uint64_t cur_start_ms;

    volatile uint64_t sess_bytes;     // payload bytes moved, all files
    volatile uint64_t sess_files;
    volatile uint64_t sess_busy_ms;   // time spent inside transfers
    volatile uint64_t sess_errors;

    char log[S2X_LOG_LINES][S2X_LOG_WIDTH];
    int  log_head;               // next slot to write
    int  log_count;
    volatile uint32_t log_seq;   // bumps on every new line

    size_t buf_size;             // pipeline buffer size actually allocated
    int    buf_count;
} s2x_status;

extern s2x_status g_st;

// Printf-style log to the on-screen ring, the log file, and stdout (host).
void s2x_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Optional log file (opened by the front-end). NULL = none.
void s2x_log_open(const char *path);
void s2x_log_close(void);

// root: path prefix that maps protocol "/" (e.g. "sdmc:" on Switch, or a host
// directory). Starts the TCP server + UDP discovery and/or the USB link.
// transports: S2X_TCP and/or S2X_USB. Returns 0 if at least one started.
#define S2X_TCP 1
#define S2X_USB 2
int  s2x_server_start(const char *root, int port, int transports);
void s2x_server_stop(void);
