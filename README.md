# s2xfer — fast USB-C / Wi-Fi file transfer for a modded Switch 2

Move files between a computer (macOS, Windows or Linux) and the Switch 2 SD card over a **USB-C cable** or
Wi-Fi without taking the card out. `s2xfer.nro` runs on the console (libounce, launched from hbmenu);
`client/s2x.py` runs on the computer (Python 3.8+, no extra Python packages).

## Computer setup

The Wi-Fi link needs only Python 3. The USB-C cable link also needs **libusb**:

| OS | Install libusb | Run the client as |
|---|---|---|
| macOS | `brew install libusb` | `./s2x.py …` |
| Linux | `sudo apt install libusb-1.0-0` (Fedora: `libusb1`, Arch: `libusb`), then the udev rule below | `./s2x.py …` |
| Windows | `py -m pip install libusb` (or put `libusb-1.0.dll` next to `s2x.py`), then bind WinUSB with Zadig (below) | `s2x …` (uses `s2x.cmd`) or `py s2x.py …` |

`S2X_LIBUSB=/path/to/libusb-1.0.{dylib,so,dll}` overrides where the client looks for libusb.

**Linux: USB permissions.** Without this you need `sudo` for the cable link:

```bash
sudo cp linux/50-s2xfer.rules /etc/udev/rules.d/ && sudo udevadm control --reload && sudo udevadm trigger
```

**Windows: WinUSB driver (once).** Windows has no driver for s2xfer's USB device, so libusb cannot open it
until you bind WinUSB to it:

