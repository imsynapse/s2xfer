#!/usr/bin/env python3
"""S2X Browser — browse the Switch 2 SD card from a computer (macOS, Windows, Linux) over the USB-C cable (or Wi-Fi).

Runs a small server on 127.0.0.1 and opens the browser UI in a window. Needs s2xfer
running on the console. The console is held only while something is happening, so
the s2x.py command line keeps working alongside.

  s2x_browser.py              start (or bring up the running one) and open the window
  s2x_browser.py --no-open    start without opening a window (prints the URL)
"""
import ctypes
import json
import mimetypes
import os
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import webbrowser
import zipfile
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import s2x  # noqa: E402

PORT = 28281
STATE = os.path.join(s2x.CFG_DIR, "browser.json")
IDLE_RELEASE = 6.0          # seconds idle before the console is released
GONE_AFTER = 180.0          # no window polling for this long -> exit
LINK_ERRORS = (OSError, ConnectionError, struct.error)   # socket.timeout is an OSError


class NotConnected(Exception):
    pass


class BrowserGone(Exception):
    pass


def probe_usb():
    """True if the s2xfer USB device is plugged in (enumeration only, no claim)."""
    lib = s2x.load_libusb()
    if not lib:
        return None
    ctx = ctypes.c_void_p()
    if lib.libusb_init(ctypes.byref(ctx)) != 0:
        return None
    try:
        found, lst = s2x.find_usb_console(lib, ctx)
        lib.libusb_free_device_list(lst, 1)
        return bool(found)
    finally:
        lib.libusb_exit(ctx)


class Job:
    def __init__(self, kind, name, total):
        self.kind, self.name, self.total = kind, name, total
        self.done = 0
        self.t0 = time.monotonic()
        self.samples = [(self.t0, 0)]
        self.cancel = False

    def add(self, n):
        self.done += n
        now = time.monotonic()
        if now - self.samples[-1][0] > 0.25:
            self.samples.append((now, self.done))
            while len(self.samples) > 2 and now - self.samples[0][0] > 3.0:
                self.samples.pop(0)

    def as_dict(self):
        t, d = self.samples[0]
        dt = time.monotonic() - t
        rate = (self.done - d) / dt if dt > 0.3 else 0.0
        return {"kind": self.kind, "name": self.name, "done": self.done, "total": self.total, "rate": rate}


class Console:
    """One shared connection to s2xfer, opened on demand and released when idle."""

    def __init__(self):
        self.lock = threading.RLock()
        self.conn = None
        self.last_used = 0.0
        self.link = ""
        self.info = ""
        self.free = None
        self.usb_present = None
        self.note = ""
        self.job = None
        self.recovering_until = 0.0
        threading.Thread(target=self._housekeeping, daemon=True).start()

    def _open(self):
        if self.conn:
            return self.conn
        err = None
        try:
            link = s2x.UsbLink()
            try:
                c = s2x.Conn(link, hello_timeout=5.0)
            except LINK_ERRORS + (s2x.RemoteError,) as e:
                link.close()
                raise NotConnected("The console is on the USB cable but did not answer. If a transfer was just "
                                   "interrupted, the console resets the link within a minute; or restart s2xfer. "
                                   f"({e})")
        except s2x.UsbUnavailable as e:
            err = e
            c = None
        if c is None:
            hosts = []
            if os.environ.get("S2X_HOST"):
                hosts.append(os.environ["S2X_HOST"])
            try:
                with open(s2x.CFG_HOST) as f:
                    h = f.read().strip()
                if h and h not in hosts:
                    hosts.append(h)
            except OSError:
                pass
            for h in hosts:
                try:
                    c = s2x.Conn(s2x.TcpLink(h, s2x.PORT, timeout=2.5))
                    break
                except LINK_ERRORS + (s2x.RemoteError,):
                    c = None
        if c is None:
            msg = str(err) if err else "No console found."
            if isinstance(err, s2x.UsbNotFound):
                msg = "No console on the USB cable. Launch s2xfer on the Switch and plug the cable into its bottom USB-C port."
            raise NotConnected(msg)
        self.conn = c
        self.link = f"{c.link.kind} · {c.link.name}"
        self.info = c.info
        self.free = c.free
        self.note = ""
        return c

    def drop(self, why=""):
        """Close the link without QUIT (the protocol may be out of step)."""
        if self.conn:
            try:
                self.conn.link.close()
            except Exception:
                pass
        self.conn = None
        if why:
            self.note = why

    def release(self):
        if self.conn:
            self.conn.close()   # sends QUIT
            self.conn = None

    def run(self, fn):
        """Runs fn(conn) holding the console. Link errors drop the connection."""
        with self.lock:
            c = self._open()
            try:
                return fn(c)
            except BrowserGone:
                raise
            except s2x.RemoteError:
                raise
            except LINK_ERRORS as e:
                self.drop(f"Connection lost: {e}")
                raise NotConnected(f"Connection to the console was lost ({e}). Try again.")
            finally:
                self.last_used = time.monotonic()

    def refresh_free(self, c):
        try:
            _, _, v1, v2, info = c.call(s2x.HELLO)
            self.free = v2
        except s2x.RemoteError:
            pass

    def _housekeeping(self):
        n = 0
        while True:
            time.sleep(1.0)
            n += 1
            if self.conn and time.monotonic() - self.last_used > IDLE_RELEASE:
                if self.lock.acquire(blocking=False):
                    try:
                        if self.conn and time.monotonic() - self.last_used > IDLE_RELEASE:
                            self.release()
                    finally:
                        self.lock.release()
            if not self.conn and n % 2 == 0 and self.lock.acquire(blocking=False):
                try:
                    self.usb_present = probe_usb()
                finally:
                    self.lock.release()
            elif self.conn:
                self.usb_present = True if self.conn.link.kind == "USB" else self.usb_present

    def status(self):
        j = self.job
        return {
            "connected": bool(self.conn),
            "link": self.link,
            "info": self.info,
            "free": self.free,
            "usb_present": self.usb_present,
            "busy": j is not None,
            "job": j.as_dict() if j else None,
            "note": self.note,
        }


