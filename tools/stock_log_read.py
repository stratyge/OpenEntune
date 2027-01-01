#!/usr/bin/env python3
"""List the text entries in a changes.bin written by stock_log, in the order
they appeared. Usage: stock_log_read.py changes.bin [regular expression]"""
import re
import struct
import sys

BLOCK = 256
LOG_LEN = 0x10B000
TEXT = re.compile(rb"[\x20-\x7e\t\r\n]{6,}")


def passes(data):
    """Yield (milliseconds, [(offset, block), ...]) for each pass."""
    cur, out = None, []
    for i in range(0, len(data) - (12 + BLOCK) + 1, 12 + BLOCK):
        magic, ms, off = struct.unpack_from("<III", data, i)
        if magic != 0x31474F4C or off + BLOCK > LOG_LEN:
            raise SystemExit("bad record at %#x" % i)
        if ms != cur and out:
            yield cur, out
            out = []
        cur = ms
        out.append((off, data[i + 12 : i + 12 + BLOCK]))
    if out:
        yield cur, out


def spans(blocks):
    """Changed blocks as pieces of memory, with room for the text around them."""
    out = []
    for off, _ in sorted(blocks):
        lo, hi = max(0, off - 1024), min(LOG_LEN, off + BLOCK + 1024)
        if out and lo <= out[-1][1]:
            out[-1][1] = hi
        else:
            out.append([lo, hi])
    return out


def main():
    want = re.compile((sys.argv[2] if len(sys.argv) > 2 else ".").encode())
    mem = bytearray(LOG_LEN)
    first = True
    for ms, blocks in passes(open(sys.argv[1], "rb").read()):
        old = bytes(mem)
        for off, block in blocks:
            mem[off : off + BLOCK] = block
        if first:
            a, b = struct.unpack_from("<II", mem, 0x20 + 0x58)
            print("levels %#x %#x" % (a, b))
        for lo, hi in spans(blocks):
            for m in TEXT.finditer(mem, lo, hi):
                a, b = m.span()
                if (first or old[a:b] != m.group()) and want.search(m.group()):
                    text = m.group().decode("latin1").strip()
                    tag = "before" if first else "%7.1f" % (ms / 1000)
                    print("%s %06x %s" % (tag, a, " ".join(text.split())))
        first = False


if __name__ == "__main__":
    main()