1. Start s2xfer on the console and plug in the cable, so the device shows up.
2. Run [Zadig](https://zadig.akeo.ie/), choose *Options → List All Devices*, and pick the device with USB ID
   **057E 3000** (it may be called "s2xfer" or "Nintendo Switch"). Do **not** pick `057E 201D`, the console's
   own MTP mode.
3. Choose **WinUSB** as the driver and click *Install Driver* (or *Replace Driver*).

Built for big pushes (hundreds-of-MB `.nro`, multi-GB `.rpf` folders) and pulling logs back.

## Quick start: USB-C cable (recommended)

The cable goes straight from the computer to the console, so a slow Wi-Fi path (e.g. an ESP32 extender) does not matter,
and nothing touches the internet.

1. Copy `s2xfer.nro` to `sdmc:/switch/s2xfer.nro`.
2. Plug a USB-C data cable (not a charge-only one) from the computer into the console's **bottom USB-C port**
   (undocked).
3. Launch **s2xfer** from hbmenu. The screen shows a `USB:` line: `waiting for cable`, then `cable connected`.
4. On the computer, in this repository's `client` folder:

```bash
cd switch2-transfer/client
```

```bash
./s2x.py --usb info
```

(On Windows: `s2x --usb info`.)

All commands below work the same over the cable. Without `--usb` or `--host` the client tries the cable first and
falls back to Wi-Fi; `info` prints which link it used.

Why it did nothing before: with no app running, the console's USB port only offers the system's own MTP mode
(USB ID `057e:201d`), which is the Switch's media mode, not a file-transfer server. s2xfer replaces it with its own
USB device (`057e:3000`) while it runs and gives it back when you quit. Media-transfer tools (Android File Transfer,
Windows Explorer's MTP view) may grab the MTP mode; that does not affect s2xfer.

## Quick start: Wi-Fi

1. Copy `s2xfer.nro` to `sdmc:/switch/s2xfer.nro` (once — after that, update it with s2xfer itself).
2. On the Switch, open hbmenu and launch **s2xfer**. The screen shows the console's IP, e.g. `192.168.1.42:28280`.
   - If your setup can launch hbmenu through a game (title override) rather than as an applet, do that:
     you get more memory for buffers. Applet mode works too, maybe with smaller buffers; the log shows the mode
     and buffer size.
3. On the computer:

```bash
cd switch2-transfer/client
```

```bash
./s2x.py --host 192.168.1.42 info
```

After one successful `--host`, the IP is remembered (`~/.config/s2x/host`; Windows: `%APPDATA%\s2x\host`), so later commands need no `--host`.
`./s2x.py discover` also tries to find the console on the LAN by UDP broadcast.

Press **+** on the Switch to quit.

## S2X Browser (point-and-click file browser)

A file-manager window for the SD card, over the cable or Wi-Fi. Start s2xfer on the Switch, then:

- **any OS:** run `python3 client/s2x_browser.py` (`--no-open` just prints the URL)
- **Windows:** double-click `client\s2x-browser.cmd`
- **macOS:** run `client/make_app.sh` once to build **S2X Browser.app** (re-run it after moving the folder),
  then double-click the app

It opens as an app window in Chrome, Edge, Chromium, Brave or Vivaldi, whichever it finds (set
`S2X_BROWSER=default` to use your default browser instead). What it does:

- browse folders, sort by name or size, filter, breadcrumbs; double-click to open folders and preview text and images
- upload files or whole folders: drag them onto the window, or use **Upload files** / **Upload folder**. It asks
  before overwriting, and warns about files of 4 GB or more (FAT32 can't hold them)
- download files, or folders as a .zip; new folder, rename, delete, copy path (right-click menu)
- a transfer bar with speed, time left and **Cancel**
- keys (Ctrl on Windows/Linux, ⌘ on macOS): Ctrl+R / F5 refresh, Ctrl+A select all, Ctrl+F filter, Delete,
  Backspace or Alt+↑ = up, Enter or F2 = rename, Space = open

Notes:

- It runs a small server on `127.0.0.1` only, protected by a random token. It quits by itself about 8 s after you
  close the window. When started from the macOS app its log is `~/Library/Logs/s2x-browser.log`; from
  `s2x-browser.cmd` on Windows it is `%APPDATA%\s2x\browser.log`.
- It lets go of the console after 6 s idle, so `s2x.py` commands work alongside it.
- Cancelling an upload drops the link. The console resets it within about a minute, and the half-sent file is
  left as `.s2xpart`, never over the old file.
- Measured over USB: about 22 MB/s upload and 42 MB/s download.

## Commands

```bash
./s2x.py push game.nro /switch/                 # single file into a folder
./s2x.py push build/rpf /data/                  # folder -> /data/rpf/...
./s2x.py push build/rpf/ /data/rpf/             # trailing slash: copy the folder's contents
./s2x.py pull /switch/s2xfer/s2xfer.log .       # pull a file
./s2x.py pull /logs ~/Desktop/                  # pull a folder
./s2x.py ls -r /switch
./s2x.py rm -r /data/old                         # rm without -r only removes files/empty folders
./s2x.py mkdir /data/new
./s2x.py mv /switch/a.nro /switch/old/a.nro
./s2x.py hash /switch/game.nro                   # CRC32 computed on the console
./s2x.py info                                    # version, buffers, free space
```

Push/pull behaviour:

| Situation | Default | `--overwrite` | `--skip-existing` |
|---|---|---|---|
| destination exists, same size | skipped | resent | skipped |
| destination exists, different size | resent | resent | skipped |
| partial `.s2xpart` from an interrupted run | resumed | restarted | resumed |

- Interrupted? (Wi-Fi drop, Ctrl-C, console went to sleep) — **run the same command again**; finished files are
  skipped and the partial file continues from where it stopped (rounded down to 1 MB).
- Files are written to `name.s2xpart` and renamed when complete, so a half-copied `.nro` never replaces a working one.
- Every file is CRC32-checked end to end (the console checksums what it actually received).
  `--verify` additionally re-reads each file from the SD card and compares.
- Other flags: `-v` print each file, `-q` no progress line, `--port`.
- `S2X_HOST=192.168.1.42` in the environment works like `--host`.
- Windows paths work as usual (`s2x push C:\games\rpf D:\backup` style local paths); remote paths always use `/`.

Remote paths are SD-card paths: `/switch/x.nro` is `sdmc:/switch/x.nro`. `..`, `:` and `\` are rejected.

## Network: which setup is fastest

**Use the USB-C cable.** Otherwise, **use your home Wi-Fi, 5 GHz band, with the console near the router.** If the computer can be on Ethernet, even better
(then only one Wi-Fi hop is involved).

Why not a direct console-to-computer link: Switch homebrew can only create a local network through LDN / lp2p,
whose encryption key is derived from per-console keys — a computer cannot join it. The Wi-Fi driver interfaces in
libounce (`wlaninf`) only report status. So a router (or the computer) has to be the access point.

No router available (travel)? Make the computer the access point (macOS: Internet Sharing; Windows: Mobile
hotspot; Linux: NetworkManager hotspot), then connect the Switch to that network. This needs a second network
connection on the computer and is usually slower than a good router — or just use the cable.

## Speed

Wi-Fi and the SD card set the speed; the software is not the bottleneck. Over localhost against `s2xfer-host`
it does 180–880 MB/s with checksums.

Measured on the console over USB-C: about **22 MB/s upload and 42 MB/s download**. Other setups, **expected
(not measured)**:

| Setup | Likely | 500 MB .nro | 5 GB .rpf |
|---|---|---|---|
| USB-C cable | 25–40 MB/s (USB 2.0 mode; SD card may be the limit) | 13–20 s | 2–3.5 min |
| 5 GHz, near the router | 25–50 MB/s | 10–20 s | 2–3.5 min |
| 5 GHz, another room | 10–25 MB/s | 20–50 s | 3.5–8 min |
| 2.4 GHz | 3–8 MB/s | 1–3 min | 10–30 min |

Live MB/s shows on the Switch and on the computer; each session's average is in the log.
Cheap SD cards may be limited to 10–20 MB/s on long writes.

How it is fast: one TCP connection for everything (no per-file connection setup like FTP), 4 MB socket buffers,
and a pipeline of 8 × 4 MB buffers so receiving from Wi-Fi and writing to the SD card happen at the same time
on separate CPU cores. The client streams files back to back.

## Logs and troubleshooting

- The Switch screen shows the last 30 log lines; the full log is `sdmc:/switch/s2xfer/s2xfer.log`
  (appended, reset at 2 MB). Pull it with `./s2x.py pull /switch/s2xfer/s2xfer.log .`
- "no console found": pass `--host <IP on the Switch screen>`. Discovery uses UDP broadcast, which some
  routers (guest networks, "AP isolation") block — TCP with `--host` still works then.
- "Wi-Fi not connected" on the Switch: connect in System Settings first, then relaunch.
- **FAT32 cards cannot hold files of 4 GB or more.** The client warns before sending such files; exFAT is fine.
- The console screen's auto-sleep is disabled while s2xfer runs.
- One client at a time; a second connection waits until the first finishes.

USB cable:

- `USB: unavailable (see log)`: the console refused the USB device service to homebrew. The log line
  `USB: usbCommsInitialize failed: 0x…` has the error code; send it along. Wi-Fi still works meanwhile.
- `USB: waiting for cable` while plugged in: try another cable (many USB-C cables are charge-only), the
  bottom port, and undocking. `./s2x.py discover` lists what the computer sees on USB.
- "found on USB but no answer": a transfer was cut off (Ctrl-C, cable pulled). The console resets its USB side
  within about a minute; or quit and relaunch s2xfer. Then rerun the command; it resumes.
- "libusb not found": install it (see *Computer setup*), or point `S2X_LIBUSB` at the library file.
- "cannot open the USB device": on Windows, bind WinUSB with Zadig; on Linux, install the udev rule (or use
  `sudo`).

## Building

Needs devkitPro with devkitA64 and libounce at `/opt/devkitpro/libounce` (no Docker needed).

```bash
./build.sh
```

devkitPro's make cannot handle spaces in paths (this folder has one), so `build.sh` builds in a temp copy and copies
`s2xfer.nro` back. It also builds `s2xfer-host`, the same server for macOS/Linux (`./s2xfer-host <folder> [port]`;
`make host` builds just that), which is handy for testing the client without a console.

Layout:

- `source/server.c`: protocol, pipeline, logging (shared by both builds)
- `source/main_switch.c`: console UI and libounce setup
- `source/usb.c`: USB-C transport (libounce usbComms, async transfers that notice quit and unplugging)
- `source/main_host.c`: macOS/Linux test server
- `source/platform.c`: threads/locks for libounce vs. POSIX
- `source/crc32.c`: CRC32, hardware-accelerated on ARM
- `client/s2x.py`: command-line client (macOS, Windows, Linux)
- `client/s2x_browser.py`, `client/browser_ui.html`: S2X Browser (local web UI)
- `client/make_app.sh`: builds `S2X Browser.app` (macOS)
- `client/s2x.cmd`, `client/s2x-browser.cmd`: Windows launchers
- `linux/50-s2xfer.rules`: udev rule for USB access without sudo
- `PROTOCOL.md`: wire format

## Status

- Client + server: tested on macOS against `s2xfer-host`:
  - push, pull, folders, skip, overwrite, resume after the client is killed (both directions), verify, rm, mv,
    error cases
  - byte-identical results
- Switch build: runs on hardware (kaiHEN + libounce, launched from hbmenu).
- USB-C cable: works end to end on the real console. Listing, push/pull and folders were tested, with
  byte-identical results.
- S2X Browser: tested over USB against the real console. Browse, preview, upload, download (file and folder zip),
  rename and delete all work. An aborted download leaves the link usable, and the CLI works while it runs.
- Linux: client, test server and S2X Browser tested in a Debian container over TCP (push/pull byte-identical,
  libusb loads). The cable link on Linux uses the same libusb code as macOS but has not been tried on hardware.
- Windows: ported (libusb DLL lookup, WinUSB/Zadig hint, launchers, Ctrl shortcuts, `%APPDATA%` config) but not yet
  tested on a Windows machine.
- UDP discovery: server reply verified; broadcast from a computer on the LAN not yet tested against the console.

## License

Copyright (C) 2026 imsynapse

s2xfer is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any
later version. It is distributed WITHOUT ANY WARRANTY; see `LICENSE` for the full text.

The console build links libounce (ISC), which includes libnx (ISC) and mimalloc (MIT); those components keep
their own licenses. Releases up to and including v1.0 were published under the MIT license.