CON = Console()


# --------------------------------------------------------------------------- transfers

def put_stream(c, rfile, remote, size, job):
    c.send_req(s2x.PUT, remote, size, 0)
    c.recv_resp()
    crc, left = 0, size
    mv = memoryview(c.buf)
    while left:
        want = min(s2x.CHUNK, left)
        got = 0
        while got < want:     # whole chunks keep USB transfers in big pieces
            try:
                n = rfile.readinto(mv[got:want])
            except OSError:
                n = 0
            if not n:
                raise BrowserGone()
            got += n
        c.link.sendall(mv[:got])
        crc = zlib.crc32(mv[:got], crc)
        left -= got
        job.add(got)
    _, _, nbytes, rcrc, _ = c.recv_resp()
    if nbytes != size or rcrc != crc:
        raise s2x.RemoteError(0, f"checksum mismatch on {remote} (sent {crc:08x}, console got {rcrc:08x})")


def get_stream(c, remote, sink, job, on_size=None):
    """Streams a console file into sink(bytes). If the sink fails (browser closed),
    keeps reading and discarding so the link stays in step, then raises BrowserGone."""
    c.send_req(s2x.GET, remote, 0)
    _, _, size, off, _ = c.recv_resp()
    if on_size:
        on_size(size)       # may raise BrowserGone before any data is read: then drain below
    left = size - off
    mv = memoryview(c.buf)
    gone = False
    while left:
        n = c.link.recv_into(mv[: min(s2x.CHUNK, left)])
        if n == 0:
            raise ConnectionError("connection closed by console mid-transfer")
        left -= n
        job.add(n)
        if not gone and not job.cancel:
            try:
                sink(mv[:n])
            except OSError:
                gone = True
    if gone or job.cancel:
        raise BrowserGone()
    return size


class StreamWriter:
    """Unseekable file object for zipfile over the HTTP response."""

    def __init__(self, wfile):
        self.w = wfile
        self.pos = 0

    def write(self, b):
        self.w.write(b)
        self.pos += len(b)
        return len(b)

    def tell(self):
        return self.pos

    def flush(self):
        self.w.flush()


# --------------------------------------------------------------------------- HTTP

def norm(p):
    p = (p or "/").replace("\\", "/")
    if not p.startswith("/"):
        p = "/" + p
    parts = [x for x in p.split("/") if x and x != "."]
    if ".." in parts:
        raise s2x.RemoteError(0, "'..' is not allowed in paths")
    return "/" + "/".join(parts)


