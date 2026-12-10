// Switch 2 front-end: console UI, Wi-Fi/socket setup, log file.
#ifdef __SWITCH__
#include <switch.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include "server.h"
#include "usb.h"

#define LOG_DIR  "sdmc:/switch/s2xfer"
#define LOG_PATH LOG_DIR "/s2xfer.log"
#define COLS     79   // console is 80 columns; stay off the last one to avoid wrapping

// Tiered socket configs: the biggest buffers first, falling back if the
// sockets service rejects them.
static const SocketInitConfig k_sock_cfgs[] = {
    { .tcp_tx_buf_size = 0x100000, .tcp_rx_buf_size = 0x100000,
      .tcp_tx_buf_max_size = 0x400000, .tcp_rx_buf_max_size = 0x400000,
      .udp_tx_buf_size = 0x2400, .udp_rx_buf_size = 0xA500,
      .sb_efficiency = 4, .num_bsd_sessions = 3, .bsd_service_type = BsdServiceType_User },
    { .tcp_tx_buf_size = 0x40000, .tcp_rx_buf_size = 0x40000,
      .tcp_tx_buf_max_size = 0x100000, .tcp_rx_buf_max_size = 0x100000,
      .udp_tx_buf_size = 0x2400, .udp_rx_buf_size = 0xA500,
      .sb_efficiency = 4, .num_bsd_sessions = 3, .bsd_service_type = BsdServiceType_User },
    { .tcp_tx_buf_size = 0x10000, .tcp_rx_buf_size = 0x10000,
      .tcp_tx_buf_max_size = 0x40000, .tcp_rx_buf_max_size = 0x40000,
      .udp_tx_buf_size = 0x2400, .udp_rx_buf_size = 0xA500,
      .sb_efficiency = 8, .num_bsd_sessions = 3, .bsd_service_type = BsdServiceType_User },
};

static char g_ip[32] = "?";
static u32  g_ip_raw;
long gethostid(void);  // libounce socket driver; not declared without _BSD_SOURCE

static void line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void line(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[COLS] = '\0';
    printf("%s\x1b[K\n", buf);
}

static void fmt_size(char *out, size_t n, uint64_t b) {
    if (b >= (1ULL << 30))      snprintf(out, n, "%.2f GB", b / 1073741824.0);
    else if (b >= (1ULL << 20)) snprintf(out, n, "%.1f MB", b / 1048576.0);
    else if (b >= 1024)         snprintf(out, n, "%.1f KB", b / 1024.0);
    else                        snprintf(out, n, "%u B", (unsigned)b);
}

