// USB cable transport on top of libounce usbComms (usb:ds).
//
// usbCommsRead/Write block forever and hold an internal lock while they wait,
// which would make quitting the app hang. So the transfers here use the async
// calls (one URB at a time, page-aligned buffer) and wait on the completion
// event in short slices, checking for quit, cable removal and the idle limit.
// usbCommsExit() is safe to call while a URB is pending: it closes the
// interface, which cancels it.
//
// Framing rule shared with the PC client: both sides always ask for the exact
// number of bytes the protocol says comes next, and every chunk except the
// last of a message is a multiple of 512 (the high-speed bulk packet size), so
// a packet never straddles two requests.
#include "usb.h"
#include "server.h"

#ifdef __SWITCH__
#include <switch.h>
#include <string.h>
#include <stdlib.h>

#define S2U_VID       0x057e
#define S2U_PID       0x3000
#define SLICE_NS      (100ULL * 1000 * 1000)   // 100 ms
#define BOUNCE_SIZE   (1024 * 1024)            // for buffers that are not page-aligned
#define URB_MAX_START (4u * 1024 * 1024)

static bool     g_up;
static int      g_state = S2U_OFF;
static uint8_t *g_bounce;
static size_t   g_urb_max = URB_MAX_START;

static const char *state_name(UsbState s) {
    switch (s) {
    case UsbState_Detached:   return "detached";
    case UsbState_Attached:   return "attached";
    case UsbState_Powered:    return "powered";
    case UsbState_Default:    return "default";
    case UsbState_Address:    return "address";
    case UsbState_Configured: return "configured";
    case UsbState_Suspended:  return "suspended";
    default:                  return "?";
    }
}

int s2u_init(void) {
    if (g_up) return 0;
    if (!g_bounce) {
        g_bounce = aligned_alloc(0x1000, BOUNCE_SIZE);
        if (!g_bounce) { s2x_log("USB: out of memory"); g_state = S2U_FAILED; return -1; }
    }
    static const UsbCommsInterfaceInfo info = { 0xff, 0xff, 0xff };
    Result rc = usbCommsInitializeEx(1, &info, S2U_VID, S2U_PID);
    if (R_FAILED(rc)) {
        s2x_log("USB: usbCommsInitialize failed: 0x%x (module %u, desc %u)", rc, R_MODULE(rc), R_DESCRIPTION(rc));
        s2x_log("USB: usb:ds may be blocked for homebrew on this setup; Wi-Fi still works");
        g_state = S2U_FAILED;
        return -1;
    }
    usbCommsSetErrorHandling(false);
    g_up = true;
    g_state = S2U_NO_HOST;
    return 0;
}

void s2u_exit(void) {
    if (g_up) { usbCommsExit(); g_up = false; }
    g_state = S2U_OFF;
}

int s2u_reset(void) {
    s2u_exit();
    svcSleepThread(200ULL * 1000 * 1000);  // let the PC notice the disconnect
    return s2u_init();
}

int s2u_state(void) { return g_state; }

static UsbState cur_state(void) {
    UsbState s = UsbState_Detached;
    if (R_FAILED(usbDsGetState(&s))) s = UsbState_Detached;
    return s;
}

int s2u_wait_host(volatile bool *quit) {
    UsbState last = (UsbState)-1;
    while (!*quit) {
        UsbState s = cur_state();
        if (s != last) {
            if (last != (UsbState)-1 || s != UsbState_Configured)
                s2x_log("USB: state %s", state_name(s));
            last = s;
        }
        if (s == UsbState_Configured) { g_state = S2U_READY; return 0; }
        g_state = S2U_NO_HOST;
        svcSleepThread(SLICE_NS);
    }
    return -1;
}