class Handler(BaseHTTPRequestHandler):
    server_version = "s2x-browser"
    protocol_version = "HTTP/1.0"

    def log_message(self, fmt, *args):
        pass

    # helpers
    def _json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _err(self, msg, code=400):
        self._json({"error": msg}, code)

    def _body_json(self):
        n = int(self.headers.get("Content-Length") or 0)
        return json.loads(self.rfile.read(n) or b"{}")

    def _authorized(self, q):
        host = (self.headers.get("Host") or "").split(":")[0]
        if host not in ("127.0.0.1", "localhost"):
            return False       # DNS-rebinding guard
        tok = self.headers.get("X-S2X-Token") or q.get("t", [""])[0]
        return secrets.compare_digest(tok, self.server.token)

    def _route(self, method):
        u = urllib.parse.urlsplit(self.path)
        q = urllib.parse.parse_qs(u.query)
        if method == "GET" and u.path in ("/", "/index.html"):
            if not self._authorized(q):
                return self._err("Open the browser from the S2X Browser app (missing or old link).", 403)
            return self._page()
        if not self._authorized(q):
            return self._err("forbidden", 403)
        self.server.last_seen = time.monotonic()
        fn = getattr(self, f"api_{method.lower()}_{u.path.strip('/').replace('api/', '', 1)}", None)
        if not fn:
            return self._err("not found", 404)
        try:
            fn(q)
        except NotConnected as e:
            self._try_err(str(e), 503)
        except s2x.RemoteError as e:
            self._try_err(str(e), 409)
        except BrowserGone:
            pass
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:  # keep the server alive; report the problem
            self._try_err(f"{type(e).__name__}: {e}", 500)

    def _try_err(self, msg, code):
        try:
            self._err(msg, code)
        except OSError:
            pass

    def do_GET(self):
        self._route("GET")

    def do_POST(self):
        self._route("POST")

    def do_PUT(self):
        self._route("PUT")

    def _page(self):
        with open(os.path.join(HERE, "browser_ui.html"), "rb") as f:
            body = f.read().replace(b"__S2X_TOKEN__", self.server.token.encode())
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'unsafe-inline'; "
                         "img-src 'self' data:")
        self.end_headers()
        self.wfile.write(body)

    # API
    def api_get_status(self, q):
        self._json(CON.status())

    def api_post_bye(self, q):
        self.server.bye_at = time.monotonic()
        self._json({})

    def api_post_quit(self, q):
        self._json({})
        threading.Thread(target=self.server.stop, daemon=True).start()

    def api_get_ls(self, q):
        path = norm(q.get("path", ["/"])[0])

        def fn(c):
            typ, ents = c.listing(path)
            if typ != s2x.T_DIR:
                raise s2x.RemoteError(0, f"{path} is not a folder")
            return ents
        ents = CON.run(fn)
        out = [{"name": n, "dir": t == s2x.T_DIR, "size": sz} for t, sz, n in ents if n]
        out.sort(key=lambda e: (not e["dir"], e["name"].lower()))
        self._json({"path": path, "entries": out, "free": CON.free, "link": CON.link})

    def api_get_info(self, q):
        def fn(c):
            CON.refresh_free(c)
        CON.run(fn)
        self._json(CON.status())

    def api_post_mkdir(self, q):
        path = norm(self._body_json().get("path"))
        CON.run(lambda c: c.mkdir(path))
        self._json({})

    def api_post_rename(self, q):
        b = self._body_json()
        old, new = norm(b.get("old")), norm(b.get("new"))
        if old == "/" or new == "/":
            raise s2x.RemoteError(0, "cannot rename the root")
        CON.run(lambda c: c.rename(old, new))
        self._json({})

    def api_post_delete(self, q):
        paths = [norm(p) for p in self._body_json().get("paths", [])]
        if "/" in paths:
            raise s2x.RemoteError(0, "cannot delete the root")

        def fn(c):
            n = 0
            for p in paths:
                n += c.delete(p, recursive=True)
            CON.refresh_free(c)
            return n
        n = CON.run(fn)
        self._json({"removed": n})

    def api_post_cancel(self, q):
        if CON.job:
            CON.job.cancel = True
        self._json({})

    def api_put_upload(self, q):
        path = norm(q.get("path", [""])[0])
        size = int(self.headers.get("Content-Length") or -1)
        if size < 0 or path == "/":
            return self._err("bad upload")
        job = Job("upload", path, size)

        def fn(c):
            CON.job = job
            try:
                parent = path.rsplit("/", 1)[0] or "/"
                if parent != "/":
                    c.mkdir(parent)
                put_stream(c, self.rfile, path, size, job)
                CON.refresh_free(c)
            finally:
                CON.job = None
        try:
            CON.run(fn)
        except BrowserGone:
            # The console is still waiting for the rest of the file. Its .s2xpart is kept and the
            # original (if any) is untouched; the console drops the link after 60 s and resets.
            with CON.lock:
                CON.drop("Upload cancelled. The console resets the cable link within a minute; "
                         "the partial file was not kept in place of anything.")
                CON.recovering_until = time.monotonic() + 65
            return
        self._json({"ok": True})

    def api_get_download(self, q):
        path = norm(q.get("path", [""])[0])
        inline = q.get("inline", ["0"])[0] == "1"
        name = path.rsplit("/", 1)[-1] or "sd"

        def fn(c):
            typ, size = c.stat(path)
            if typ == s2x.T_NONE:
                raise s2x.RemoteError(2, f"{path} does not exist")
            if typ == s2x.T_FILE:
                job = Job("download", path, size)
                CON.job = job
                try:
                    started = []

                    def on_size(sz):
                        ctype = (mimetypes.guess_type(name)[0] or "application/octet-stream") if inline \
                            else "application/octet-stream"
                        if inline and (ctype.startswith("text/") or name.lower().endswith(
                                (".log", ".ini", ".cfg", ".json", ".xml", ".txt", ".md", ".toml", ".yaml", ".yml"))):
                            ctype = "text/plain; charset=utf-8"
                        try:
                            self.send_response(200)
                            self.send_header("Content-Type", ctype)
                            self.send_header("Content-Length", str(sz))
                            disp = "inline" if inline else "attachment"
                            self.send_header("Content-Disposition",
                                             f"{disp}; filename*=UTF-8''{urllib.parse.quote(name)}")
                            self.send_header("X-Content-Type-Options", "nosniff")
                            self.send_header("Content-Security-Policy", "sandbox")
                            self.end_headers()
                            started.append(1)
                        except OSError:
                            pass   # get_stream keeps draining; sink writes will fail too

                    get_stream(c, path, self.wfile.write, job, on_size)
                finally:
                    CON.job = None
                return
            # folder: stream a zip (stored, zip64) of everything inside
            _, ents = c.listing(path, recursive=True)
            files = [(sz, n) for t, sz, n in ents if t == s2x.T_FILE]
            dirs = [n for t, sz, n in ents if t == s2x.T_DIR]
            job = Job("download", path + "/ (zip)", sum(sz for sz, _ in files))
            CON.job = job
            try:
                self.send_response(200)
                self.send_header("Content-Type", "application/zip")
                self.send_header("Content-Disposition", f"attachment; filename*=UTF-8''{urllib.parse.quote(name)}.zip")
                self.end_headers()
                w = StreamWriter(self.wfile)
                gone = False
                with zipfile.ZipFile(w, "w", zipfile.ZIP_STORED, allowZip64=True) as zf:
                    for d in dirs:
                        try:
                            di = zipfile.ZipInfo(f"{name}/{d}/", time.localtime()[:6])
                            di.external_attr = (0o40755 << 16) | 0x10
                            zf.writestr(di, b"")
                        except OSError:
                            gone = True
                            break
                    for sz, rel in files:
                        if gone or job.cancel:
                            break
                        zi = zipfile.ZipInfo(f"{name}/{rel}", time.localtime()[:6])
                        zi.compress_type = zipfile.ZIP_STORED
                        zi.external_attr = 0o100644 << 16
                        try:
                            out = zf.open(zi, "w", force_zip64=True)
                        except OSError:
                            gone = True
                            break
                        try:
                            get_stream(c, f"{path}/{rel}".replace("//", "/"), out.write, job)
                        except BrowserGone:
                            gone = True
                        try:
                            out.close()
                        except (OSError, ValueError):
                            gone = True
                    if gone:
                        raise BrowserGone()
            finally:
                CON.job = None
        CON.run(fn)


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = os.name != "nt"   # on Windows SO_REUSEADDR would let two servers share the port

    def __init__(self, addr, token):
        super().__init__(addr, Handler)
        self.token = token
        self.last_seen = time.monotonic()
        self.bye_at = 0.0
        self.stopping = False

    def stop(self):
        if self.stopping:
            return
        self.stopping = True
        with CON.lock:
            CON.release()
        try:
            os.remove(STATE)
        except OSError:
            pass
        self.shutdown()

    def watchdog(self):
        while not self.stopping:
            time.sleep(2.0)
            now = time.monotonic()
            if CON.job:
                continue
            # window closed (beacon) and nothing reopened it, or no polling for a long while
            if (self.bye_at and now - self.bye_at > 8 and self.last_seen <= self.bye_at + 0.5) or \
                    now - self.last_seen > GONE_AFTER:
                self.stop()
                return