static void draw(bool wifi_ok) {
    // speed: smoothed over the last ~1 s of samples
    static uint64_t last_ms, last_done;
    static double speed;
    static char last_path[512];

    printf("\x1b[1;1H");
    line("\x1b[36;1m s2xfer %s\x1b[0m - Wi-Fi / USB file transfer for Switch 2    [+] exit", S2X_VERSION);
    line("%s", "-------------------------------------------------------------------------------");
    if (!wifi_ok)
        line(" Wi-Fi: \x1b[33;1mnot connected\x1b[0m (fine if you use the USB cable)");
    else
        line(" Wi-Fi: \x1b[33;1m%s\x1b[0m port %d %s   PC: s2x.py --host %s push ...", g_ip, S2X_PORT,
             g_st.listening ? "\x1b[32;1mready\x1b[0m" : "\x1b[31;1moff\x1b[0m", g_ip);
    switch (s2u_state()) {
    case S2U_READY:
        line(" USB:   \x1b[32;1m%s\x1b[0m   PC: s2x.py --usb push ...", g_st.usb_active ? "PC connected" : "cable connected");
        break;
    case S2U_NO_HOST:
        line(" USB:   \x1b[33;1mwaiting for cable\x1b[0m (connect the PC to the bottom USB-C port)");
        break;
    case S2U_FAILED:
        line(" USB:   \x1b[31;1munavailable\x1b[0m (see log)");
        break;
    default:
        line(" USB:   off");
    }

    s2_mutex_lock(&g_st.lock);
    char op[8], path[512], client[64];
    snprintf(op, sizeof op, "%s", g_st.op);
    snprintf(path, sizeof path, "%s", g_st.path);
    snprintf(client, sizeof client, "%s", g_st.client);
    s2_mutex_unlock(&g_st.lock);

    line(" Client: %s", g_st.connected ? client : "(none)");
    line("%s", "-------------------------------------------------------------------------------");

    uint64_t now = s2_now_ms();
    uint64_t done = g_st.cur_done, total = g_st.cur_total;
    if (strcmp(path, last_path) != 0) { snprintf(last_path, sizeof last_path, "%s", path); last_done = done; last_ms = now; speed = 0; }
    if (now - last_ms >= 500) {
        double inst = (done >= last_done) ? (done - last_done) / 1048576.0 / ((now - last_ms) / 1000.0) : 0;
        speed = speed ? speed * 0.5 + inst * 0.5 : inst;
        last_done = done; last_ms = now;
    }

    if (op[0]) {
        size_t pl = strlen(path);
        line(" \x1b[1m%-4s\x1b[0m %s", op, pl > 70 ? path + pl - 70 : path);
        char d[32], t[32];
        fmt_size(d, sizeof d, done);
        fmt_size(t, sizeof t, total);
        int pct = total ? (int)(done * 100 / total) : 0;
        char bar[41];
        int fill = pct * 40 / 100;
        for (int i = 0; i < 40; i++) bar[i] = i < fill ? '#' : '.';
        bar[40] = '\0';
        uint64_t left = total > done ? total - done : 0;
        unsigned eta = speed > 0.1 ? (unsigned)(left / 1048576.0 / speed) : 0;
        line(" [%s] %3d%%", bar, pct);
        line(" %s / %s   %.1f MB/s   ETA %u:%02u", d, t, speed, eta / 60, eta % 60);
    } else {
        line(" %s", g_st.connected ? "Idle - waiting for a command" : "Waiting for the PC (Wi-Fi or USB)...");
        line("%s", "");
        line("%s", "");
    }

    char sb[32];
    fmt_size(sb, sizeof sb, g_st.sess_bytes);
    uint64_t bms = g_st.sess_busy_ms;
    line(" Session: %llu files, %s, avg %.1f MB/s, %llu errors",
         (unsigned long long)g_st.sess_files, sb, bms ? (g_st.sess_bytes / 1048576.0) / (bms / 1000.0) : 0.0,
         (unsigned long long)g_st.sess_errors);
    line("%s", "-------------------------------------------------------------------------------");

    // last log lines (newest at the bottom)
    const int rows = 30;
    s2_mutex_lock(&g_st.lock);
    int n = g_st.log_count < rows ? g_st.log_count : rows;
    for (int i = 0; i < rows; i++) {
        if (i < rows - n) { line("%s", ""); continue; }
        int idx = (g_st.log_head - (rows - i) + S2X_LOG_LINES * 2) % S2X_LOG_LINES;
        line(" %s", g_st.log[idx]);
    }
    s2_mutex_unlock(&g_st.lock);
    line(" Log file: %s", LOG_PATH);
    consoleUpdate(NULL);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    s2_mutex_init(&g_st.lock);
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    mkdir("sdmc:/switch", 0777);
    mkdir(LOG_DIR, 0777);
    s2x_log_open(LOG_PATH);
    s2x_log("==== s2xfer %s starting ====", S2X_VERSION);

    u32 hos = hosversionGet();
    AppletType at = appletGetAppletType();
    s2x_log("HOS %u.%u.%u, applet type %d%s", HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos), (int)at,
            (at == AppletType_Application || at == AppletType_SystemApplication) ? " (application mode)" : " (applet mode: less memory)");

    // Keep the console awake and the CPU boosted while we run.
    Result rc = appletSetAutoSleepDisabled(true);
    if (R_FAILED(rc)) s2x_log("Note: could not disable auto-sleep (0x%x); keep the console active", rc);
    rc = appletSetMediaPlaybackState(true);
    if (R_FAILED(rc)) s2x_log("Note: appletSetMediaPlaybackState failed (0x%x)", rc);
    rc = appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    if (R_FAILED(rc)) s2x_log("Note: CPU boost unavailable (0x%x)", rc);

    // Sockets: biggest config that the service accepts.
    int sock_cfg = -1;
    for (int i = 0; i < (int)(sizeof k_sock_cfgs / sizeof *k_sock_cfgs); i++) {
        rc = socketInitialize(&k_sock_cfgs[i]);
        if (R_SUCCEEDED(rc)) { sock_cfg = i; break; }
        s2x_log("socketInitialize config %d failed: 0x%x", i, rc);
    }
    if (sock_cfg < 0) {
        rc = socketInitializeDefault();
        if (R_SUCCEEDED(rc)) { sock_cfg = 99; s2x_log("Using the default socket config"); }
        else s2x_log("ERROR: socketInitializeDefault failed: 0x%x", rc);
    } else {
        s2x_log("Socket config %d: TCP rx max %u KB, tx max %u KB", sock_cfg,
                k_sock_cfgs[sock_cfg].tcp_rx_buf_max_size / 1024, k_sock_cfgs[sock_cfg].tcp_tx_buf_max_size / 1024);
    }

    bool wifi_ok = false;
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        NifmInternetConnectionType type;
        u32 strength = 0;
        NifmInternetConnectionStatus status;
        rc = nifmGetInternetConnectionStatus(&type, &strength, &status);
        if (R_SUCCEEDED(rc)) {
            s2x_log("Network: type %d (1=Wi-Fi, 2=Ethernet), signal %u/3, status %d", (int)type, strength, (int)status);
            wifi_ok = true;  // any network is fine; status may be "no internet" on a LAN-only network
        } else {
            s2x_log("nifm: no network connection (0x%x)", rc);
        }
        if (R_SUCCEEDED(nifmGetCurrentIpAddress(&g_ip_raw)) && g_ip_raw) wifi_ok = true;
        nifmExit();
    }
    int transports = S2X_USB;
    if (sock_cfg >= 0) {
        struct in_addr a = { .s_addr = g_ip_raw ? (in_addr_t)g_ip_raw : (in_addr_t)gethostid() };
        snprintf(g_ip, sizeof g_ip, "%s", inet_ntoa(a));
        if (a.s_addr == 0 || a.s_addr == htonl(INADDR_LOOPBACK)) wifi_ok = false;
        s2x_log("IP address: %s", g_ip);
        transports |= S2X_TCP;
    }
    if (s2x_server_start("sdmc:", S2X_PORT, transports) != 0) s2x_log("ERROR: server failed to start; see messages above");

    printf("\x1b[2J");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        draw(wifi_ok);
        svcSleepThread(100000000LL);  // 10 fps is plenty for a status screen
    }

    s2x_log("Exiting");
    s2x_server_stop();
    if (sock_cfg >= 0) socketExit();
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    appletSetMediaPlaybackState(false);
    appletSetAutoSleepDisabled(false);
    s2x_log_close();
    consoleExit(NULL);
    return 0;
}
#endif
