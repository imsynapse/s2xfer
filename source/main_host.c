// Host (macOS/Linux) front-end: serves a local folder as if it were the SD
// card. Used to test the protocol and the PC client without a console.
//   ./s2xfer-host <root-dir> [port]
#ifndef __SWITCH__
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include "server.h"

static void on_sig(int s) { (void)s; g_st.quit = true; }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <root-dir> [port]\n", argv[0]); return 2; }
    int port = argc > 2 ? atoi(argv[2]) : S2X_PORT;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    s2_mutex_init(&g_st.lock);
    char real[1024];
    if (!realpath(argv[1], real)) { perror(argv[1]); return 1; }
    s2x_log("s2xfer %s host server, root %s", S2X_VERSION, real);
    if (s2x_server_start(real, port, S2X_TCP)) return 1;
    while (!g_st.quit) s2_sleep_ms(200);
    s2x_server_stop();
    return 0;
}
#endif