def _chromium():
    """A Chromium-based browser that supports --app windows: (kind, path) or None."""
    if sys.platform == "darwin":
        for app in ("Google Chrome", "Microsoft Edge", "Chromium", "Brave Browser", "Vivaldi"):
            path = f"/Applications/{app}.app"
            if os.path.isdir(path) or os.path.isdir(os.path.expanduser("~" + path)):
                return "mac", app
        return None
    if sys.platform == "win32":
        roots = [os.environ.get(k, "") for k in ("ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA")]
        for rel in (r"Google\Chrome\Application\chrome.exe", r"Microsoft\Edge\Application\msedge.exe",
                    r"Chromium\Application\chrome.exe", r"BraveSoftware\Brave-Browser\Application\brave.exe"):
            for root in roots:
                if root and os.path.isfile(os.path.join(root, rel)):
                    return "exe", os.path.join(root, rel)
        for name in ("chrome", "msedge"):
            if shutil.which(name):
                return "exe", shutil.which(name)
        return None
    for name in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser",
                 "microsoft-edge", "microsoft-edge-stable", "brave-browser", "vivaldi"):
        if shutil.which(name):
            return "exe", shutil.which(name)
    return None


def open_window(url):
    """Opens the UI as an app window (no tabs or address bar) in a Chromium-based
    browser if there is one, else in the default browser. S2X_BROWSER=default
    always uses the default browser."""
    found = None if os.environ.get("S2X_BROWSER", "") == "default" else _chromium()
    args = [f"--app={url}", "--window-size=1100,760"]
    try:
        if found and found[0] == "mac":
            subprocess.Popen(["open", "-na", found[1], "--args"] + args)
            return
        if found:
            kw = {"stdin": subprocess.DEVNULL, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
            if os.name == "nt":
                kw["creationflags"] = 0x00000008 | 0x00000200   # DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP
            else:
                kw["start_new_session"] = True
            subprocess.Popen([found[1]] + args, **kw)
            return
    except OSError:
        pass
    webbrowser.open(url)


def main():
    no_open = "--no-open" in sys.argv
    if sys.stdout is None or sys.stderr is None:      # pythonw.exe on Windows: no console
        os.makedirs(s2x.CFG_DIR, exist_ok=True)
        log = open(os.path.join(s2x.CFG_DIR, "browser.log"), "a", buffering=1, encoding="utf-8")
        sys.stdout = sys.stdout or log
        sys.stderr = sys.stderr or log
    # already running? bring it up
    try:
        with open(STATE) as f:
            st = json.load(f)
        with socket.create_connection(("127.0.0.1", st["port"]), timeout=0.5):
            pass
        url = f"http://127.0.0.1:{st['port']}/?t={st['token']}"
        if no_open or sys.stdout.isatty():
            print(url)
        if not no_open:
            open_window(url)
        return 0
    except (OSError, ValueError, KeyError):
        pass
    token = secrets.token_urlsafe(24)
    try:
        srv = Server(("127.0.0.1", PORT), token)
    except OSError:
        srv = Server(("127.0.0.1", 0), token)
    port = srv.server_address[1]
    os.makedirs(s2x.CFG_DIR, exist_ok=True)
    fd = os.open(STATE, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump({"port": port, "token": token, "pid": os.getpid()}, f)
    url = f"http://127.0.0.1:{port}/?t={token}"
    if sys.stdout.isatty() or no_open:
        print(f"S2X Browser running at {url}", flush=True)
    else:
        print(f"S2X Browser running on port {port}", flush=True)
    threading.Thread(target=srv.watchdog, daemon=True).start()
    if not no_open:
        open_window(url)
    try:
        srv.serve_forever(poll_interval=0.5)
    except KeyboardInterrupt:
        pass
    finally:
        if not srv.stopping:
            srv.stopping = True
            with CON.lock:
                CON.release()
            try:
                os.remove(STATE)
            except OSError:
                pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
