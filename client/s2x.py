#!/usr/bin/env python3
"""s2x — push/pull files between a computer (macOS, Windows, Linux) and a Switch 2 running s2xfer.nro.

Python 3.8+, standard library only.

  s2x.py discover                      find the console on the LAN
  s2x.py push <local>... <remote>      upload files/folders (rsync-style trailing slash)
  s2x.py pull <remote>... <local>      download files/folders
  s2x.py ls [-r] [remote]              list
  s2x.py rm [-r] <remote>...           delete
  s2x.py mkdir <remote>...             create folders (mkdir -p)
  s2x.py mv <old> <new>                rename/move on the SD card
  s2x.py info                          server info + free space
  s2x.py hash <remote>                 CRC32 of a file on the console

Remote paths are SD-card paths: /switch/foo.nro means sdmc:/switch/foo.nro.
Link selection: --usb forces the USB cable, --host forces Wi-Fi. Otherwise the
USB cable is used when the console is plugged in (needs libusb; see README),
else $S2X_HOST, then the last host used, then UDP discovery.
"""
import argparse
import ctypes
import ctypes.util
import os
import socket
import struct
import sys
import time
import zlib

PORT = 28280
PROTO = 1
MAGIC = b"S2X1"
CHUNK = 4 << 20
PART = ".s2xpart"
RESUME_ALIGN = 1 << 20

HELLO, STAT, LIST, MKDIR, PUT, GET, DEL, HASH, RENAME, QUIT = range(1, 11)
F_REC = 1
T_NONE, T_FILE, T_DIR = 0, 1, 2

if os.name == "nt":
    CFG_DIR = os.path.join(os.environ.get("APPDATA") or os.path.expanduser("~"), "s2x")
else:
    CFG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config"), "s2x")
CFG_HOST = os.path.join(CFG_DIR, "host")


class RemoteError(Exception):
    def __init__(self, status, msg):
        super().__init__(msg)
        self.status = status


# --------------------------------------------------------------------------- formatting

