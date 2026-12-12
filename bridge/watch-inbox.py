#!/usr/bin/env python3
"""
Zero-dependency Linux inotify watcher for ~/rdna3-macos/bridge/.
Blocks with zero CPU/polling until a target .md file appears (via atomic mv or close_write).

Usage:
  watch-inbox.py director 001   # waits for inbox_director/001*.md
  watch-inbox.py worker 002     # waits for inbox_worker/002*.md
  watch-inbox.py worker next    # waits for ANY new .md file in inbox_worker/
"""

import ctypes
import glob
import os
import struct
import sys

IN_CLOSE_WRITE = 0x00000008
IN_MOVED_TO = 0x00000080
IN_NONBLOCK = 0o0004000
IN_CLOEXEC = 0o2000000

EVENT_HDR = struct.Struct("iIII")


def find_existing(directory: str, prefix: str) -> str | None:
    if prefix == "next":
        return None
    matches = sorted(glob.glob(os.path.join(directory, f"{prefix}*.md")))
    return matches[0] if matches else None


def matches_target(filename: str, prefix: str) -> bool:
    if not filename.endswith(".md"):
        return False
    if filename.startswith("."):
        return False
    if prefix == "next":
        return True
    return filename.startswith(prefix)


def main() -> int:
    if len(sys.argv) != 3 or sys.argv[1] not in ("director", "worker"):
        print("Usage: watch-inbox.py <director|worker> <NNN|next>", file=sys.stderr)
        return 2

    role, prefix = sys.argv[1], sys.argv[2]
    bridge_dir = os.path.dirname(os.path.abspath(__file__))
    watch_dir = os.path.join(bridge_dir, f"inbox_{role}")
    os.makedirs(watch_dir, exist_ok=True)

    existing = find_existing(watch_dir, prefix)
    if existing:
        print(existing, flush=True)
        return 0

    libc = ctypes.CDLL("libc.so.6", use_errno=True)
    fd = libc.inotify_init1(IN_CLOEXEC)
    if fd < 0:
        err = ctypes.get_errno()
        print(f"inotify_init1 failed: {os.strerror(err)}", file=sys.stderr)
        return 1

    try:
        wd = libc.inotify_add_watch(
            fd,
            os.fsencode(watch_dir),
            IN_MOVED_TO | IN_CLOSE_WRITE,
        )
        if wd < 0:
            err = ctypes.get_errno()
            print(f"inotify_add_watch failed: {os.strerror(err)}", file=sys.stderr)
            return 1

        # Re-check after adding watch to close the race window
        existing = find_existing(watch_dir, prefix)
        if existing:
            print(existing, flush=True)
            return 0

        while True:
            buf = os.read(fd, 4096)
            offset = 0
            while offset < len(buf):
                _wd, _mask, _cookie, name_len = EVENT_HDR.unpack_from(buf, offset)
                offset += EVENT_HDR.size
                raw_name = buf[offset : offset + name_len]
                offset += name_len
                name = raw_name.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
                if matches_target(name, prefix):
                    full_path = os.path.join(watch_dir, name)
                    if os.path.isfile(full_path):
                        print(full_path, flush=True)
                        return 0
    finally:
        os.close(fd)


if __name__ == "__main__":
    raise SystemExit(main())
