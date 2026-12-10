# s2xfer protocol v1

TCP port 28280, or USB bulk (below). All integers are big-endian. One client at a time; many commands per connection.

## Request (24 bytes + path)

| off | size | field |
|---|---|---|
| 0 | 4 | magic `S2X1` |
| 4 | 1 | cmd |
| 5 | 1 | flags (1 = recursive) |
| 6 | 2 | path length (≤ 4096) |
| 8 | 8 | a1 |
| 16 | 8 | a2 |
| 24 | n | path, UTF-8, starts with `/`, relative to the SD root |

## Response (24 bytes + payload)

| off | size | field |
|---|---|---|
| 0 | 4 | status: 0 = OK, else an errno value |
| 4 | 4 | payload length |
| 8 | 8 | v1 |
| 16 | 8 | v2 |
| 24 | n | payload (on error: a UTF-8 message) |

## Commands

| cmd | name | request | response |
|---|---|---|---|
| 1 | HELLO | — | v1 = protocol (1), v2 = free bytes, payload = info string |
| 2 | STAT | path | v1 = size, v2 = type (0 missing, 1 file, 2 dir) |
| 3 | LIST | path, flag recursive | v1 = type; payload = entries `u8 type, u64 size, u16 len, name` (relative; a file lists itself with an empty name) |
| 4 | MKDIR | path | mkdir -p |
| 5 | PUT | path, a1 = total size, a2 = resume offset | see below |
| 6 | GET | path, a1 = offset | v1 = size, v2 = offset, then size−offset raw bytes |
| 7 | DEL | path, flag recursive | v1 = entries removed; the root cannot be deleted |
| 8 | HASH | path | v1 = CRC32 (zlib), v2 = size |
| 9 | RENAME | payload `old\0new` as the path | — |
| 10 | QUIT | — | OK, then the server closes |

PUT:

1. The server opens `path.s2xpart`. With offset 0 it truncates; with offset > 0 the part file must be at least
   that long, and it is cut to the offset.
2. The server sends a "ready" response (v1 = offset), or an error, in which case no data follows.
3. The client sends total − offset bytes.
4. The server sends the final response: v1 = bytes received, v2 = CRC32 of those bytes. On success
   `.s2xpart` has been renamed over `path`. On a write error the server drains the remaining bytes, then
   sends the error.

If the connection drops, the `.s2xpart` file stays for a later resume.

## Discovery

The client sends UDP `S2X?` to port 28280 (broadcast). The server replies
`S2X! proto=1 port=28280 ver=1.0.0 busy=0|1`.

## USB transport

The same requests and responses, carried over a USB bulk pipe instead of TCP.

- Device: VID `057e`, PID `3000`, one interface of class/subclass/protocol `ff/ff/ff` with one bulk IN and one
  bulk OUT endpoint (libounce `usbCommsInitializeEx`). It exists only while s2xfer runs.
- Both sides read exactly the byte counts the protocol implies: the 24-byte header, then the path or payload length,
  then file data. The client sends the header and the path as separate writes.
- Each non-final chunk of one message is a multiple of 4096 bytes, so no short packet ends a transfer early.
- A clean session ends with QUIT. If the host goes away mid-command or stays silent for 60 s inside a
  transfer, the console resets its USB device (the host sees it re-enumerate) and waits for the next client.
- No discovery: the client finds the device by VID/PID.
