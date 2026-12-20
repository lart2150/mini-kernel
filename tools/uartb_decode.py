#!/usr/bin/env python3
"""Decode a TiVo Mini UARTB (serial-crypto "AVR", ttyS1, 9600 8N2) capture from mod/uartsniff.

Input: raw records from /proc/uartsniff (or /proc/uartdump): 16 bytes each, LE
  { s64 ns; u8 dir (0 = host->device TX, 1 = device->host RX); u8 byte; u8 pad[6] }
The line echoes every TX byte back on RX; echoes are removed by matching RX bytes against the
queued TX bytes in order.

Protocol (reverse-engineered 2026-12-20, see tivo-image mini/serial-crypto.md):
  host '%' -> device '!' (command mode); prompts '>' ':' '.'; host 0x06 = ACK, 0x0a = poll
  frame: SOH(01) len_lo len_hi STX(02) payload ETX(03) a_lo a_hi b_lo b_hi EOT(04)
         a/b = Adler-32 halves with a starting at 0 (not 1), mod 65521, over len_lo len_hi payload;
         bytes < 0x20 inside a frame are sent as DLE(0x10), byte + 0x20
  commands: N identity (TSN frame + 9-byte hwid frame), V version (ASCII hex), k DH prime (112 B),
            R fixed 112-byte value, A/B + 112-byte host frame, H + 64-byte host frame -> 20-byte replies
usage: uartb_decode.py capture.bin [--full]
"""
import struct, sys
from collections import deque, Counter

def load(path):
    d = open(path, 'rb').read()
    return [struct.unpack_from('<qBB', d, i) for i in range(0, len(d) - 15, 16)]

def remove_echo(ev):
    q, out = deque(), []
    for ns, dr, b in ev:
        if dr == 0:
            q.append((ns, b)); out.append((ns, 0, b)); continue
        while q and ns - q[0][0] > 400_000_000:
            q.popleft()
        if q and q[0][1] == b:
            q.popleft(); continue
        out.append((ns, 1, b))
    return out

def fletcher(data):
    """Adler-32 halves with a = 0 at start (TiVo variant), each mod 65521"""
    s1 = s2 = 0
    for x in data:
        s1 = (s1 + x) % 65521; s2 = (s2 + s1) % 65521
    return s1, s2

def tokens(seq):
    """yield ('frame', ns, payload, ok) or ('byte', ns, b)"""
    cur = None; esc = False
    for ns, b in seq:
        if cur is None:
            if b == 0x01: cur = [ns, bytearray()]
            else: yield ('byte', ns, b)
            continue
        if esc: cur[1].append((b - 0x20) & 0xff); esc = False; continue
        if b == 0x10: esc = True; continue
        if b == 0x04:
            r = bytes(cur[1]); cur_ns = cur[0]; cur = None
            if len(r) >= 8 and r[2] == 0x02 and r[-5] == 0x03:
                n = r[0] | r[1] << 8; pay = r[3:-5]; t = r[-4:]
                ck = fletcher(r[:2] + pay)
                yield ('frame', cur_ns, pay, ck == (t[0] | t[1] << 8, t[2] | t[3] << 8) and n == len(pay))
            else:
                yield ('badframe', cur_ns, r, False)
            continue
        cur[1].append(b)

def main():
    full = '--full' in sys.argv
    ev = remove_echo(load(sys.argv[1]))
    t0 = ev[0][0]
    rx = list(tokens([(ns, b) for ns, dr, b in ev if dr == 1]))
    tx = list(tokens([(ns, b) for ns, dr, b in ev if dr == 0]))
    items = sorted([(t[1], 'DEV', t) for t in rx] + [(t[1], 'HOST', t) for t in tx], key=lambda x: x[0])
    fr = [t for t in rx + tx if t[0] == 'frame']
    print('%d events after echo removal, %d frames (%d checksum ok), span %.1f s' %
          (len(ev), len(fr), sum(1 for t in fr if t[3]), (ev[-1][0] - t0) / 1e9))
    print('device payload lengths', dict(Counter(len(t[2]) for t in rx if t[0] == 'frame')),
          '| host payload lengths', dict(Counter(len(t[2]) for t in tx if t[0] == 'frame')))
    line = ''
    for ns, who, t in items:
        if t[0] == 'byte':
            b = t[2]; line += ('%s%s ' % ('>' if who == 'HOST' else '<', chr(b) if 33 <= b < 127 else '%02x' % b)); continue
        if line: print('            ' + line); line = ''
        p = t[2]
        txt = ''.join(chr(c) if 32 <= c < 127 else '.' for c in p)
        print('%9.3f %-4s %s len=%3d %s %s%s' % ((ns - t0) / 1e9, who, t[0], len(p), 'ok ' if t[3] else 'BAD',
              p.hex(' ') if full or len(p) <= 24 else p[:24].hex(' ') + ' ..', '  |%s|' % txt if (full or len(p) <= 24) else ''))
    if line: print('            ' + line)

if __name__ == '__main__':
    main()
