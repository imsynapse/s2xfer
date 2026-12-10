#pragma once
// USB cable transport (Switch side). Same S2X1 protocol as TCP, carried over
// one pair of bulk endpoints of a vendor-specific interface (057e:3000, class
// ff/ff/ff, the libounce usbComms default). Only built for the console; the
// host build gets stubs that report "unavailable".
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum { S2U_OFF = 0, S2U_FAILED, S2U_NO_HOST, S2U_READY };

// Brings up usb:ds. Returns 0 or -1 (the Result is logged).
int  s2u_init(void);
void s2u_exit(void);
// Tears down and re-creates the interface: cancels any transfer in flight and
// makes the PC see a fresh device. Returns 0 or -1.
int  s2u_reset(void);
// Waits until a host has configured the device. Returns 0 when ready, -1 when
// *quit becomes true.
int  s2u_wait_host(volatile bool *quit);
// Current state for the UI (S2U_*).
int  s2u_state(void);
// Exact-length transfers. idle_ms = 0 waits without a time limit (but still
// fails on cable removal or *quit). Return 0 on success, -1 on failure; after a
// failure a transfer may still be pending, so call s2u_reset() before reuse.
int  s2u_read(void *buf, size_t len, uint32_t idle_ms, volatile bool *quit);
int  s2u_write(const void *buf, size_t len, uint32_t idle_ms, volatile bool *quit);