// One URB: posts it and waits for completion. Returns bytes transferred, or -1.
static long one_urb(bool rd, void *buf, size_t len, uint32_t idle_ms, volatile bool *quit) {
    u32 urb = 0;
    Result rc;
    for (;;) {
        size_t n = len < g_urb_max ? len : g_urb_max;
        rc = rd ? usbCommsReadAsync(buf, n, &urb, 0) : usbCommsWriteAsync(buf, n, &urb, 0);
        if (R_SUCCEEDED(rc)) { len = n; break; }
        if (n > 0x1000) {  // the service may cap the URB size; halve and retry
            g_urb_max = (n / 2) & ~(size_t)0xfff;
            s2x_log("USB: %s of %u KB rejected (0x%x); using %u KB transfers", rd ? "read" : "write",
                    (unsigned)(n / 1024), rc, (unsigned)(g_urb_max / 1024));
            continue;
        }
        s2x_log("USB: posting %s failed: 0x%x", rd ? "read" : "write", rc);
        return -1;
    }
    Event *ev = rd ? usbCommsGetReadCompletionEvent(0) : usbCommsGetWriteCompletionEvent(0);
    uint64_t waited = 0;
    for (;;) {
        rc = eventWait(ev, SLICE_NS);
        if (R_SUCCEEDED(rc)) break;
        if (*quit) return -1;
        UsbState s = cur_state();
        if (s != UsbState_Configured && s != UsbState_Suspended) {
            s2x_log("USB: cable or host gone (state %s)", state_name(s));
            g_state = S2U_NO_HOST;
            return -1;
        }
        waited += SLICE_NS / 1000000;
        if (idle_ms && waited >= idle_ms) { s2x_log("USB: timed out %s", rd ? "waiting for data" : "sending data"); return -1; }
    }
    u32 got = 0;
    rc = rd ? usbCommsGetReadResult(urb, &got, 0) : usbCommsGetWriteResult(urb, &got, 0);
    if (R_FAILED(rc)) { s2x_log("USB: %s failed: 0x%x", rd ? "read" : "write", rc); return -1; }
    return (long)got;
}

static int xfer(bool rd, uint8_t *p, size_t len, uint32_t idle_ms, volatile bool *quit) {
    if (!g_up) return -1;
    size_t done = 0;
    while (done < len) {
        size_t left = len - done;
        uint8_t *q = p + done;
        bool bounce = ((uintptr_t)q & 0xfff) != 0;
        size_t n = left;
        if (bounce && n > BOUNCE_SIZE) n = BOUNCE_SIZE;
        if (n < left) n &= ~(size_t)4095;  // non-final chunks: whole packets (512 HS / 1024 SS)
        if (bounce && !rd) memcpy(g_bounce, q, n);
        long got = one_urb(rd, bounce ? g_bounce : q, n, idle_ms, quit);
        if (got < 0) return -1;
        if (got == 0 && !rd) { s2x_log("USB: write sent nothing"); return -1; }
        if (bounce && rd) memcpy(q, g_bounce, (size_t)got);
        done += (size_t)got;
        // A short read means the host ended its transfer early; keep reading
        // for the rest (the client sends each message in one go, so this is rare).
    }
    return 0;
}

int s2u_read(void *buf, size_t len, uint32_t idle_ms, volatile bool *quit) { return xfer(true, buf, len, idle_ms, quit); }
int s2u_write(const void *buf, size_t len, uint32_t idle_ms, volatile bool *quit) { return xfer(false, (uint8_t *)buf, len, idle_ms, quit); }

#else  // host build: no USB device mode

int  s2u_init(void) { return -1; }
void s2u_exit(void) {}
int  s2u_reset(void) { return -1; }
int  s2u_wait_host(volatile bool *quit) { (void)quit; return -1; }
int  s2u_state(void) { return S2U_OFF; }
int  s2u_read(void *b, size_t l, uint32_t i, volatile bool *q) { (void)b; (void)l; (void)i; (void)q; return -1; }
int  s2u_write(const void *b, size_t l, uint32_t i, volatile bool *q) { (void)b; (void)l; (void)i; (void)q; return -1; }

#endif