def fmt_size(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024.0


def fmt_time(s):
    s = int(s)
    return f"{s // 3600}:{s // 60 % 60:02d}:{s % 60:02d}" if s >= 3600 else f"{s // 60}:{s % 60:02d}"


class Progress:
    """One-line progress for the current file plus overall totals."""

    def __init__(self, total_bytes, total_files, quiet=False):
        self.total = total_bytes
        self.files = total_files
        self.done = 0
        self.fileno = 0
        self.quiet = quiet or not sys.stderr.isatty()
        self.t0 = time.monotonic()
        self.last = 0.0
        self.samples = []  # (t, done) for a smoothed rate
        self.name = ""
        self.fdone = 0
        self.ftotal = 0

    def start_file(self, name, size, already=0):
        self.fileno += 1
        self.name, self.ftotal, self.fdone = name, size, already
        self.draw(force=True)

    def add(self, n):
        self.done += n
        self.fdone += n
        self.draw()

    def rate(self):
        now = time.monotonic()
        self.samples.append((now, self.done))
        while len(self.samples) > 2 and now - self.samples[0][0] > 3.0:
            self.samples.pop(0)
        t, d = self.samples[0]
        return (self.done - d) / (now - t) if now - t > 0.2 else 0.0

    def draw(self, force=False):
        if self.quiet:
            return
        now = time.monotonic()
        if not force and now - self.last < 0.2:
            return
        self.last = now
        r = self.rate()
        pct = 100.0 * self.done / self.total if self.total else 100.0
        eta = fmt_time((self.total - self.done) / r) if r > 0 else "--:--"
        name = self.name if len(self.name) <= 40 else "…" + self.name[-39:]
        line = (f"[{self.fileno}/{self.files}] {name}  {pct:5.1f}%  "
                f"{fmt_size(self.done)}/{fmt_size(self.total)}  {r / 1048576:6.1f} MB/s  ETA {eta}")
        cols = 120
        try:
            cols = os.get_terminal_size(sys.stderr.fileno()).columns
        except OSError:
            pass
        sys.stderr.write("\r" + line[: cols - 1].ljust(cols - 1))
        sys.stderr.flush()

    def clear(self):
        if not self.quiet:
            try:
                cols = os.get_terminal_size(sys.stderr.fileno()).columns
            except OSError:
                cols = 120
            sys.stderr.write("\r" + " " * (cols - 1) + "\r")   # no ANSI codes: works in any Windows console
            sys.stderr.flush()

    def log(self, msg):
        self.clear()
        print(msg)
        self.draw(force=True)


# --------------------------------------------------------------------------- connection

class TcpLink:
    kind = "Wi-Fi"

    def __init__(self, host, port=PORT, timeout=10.0):
        self.name = f"{host}:{port}"
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.s.settimeout(90.0)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        for opt in (socket.SO_SNDBUF, socket.SO_RCVBUF):
            for size in (4 << 20, 2 << 20, 1 << 20):
                try:
                    self.s.setsockopt(socket.SOL_SOCKET, opt, size)
                    break
                except OSError:
                    pass

    def sendall(self, data):
        self.s.sendall(data)

    def recv_into(self, mv):
        return self.s.recv_into(mv, len(mv))

    def settimeout(self, t):
        self.s.settimeout(t)

    def close(self):
        self.s.close()


# --------------------------------------------------------------------------- USB (libusb via ctypes)

USB_VID, USB_PID = 0x057E, 0x3000   # libounce usbComms default, vendor class ff/ff/ff


class _EpDesc(ctypes.Structure):
    _fields_ = [("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
                ("bEndpointAddress", ctypes.c_uint8), ("bmAttributes", ctypes.c_uint8),
                ("wMaxPacketSize", ctypes.c_uint16), ("bInterval", ctypes.c_uint8),
                ("bRefresh", ctypes.c_uint8), ("bSynchAddress", ctypes.c_uint8),
                ("extra", ctypes.c_void_p), ("extra_length", ctypes.c_int)]


class _IfDesc(ctypes.Structure):
    _fields_ = [("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
                ("bInterfaceNumber", ctypes.c_uint8), ("bAlternateSetting", ctypes.c_uint8),
                ("bNumEndpoints", ctypes.c_uint8), ("bInterfaceClass", ctypes.c_uint8),
                ("bInterfaceSubClass", ctypes.c_uint8), ("bInterfaceProtocol", ctypes.c_uint8),
                ("iInterface", ctypes.c_uint8), ("endpoint", ctypes.POINTER(_EpDesc)),
                ("extra", ctypes.c_void_p), ("extra_length", ctypes.c_int)]


class _Iface(ctypes.Structure):
    _fields_ = [("altsetting", ctypes.POINTER(_IfDesc)), ("num_altsetting", ctypes.c_int)]


class _CfgDesc(ctypes.Structure):
    _fields_ = [("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
                ("wTotalLength", ctypes.c_uint16), ("bNumInterfaces", ctypes.c_uint8),
                ("bConfigurationValue", ctypes.c_uint8), ("iConfiguration", ctypes.c_uint8),
                ("bmAttributes", ctypes.c_uint8), ("MaxPower", ctypes.c_uint8),
                ("interface", ctypes.POINTER(_Iface)),
                ("extra", ctypes.c_void_p), ("extra_length", ctypes.c_int)]


class _DevDesc(ctypes.Structure):
    _fields_ = [("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
                ("bcdUSB", ctypes.c_uint16), ("bDeviceClass", ctypes.c_uint8),
                ("bDeviceSubClass", ctypes.c_uint8), ("bDeviceProtocol", ctypes.c_uint8),
                ("bMaxPacketSize0", ctypes.c_uint8), ("idVendor", ctypes.c_uint16),
                ("idProduct", ctypes.c_uint16), ("bcdDevice", ctypes.c_uint16),
                ("iManufacturer", ctypes.c_uint8), ("iProduct", ctypes.c_uint8),
                ("iSerialNumber", ctypes.c_uint8), ("bNumConfigurations", ctypes.c_uint8)]


_libusb = None
HERE = os.path.dirname(os.path.abspath(__file__))

if sys.platform == "win32":
    LIBUSB_HINT = ("download libusb-1.0.dll (libusb.info, VS2022/MS64/dll) next to s2x.py, "
                   "or: pip install libusb")
elif sys.platform == "darwin":
    LIBUSB_HINT = "brew install libusb"
else:
    LIBUSB_HINT = "sudo apt install libusb-1.0-0 (or your distro's libusb-1.0 package)"


def _libusb_candidates():
    yield os.environ.get("S2X_LIBUSB", "")
    if sys.platform == "win32":
        yield os.path.join(HERE, "libusb-1.0.dll")
        try:   # the "libusb" package on PyPI bundles the DLL
            import importlib.util
            spec = importlib.util.find_spec("libusb")
            if spec and spec.submodule_search_locations:
                import glob
                for root in spec.submodule_search_locations:
                    # a DLL of the wrong architecture fails to load and the next one is tried
                    yield from sorted(glob.glob(os.path.join(root, "**", "libusb-1.0.dll"), recursive=True),
                                      key=lambda q: ("64" in q) != (struct.calcsize("P") == 8))
        except Exception:
            pass
        yield ctypes.util.find_library("libusb-1.0") or ""
        yield "libusb-1.0.dll"
    elif sys.platform == "darwin":
        yield ctypes.util.find_library("usb-1.0") or ""
        yield from ("/opt/homebrew/lib/libusb-1.0.0.dylib", "/usr/local/lib/libusb-1.0.0.dylib",
                    "/opt/local/lib/libusb-1.0.0.dylib")
    else:
        yield from ("libusb-1.0.so.0", ctypes.util.find_library("usb-1.0") or "")


def load_libusb():
    """Returns the libusb-1.0 library, or None if it is not installed."""
    global _libusb
    if _libusb is not None:
        return _libusb or None
    # libusb uses WINAPI (stdcall) on Windows; it only differs from cdecl on 32-bit
    loader = ctypes.WinDLL if (sys.platform == "win32" and struct.calcsize("P") == 4) else ctypes.CDLL
    for p in _libusb_candidates():
        if not p:
            continue
        try:
            lib = loader(p)
            break
        except OSError:
            continue
    else:
        _libusb = False
        return None
    vp, i, u8, u16, u32 = ctypes.c_void_p, ctypes.c_int, ctypes.c_uint8, ctypes.c_uint16, ctypes.c_uint
    lib.libusb_init.argtypes = [ctypes.POINTER(vp)]
    lib.libusb_exit.argtypes = [vp]
    lib.libusb_get_device_list.argtypes = [vp, ctypes.POINTER(ctypes.POINTER(vp))]
    lib.libusb_get_device_list.restype = ctypes.c_ssize_t
    lib.libusb_free_device_list.argtypes = [ctypes.POINTER(vp), i]
    lib.libusb_get_device_descriptor.argtypes = [vp, ctypes.POINTER(_DevDesc)]
    lib.libusb_get_active_config_descriptor.argtypes = [vp, ctypes.POINTER(ctypes.POINTER(_CfgDesc))]
    lib.libusb_get_config_descriptor.argtypes = [vp, u8, ctypes.POINTER(ctypes.POINTER(_CfgDesc))]
    lib.libusb_free_config_descriptor.argtypes = [ctypes.POINTER(_CfgDesc)]
    lib.libusb_open.argtypes = [vp, ctypes.POINTER(vp)]
    lib.libusb_close.argtypes = [vp]
    lib.libusb_claim_interface.argtypes = [vp, i]
    lib.libusb_release_interface.argtypes = [vp, i]
    lib.libusb_clear_halt.argtypes = [vp, ctypes.c_ubyte]
    lib.libusb_bulk_transfer.argtypes = [vp, ctypes.c_ubyte, ctypes.c_void_p, i, ctypes.POINTER(i), u32]
    lib.libusb_error_name.argtypes = [i]
    lib.libusb_error_name.restype = ctypes.c_char_p
    _libusb = lib
    return lib


def usb_err(lib, rc):
    return f"{lib.libusb_error_name(rc).decode()} ({rc})"


LIBUSB_ERROR_ACCESS = -3
LIBUSB_ERROR_NOT_FOUND = -5
LIBUSB_ERROR_TIMEOUT = -7
LIBUSB_ERROR_NOT_SUPPORTED = -12


def open_hint(rc):
    """What to do when libusb finds the console but cannot open it."""
    if sys.platform == "win32" and rc in (LIBUSB_ERROR_NOT_SUPPORTED, LIBUSB_ERROR_NOT_FOUND, LIBUSB_ERROR_ACCESS):
        return (" - Windows needs the WinUSB driver for it: run Zadig (zadig.akeo.ie) while s2xfer is running, "
                "pick the device 057E:3000, choose WinUSB and click Install Driver (one time only)")
    if sys.platform.startswith("linux") and rc == LIBUSB_ERROR_ACCESS:
        return (" - no permission: install the udev rule from the README "
                "(linux/50-s2xfer.rules), or run with sudo")
    return ""


def find_usb_console(lib, ctx):
    """Returns (device pointer, interface number, ep_in, ep_out) or None.
    The caller keeps the device list alive via the returned list handle."""
    lst = ctypes.POINTER(ctypes.c_void_p)()
    n = lib.libusb_get_device_list(ctx, ctypes.byref(lst))
    found = None
    for k in range(max(n, 0)):
        dev = lst[k]
        dd = _DevDesc()
        if lib.libusb_get_device_descriptor(dev, ctypes.byref(dd)) != 0:
            continue
        if (dd.idVendor, dd.idProduct) != (USB_VID, USB_PID):
            continue
        cfg = ctypes.POINTER(_CfgDesc)()
        if lib.libusb_get_active_config_descriptor(dev, ctypes.byref(cfg)) != 0 and \
                lib.libusb_get_config_descriptor(dev, 0, ctypes.byref(cfg)) != 0:
            continue
        try:
            for ii in range(cfg.contents.bNumInterfaces):
                itf = cfg.contents.interface[ii]
                for ai in range(itf.num_altsetting):
                    d = itf.altsetting[ai]
                    if d.bInterfaceClass != 0xFF:
                        continue
                    ep_in = ep_out = None
                    for ei in range(d.bNumEndpoints):
                        ep = d.endpoint[ei]
                        if ep.bmAttributes & 3 != 2:   # bulk only
                            continue
                        if ep.bEndpointAddress & 0x80:
                            ep_in = ep_in or ep.bEndpointAddress
                        else:
                            ep_out = ep_out or ep.bEndpointAddress
                    if ep_in and ep_out and not found:
                        found = (dev, d.bInterfaceNumber, ep_in, ep_out)
        finally:
            lib.libusb_free_config_descriptor(cfg)
        if found:
            break
    return found, lst


class UsbLink:
    """Bulk endpoints of the s2xfer USB interface. Both sides read exactly the
    byte counts the protocol says come next, and write each message as its own
    transfer, so packet boundaries always line up (see PROTOCOL.md)."""
    kind = "USB"

    def __init__(self):
        lib = load_libusb()
        if not lib:
            raise UsbUnavailable(f"libusb is not installed ({LIBUSB_HINT})")
        self.lib = lib
        self.ctx = ctypes.c_void_p()
        rc = lib.libusb_init(ctypes.byref(self.ctx))
        if rc != 0:
            raise UsbUnavailable(f"libusb_init failed: {usb_err(lib, rc)}")
        self.h = None
        found, lst = find_usb_console(lib, self.ctx)
        try:
            if not found:
                raise UsbNotFound("no console on USB (s2xfer not running, or cable not connected)")
            dev, self.itf, self.ep_in, self.ep_out = found
            h = ctypes.c_void_p()
            rc = lib.libusb_open(dev, ctypes.byref(h))
            if rc != 0:
                raise UsbUnavailable(f"cannot open the console's USB device: {usb_err(lib, rc)}{open_hint(rc)}")
            self.h = h
        finally:
            lib.libusb_free_device_list(lst, 1)
        rc = lib.libusb_claim_interface(self.h, self.itf)
        if rc != 0:
            self.close()
            raise UsbUnavailable(f"cannot claim the USB interface: {usb_err(lib, rc)} "
                                 "(is another s2x or USB tool using the console?)")
        self.name = f"USB {USB_VID:04x}:{USB_PID:04x}"
        self.timeout = 90.0

    def settimeout(self, t):
        self.timeout = t

    def _xfer(self, ep, ptr, n):
        got = ctypes.c_int(0)
        deadline = time.monotonic() + self.timeout
        while True:
            rc = self.lib.libusb_bulk_transfer(self.h, ep, ptr, n, ctypes.byref(got), 5000)
            if rc == 0 or (rc == LIBUSB_ERROR_TIMEOUT and got.value):
                return got.value
            if rc != LIBUSB_ERROR_TIMEOUT:
                raise ConnectionError(f"USB transfer failed: {usb_err(self.lib, rc)}")
            if time.monotonic() > deadline:
                raise socket.timeout("timed out on the USB link")

    def sendall(self, data):
        if isinstance(data, memoryview) and not data.readonly and data.contiguous:
            mv = data.cast("B")
        else:
            mv = memoryview(bytearray(data))
        total, off = len(mv), 0
        while off < total:
            n = total - off
            ptr = ctypes.addressof(ctypes.c_char.from_buffer(mv, off))
            off += self._xfer(self.ep_out, ptr, n)

    def recv_into(self, mv):
        mv = mv.cast("B") if mv.format != "B" else mv
        return self._xfer(self.ep_in, ctypes.addressof(ctypes.c_char.from_buffer(mv)), len(mv))

    def close(self):
        if self.h:
            self.lib.libusb_release_interface(self.h, self.itf)
            self.lib.libusb_close(self.h)
            self.h = None
        if self.ctx:
            self.lib.libusb_exit(self.ctx)
            self.ctx = None


class UsbUnavailable(Exception):
    pass


class UsbNotFound(UsbUnavailable):
    pass


class Conn:
    def __init__(self, link, hello_timeout=None):
        self.link = link
        self.buf = bytearray(CHUNK)
        if hello_timeout:
            link.settimeout(hello_timeout)
        st, _, v1, v2, info = self.call(HELLO)
        link.settimeout(90.0)
        if v1 != PROTO:
            raise RemoteError(0, f"server protocol {v1}, client expects {PROTO}")
        self.free = v2
        self.info = info.decode("utf-8", "replace")

    def close(self):
        try:
            self.send_req(QUIT)
            self.recv_resp()
        except Exception:
            pass
        self.link.close()

    # raw io
    def recv_exact(self, n):
        out = bytearray(n)
        mv = memoryview(out)
        got = 0
        while got < n:
            r = self.link.recv_into(mv[got:])
            if r == 0:
                raise ConnectionError("connection closed by console")
            got += r
        return bytes(out)

    def send_req(self, cmd, path="", a1=0, a2=0, flags=0, raw_path=None):
        p = raw_path if raw_path is not None else path.encode("utf-8")
        if len(p) > 4096:
            raise RemoteError(0, f"path too long: {path}")
        # header and path as separate writes: the USB side reads them separately
        self.link.sendall(MAGIC + struct.pack(">BBHQQ", cmd, flags, len(p), a1, a2))
        if p:
            self.link.sendall(p)

    def recv_resp(self, check=True):
        status, plen, v1, v2 = struct.unpack(">IIQQ", self.recv_exact(24))
        payload = self.recv_exact(plen) if plen else b""
        if status and check:
            raise RemoteError(status, payload.decode("utf-8", "replace") or os.strerror(status))
        return status, plen, v1, v2, payload

    def call(self, cmd, path="", a1=0, a2=0, flags=0, raw_path=None, check=True):
        self.send_req(cmd, path, a1, a2, flags, raw_path)
        return self.recv_resp(check)

    # commands
    def stat(self, path):
        _, _, size, typ, _ = self.call(STAT, path)
        return typ, size

    def listing(self, path, recursive=False):
        """Returns (type, [(type, size, relname)])."""
        _, _, typ, _, data = self.call(LIST, path, flags=F_REC if recursive else 0)
        out, i = [], 0
        while i + 11 <= len(data):
            t, size, nl = struct.unpack(">BQH", data[i:i + 11])
            out.append((t, size, data[i + 11:i + 11 + nl].decode("utf-8", "replace")))
            i += 11 + nl
        return typ, out

    def mkdir(self, path):
        self.call(MKDIR, path)

    def delete(self, path, recursive=False):
        return self.call(DEL, path, flags=F_REC if recursive else 0)[2]

    def rename(self, old, new):
        self.call(RENAME, raw_path=old.encode() + b"\0" + new.encode())

    def hash(self, path):
        _, _, crc, size, _ = self.call(HASH, path)
        return crc, size

    def put(self, local, remote, size, offset, prog):
        self.send_req(PUT, remote, size, offset)
        self.recv_resp()  # "ready" (or error before any data)
        crc = 0
        with open(local, "rb", buffering=0) as f:
            if offset:
                f.seek(offset)
            left = size - offset
            mv = memoryview(self.buf)
            while left:
                n = f.readinto(mv[: min(CHUNK, left)])
                if not n:
                    raise IOError(f"{local} shrank while uploading")
                self.link.sendall(mv[:n])
                crc = zlib.crc32(mv[:n], crc)
                left -= n
                prog.add(n)
        _, _, nbytes, rcrc, _ = self.recv_resp()
        if nbytes != size - offset or rcrc != crc:
            raise RemoteError(0, f"checksum mismatch on {remote} (sent {crc:08x}, console got {rcrc:08x})")
        return crc

    def get(self, remote, local_part, offset, prog):
        self.send_req(GET, remote, offset)
        _, _, size, off, _ = self.recv_resp()
        left = size - off
        mode = "r+b" if offset else "wb"
        with open(local_part, mode, buffering=0) as f:
            if offset:
                f.truncate(offset)
                f.seek(offset)
            mv = memoryview(self.buf)
            while left:
                n = self.link.recv_into(mv[: min(CHUNK, left)])
                if n == 0:
                    raise ConnectionError("connection closed by console mid-transfer")
                f.write(mv[:n])
                left -= n
                prog.add(n)
        return size


# --------------------------------------------------------------------------- host selection

def discover(timeout=1.5, want_all=False):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.settimeout(0.25)
    found = {}
    end = time.monotonic() + timeout
    targets = ["255.255.255.255"]
    try:
        # directed broadcast for the primary interface (works better on some routers)
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect(("10.255.255.255", 1))
        ip = probe.getsockname()[0]
        probe.close()
        targets.append(ip.rsplit(".", 1)[0] + ".255")
    except OSError:
        pass
    next_send = 0.0
    while time.monotonic() < end:
        if time.monotonic() >= next_send:
            for t in targets:
                try:
                    s.sendto(b"S2X?", (t, PORT))
                except OSError:
                    pass
            next_send = time.monotonic() + 0.5
        try:
            data, addr = s.recvfrom(256)
        except socket.timeout:
            continue
        if data.startswith(b"S2X!"):
            kv = dict(x.split("=", 1) for x in data.decode(errors="replace").split()[1:] if "=" in x)
            found[addr[0]] = kv
            if not want_all:
                break
    s.close()
    return found


def save_host(h):
    try:
        os.makedirs(CFG_DIR, exist_ok=True)
        with open(CFG_HOST, "w") as f:
            f.write(h + "\n")
    except OSError:
        pass


def connect_usb(required):
    """Opens the USB link. Returns a Conn, or None if no console is on USB and
    the cable was not explicitly requested."""
    try:
        link = UsbLink()
    except UsbNotFound as e:
        if required:
            sys.exit(f"s2x: {e}")
        return None
    except UsbUnavailable as e:
        if required:
            sys.exit(f"s2x: {e}")
        if "not installed" not in str(e):
            print(f"s2x: USB: {e}; trying Wi-Fi", file=sys.stderr)
        return None
    try:
        c = Conn(link, hello_timeout=5.0)
    except (OSError, RemoteError, ConnectionError, struct.error) as e:
        link.close()
        sys.exit(f"s2x: the console is on USB but did not answer ({e}).\n"
                 "     If a transfer was just interrupted, wait a minute (the console resets the link\n"
                 "     after 60 s) or restart s2xfer on the Switch, then try again.")
    return c


def connect(args):
    if args.usb or not args.host:
        c = connect_usb(required=args.usb)
        if c:
            return c
    port = args.port
    cands = []
    if args.host:
        cands.append((args.host, "--host"))
    elif os.environ.get("S2X_HOST"):
        cands.append((os.environ["S2X_HOST"], "$S2X_HOST"))
    else:
        try:
            with open(CFG_HOST) as f:
                h = f.read().strip()
            if h:
                cands.append((h, "last used"))
        except OSError:
            pass
    for h, why in cands:
        try:
            c = Conn(TcpLink(h, port, timeout=10.0 if why != "last used" else 2.0))
            save_host(h)
            return c
        except (OSError, RemoteError) as e:
            if why != "last used":
                sys.exit(f"s2x: cannot connect to {h}:{port} ({why}): {e}")
    print("s2x: looking for the console on the network…", file=sys.stderr)
    found = discover()
    if not found:
        hint = "" if load_libusb() else f" For the USB cable, install libusb first: {LIBUSB_HINT}."
        sys.exit("s2x: no console found. Is s2xfer running, and the cable plugged in or on the same Wi-Fi? "
                 "Pass --host <IP shown on the Switch screen>." + hint)
    h = next(iter(found))
    print(f"s2x: found console at {h}", file=sys.stderr)
    try:
        c = Conn(TcpLink(h, int(found[h].get("port", port))))
    except (OSError, RemoteError) as e:
        sys.exit(f"s2x: found {h} but could not connect: {e}")
    save_host(h)
    return c


# --------------------------------------------------------------------------- path helpers

def rjoin(*parts):
    out = "/".join(p.strip("/") for p in parts if p.strip("/"))
    return "/" + out


def norm_remote(p):
    if not p.startswith("/"):
        p = "/" + p
    return p


JUNK = {".DS_Store", "Thumbs.db", "desktop.ini"}


def walk_local(root):
    """Yields (relpath_posix, abspath, size) for files and (relpath, None, None) for empty dirs."""
    for dp, dns, fns in os.walk(root):
        dns[:] = sorted(d for d in dns if d != ".git")
        rel = os.path.relpath(dp, root)
        rel = "" if rel == "." else rel.replace(os.sep, "/")
        files = sorted(f for f in fns if f not in JUNK and not f.startswith("._"))
        if not files and not dns:
            yield rel, None, None
        for f in files:
            ap = os.path.join(dp, f)
            yield (rel + "/" + f if rel else f), ap, os.path.getsize(ap)


# --------------------------------------------------------------------------- push / pull

def plan_push(c, sources, dest):
    """Returns a list of (local, remote, size) and a list of remote dirs to create."""
    dest = norm_remote(dest)
    dest_is_dir_hint = dest.endswith("/")
    dtype, dsize = c.stat(dest.rstrip("/") or "/")
    multi = len(sources) > 1 or any(os.path.isdir(s) for s in sources)
    if multi and dtype == T_FILE:
        sys.exit(f"s2x: destination {dest} is a file")
    jobs, dirs = [], []
    for src in sources:
        if not os.path.exists(src):
            sys.exit(f"s2x: no such file: {src}")
        if os.path.isdir(src):
            trailing = src.endswith(("/", os.sep)) or (os.altsep and src.endswith(os.altsep))
            base = dest if trailing else rjoin(dest, os.path.basename(os.path.abspath(src)))
            for rel, ap, size in walk_local(src):
                if ap is None:
                    dirs.append(rjoin(base, rel))
                else:
                    jobs.append((ap, rjoin(base, rel), size))
        else:
            if dtype == T_DIR or dest_is_dir_hint or len(sources) > 1:
                r = rjoin(dest, os.path.basename(src))
            else:
                r = dest
            jobs.append((src, r, os.path.getsize(src)))
    return jobs, dirs


def remote_index(c, roots):
    """Map of remote path -> size for files (incl. .s2xpart) under the given roots."""
    idx = {}
    for root in roots:
        try:
            t, ents = c.listing(root, recursive=True)
        except RemoteError as e:
            if e.status == 2:  # ENOENT
                continue
            raise
        if t == T_FILE:
            idx[root] = ents[0][1] if ents else 0
            continue
        for et, size, rel in ents:
            if et == T_FILE:
                idx[rjoin(root, rel)] = size
    return idx


def common_root(paths):
    parts = [p.strip("/").split("/")[:-1] for p in paths]
    if not parts:
        return "/"
    pref = parts[0]
    for p in parts[1:]:
        i = 0
        while i < min(len(pref), len(p)) and pref[i] == p[i]:
            i += 1
        pref = pref[:i]
    return "/" + "/".join(pref)


def cmd_push(c, a):
    jobs, dirs = plan_push(c, a.src, a.dest)
    idx = {}
    if jobs and not a.overwrite:
        if len(jobs) <= 8:  # a few files: stat them instead of listing a whole folder
            for _, rp, _ in jobs:
                for q in (rp, rp + PART):
                    t, sz = c.stat(q)
                    if t == T_FILE:
                        idx[q] = sz
        else:
            idx = remote_index(c, [common_root([r for _, r, _ in jobs])])
    todo = []
    skipped = 0
    for lp, rp, size in jobs:
        have = idx.get(rp)
        part = idx.get(rp + PART)
        if have is not None and (a.skip_existing or (not a.overwrite and have == size)):
            skipped += 1
            continue
        off = 0
        if not a.overwrite and part is not None and part <= size:
            off = (part // RESUME_ALIGN) * RESUME_ALIGN
        todo.append((lp, rp, size, off))
    for d in dirs:
        c.mkdir(d)
    total = sum(s - o for _, _, s, o in todo)
    need = total
    print(f"push: {len(todo)} file(s), {fmt_size(total)} to send"
          + (f", {skipped} unchanged skipped" if skipped else "")
          + f"  (console free: {fmt_size(c.free)})")
    if need > c.free:
        sys.exit(f"s2x: not enough space on the SD card ({fmt_size(need)} needed, {fmt_size(c.free)} free)")
    big = [rp for _, rp, s, _ in todo if s >= 1 << 32]
    if big:
        print("warning: files of 4 GB or more fail on a FAT32 card: " + ", ".join(big))
    prog = Progress(total, len(todo), a.quiet)
    t0 = time.monotonic()
    errors = 0
    for lp, rp, size, off in todo:
        prog.start_file(rp, size, 0)
        try:
            if off:
                prog.log(f"resume  {rp} from {fmt_size(off)}")
            c.put(lp, rp, size, off, prog)
            if a.verify:
                crc_l = file_crc(lp)
                crc_r, rsize = c.hash(rp)
                if crc_l != crc_r or rsize != size:
                    raise RemoteError(0, f"verify failed for {rp}")
            if a.verbose:
                prog.log(f"sent    {rp}  {fmt_size(size)}")
        except RemoteError as e:
            errors += 1
            prog.log(f"ERROR   {rp}: {e}")
            if e.status == 28:  # ENOSPC
                break
    prog.clear()
    summary(t0, prog.done, len(todo) - errors, errors, skipped)
    return 1 if errors else 0


def file_crc(p):
    crc = 0
    with open(p, "rb") as f:
        while True:
            b = f.read(CHUNK)
            if not b:
                return crc
            crc = zlib.crc32(b, crc)


def summary(t0, nbytes, ok, errors, skipped):
    dt = time.monotonic() - t0
    rate = nbytes / dt / 1048576 if dt > 0 else 0
    print(f"done: {ok} file(s), {fmt_size(nbytes)} in {fmt_time(dt)} ({rate:.1f} MB/s)"
          + (f", {skipped} skipped" if skipped else "") + (f", {errors} FAILED" if errors else ""))


def cmd_pull(c, a):
    dest = a.dest
    plan = []  # (remote, local, size)
    mkdirs = []
    multi = len(a.src) > 1
    for src in a.src:
        src = norm_remote(src)
        t, ents = c.listing(src.rstrip("/") or "/", recursive=True)
        if t == T_FILE:
            if os.path.isdir(dest) or dest.endswith("/") or multi:
                lp = os.path.join(dest, os.path.basename(src))
            else:
                lp = dest
            plan.append((src, lp, ents[0][1]))
        else:
            base = dest if (src.endswith("/") or src == "/") else os.path.join(dest, os.path.basename(src.rstrip("/")))
            mkdirs.append(base)
            for et, size, rel in ents:
                lp = os.path.join(base, *rel.split("/"))
                if et == T_DIR:
                    mkdirs.append(lp)
                elif not rel.endswith(PART):
                    plan.append((rjoin(src, rel), lp, size))
    todo, skipped = [], 0
    for rp, lp, size in plan:
        if os.path.isfile(lp) and (a.skip_existing or (not a.overwrite and os.path.getsize(lp) == size)):
            skipped += 1
            continue
        off = 0
        part = lp + PART
        if not a.overwrite and os.path.isfile(part) and os.path.getsize(part) <= size:
            off = (os.path.getsize(part) // RESUME_ALIGN) * RESUME_ALIGN
        todo.append((rp, lp, size, off))
    for d in mkdirs:
        os.makedirs(d, exist_ok=True)
    total = sum(s - o for _, _, s, o in todo)
    print(f"pull: {len(todo)} file(s), {fmt_size(total)} to receive"
          + (f", {skipped} unchanged skipped" if skipped else ""))
    prog = Progress(total, len(todo), a.quiet)
    t0 = time.monotonic()
    errors = 0
    for rp, lp, size, off in todo:
        prog.start_file(rp, size)
        os.makedirs(os.path.dirname(os.path.abspath(lp)), exist_ok=True)
        part = lp + PART
        try:
            if off:
                prog.log(f"resume  {rp} from {fmt_size(off)}")
            c.get(rp, part, off, prog)
            if a.verify:
                crc_r, _ = c.hash(rp)
                if file_crc(part) != crc_r:
                    raise RemoteError(0, f"verify failed for {rp}")
            os.replace(part, lp)
            if a.verbose:
                prog.log(f"got     {lp}  {fmt_size(size)}")
        except RemoteError as e:
            errors += 1
            prog.log(f"ERROR   {rp}: {e}")
    prog.clear()
    summary(t0, prog.done, len(todo) - errors, errors, skipped)
    return 1 if errors else 0


# --------------------------------------------------------------------------- small commands

def cmd_ls(c, a):
    path = norm_remote(a.path)
    t, ents = c.listing(path.rstrip("/") or "/", recursive=a.recursive)
    if t == T_FILE:
        print(f"{ents[0][1]:>14,}  {path}")
        return 0
    nfiles = nbytes = 0
    for et, size, rel in sorted(ents, key=lambda e: e[2].lower()):
        if et == T_DIR:
            print(f"{'<dir>':>14}  {rel}/")
        else:
            nfiles += 1
            nbytes += size
            print(f"{size:>14,}  {rel}")
    print(f"{nfiles} file(s), {fmt_size(nbytes)}", file=sys.stderr)
    return 0


def cmd_rm(c, a):
    rc = 0
    for p in a.paths:
        p = norm_remote(p)
        try:
            n = c.delete(p, a.recursive)
            print(f"removed {p}" + (f" ({n} entries)" if n > 1 else ""))
        except RemoteError as e:
            print(f"s2x: rm {p}: {e}", file=sys.stderr)
            rc = 1
    return rc


def cmd_mkdir(c, a):
    for p in a.paths:
        c.mkdir(norm_remote(p))
    return 0


def cmd_mv(c, a):
    c.rename(norm_remote(a.old), norm_remote(a.new))
    return 0


def cmd_info(c, a):
    print(f"link:  {c.link.kind} ({c.link.name})")
    print(f"info:  {c.info}")
    print(f"free:  {fmt_size(c.free)}")
    return 0


def cmd_hash(c, a):
    for p in a.paths:
        crc, size = c.hash(norm_remote(p))
        print(f"{crc:08x}  {size:>14,}  {p}")
    return 0


# --------------------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(prog="s2x", description="Fast USB/Wi-Fi file transfer to/from a Switch 2 running s2xfer.")
    ap.add_argument("--host", help="console IP (shown on the Switch screen); forces Wi-Fi")
    ap.add_argument("--usb", action="store_true", help="use the USB cable (default when the console is plugged in)")
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("-q", "--quiet", action="store_true", help="no progress line")
    ap.add_argument("-v", "--verbose", action="store_true", help="print each file")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("discover", help="find consoles running s2xfer (USB and LAN)")
    for name in ("push", "pull"):
        p = sub.add_parser(name, help=f"{name} files/folders")
        p.add_argument("src", nargs="+")
        p.add_argument("dest")
        g = p.add_mutually_exclusive_group()
        g.add_argument("--overwrite", action="store_true", help="always resend everything")
        g.add_argument("--skip-existing", action="store_true", help="skip files that exist, whatever their size")
        p.add_argument("--verify", action="store_true", help="re-read each file on the console and compare CRC32")
    p = sub.add_parser("ls", help="list a remote folder")
    p.add_argument("-r", "--recursive", action="store_true")
    p.add_argument("path", nargs="?", default="/")
    p = sub.add_parser("rm", help="delete remote files/folders")
    p.add_argument("-r", "--recursive", action="store_true")
    p.add_argument("paths", nargs="+")
    p = sub.add_parser("mkdir", help="create remote folders")
    p.add_argument("paths", nargs="+")
    p = sub.add_parser("mv", help="rename/move on the console")
    p.add_argument("old")
    p.add_argument("new")
    sub.add_parser("info", help="server info and free space")
    p = sub.add_parser("hash", help="CRC32 of remote files")
    p.add_argument("paths", nargs="+")
    a = ap.parse_args()

    if a.cmd == "discover":
        lib = load_libusb()
        if lib:
            try:
                UsbLink().close()
                print("USB: console found (057e:3000)")
            except UsbNotFound:
                print("USB: no console on the cable")
            except UsbUnavailable as e:
                print(f"USB: {e}")
        else:
            print(f"USB: libusb not installed ({LIBUSB_HINT}) - cable link unavailable")
        found = discover(timeout=2.0, want_all=True)
        if not found:
            print("no consoles found (check same Wi-Fi network, s2xfer running, or use --host)")
            return 1
        for h, kv in found.items():
            print(f"{h}  port={kv.get('port')}  ver={kv.get('ver')}  busy={kv.get('busy')}")
        save_host(next(iter(found)))
        return 0

    c = connect(a)
    try:
        fn = {"push": cmd_push, "pull": cmd_pull, "ls": cmd_ls, "rm": cmd_rm, "mkdir": cmd_mkdir,
              "mv": cmd_mv, "info": cmd_info, "hash": cmd_hash}[a.cmd]
        return fn(c, a)
    except RemoteError as e:
        print(f"s2x: {e}", file=sys.stderr)
        return 1
    except (ConnectionError, socket.timeout, OSError, struct.error) as e:
        print(f"\ns2x: connection problem: {e}\n"
              "     Re-run the same command to resume (partial files are kept).", file=sys.stderr)
        return 2
    finally:
        c.close()


def fix_console_encoding():
    # Windows consoles/pipes may not be UTF-8: never crash on "…" or a non-ASCII file name
    for st in (sys.stdout, sys.stderr):
        try:
            st.reconfigure(errors="replace")
        except (AttributeError, ValueError):
            pass


if __name__ == "__main__":
    fix_console_encoding()
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\ninterrupted — re-run the same command to resume", file=sys.stderr)
        sys.exit(130)
