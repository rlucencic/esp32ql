#!/usr/bin/env python3
"""SER1 and SER2 under load together: a SuperBASIC program on the QL echoes
each port's bytes back to the same port, four times each, and every 2000
bytes writes a counter to mdv1_log; the PC sends each port a stream of its
own alphabet (letters to SER1, digits and signs to SER2: a byte on the
wrong port shows) and checks what comes back: every byte, in order, none
lost or foreign.

    serstress.py program            the program to type (console T, QL_TYPE)
    serstress.py streams <dir>      ser1.in, ser2.in for the host build
                                    (QL_SER1_IN, QL_SER2_IN)
    serstress.py check <dir>        the host's ser1.out, ser2.out against them
    serstress.py board <host> [pause s]
                                    over TCP (2301, 2302) at once: the two
                                    streams both ways; SER2's reader stops
                                    reading for a while (a slow reader: the
                                    QL must wait, QDOS held back by the
                                    handshake, and nothing be lost); SER1's
                                    client leaves mid-stream and comes back
                                    with a new stream (what was echoed while
                                    nobody listened is lost; the rest goes on
                                    in order)
    serstress.py log <image.mdv>    mdv1_log's counter on a cartridge
"""
import os
import socket
import sys
import threading
import time

ECHO = 4
ALPHA = {1: 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz',
         2: '0123456789+-*/=<>()[]%&@'}
LENGTH = {1: 1500, 2: 6000}

PROGRAM = (
    '10 BAUD 19200:OPEN #3,ser1hr:OPEN #4,ser2hr:n=0:m=0\n'
    '15 OPEN_NEW #5,mdv1_log:PRINT #5,0:CLOSE #5\n'
    '20 REPEAT l\n'
    '30 a$=INKEY$(#3):IF a$<>"" THEN PRINT #3,FILL$(a$,%d);:n=n+1\n'
    '40 b$=INKEY$(#4):IF b$<>"" THEN PRINT #4,FILL$(b$,%d);:n=n+1\n'
    '50 IF n>=2000 THEN n=0:m=m+1:DELETE mdv1_log:OPEN_NEW #5,mdv1_log:PRINT #5,m:CLOSE #5:PRINT m\n'
    '60 END REPEAT l\n'
    'RUN\n') % (ECHO, ECHO)


def stream(port, n, seed=0):
    x = 12345 + 1000 * port + seed
    out = []
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out.append(ALPHA[port][(x >> 16) % len(ALPHA[port])])
    return ''.join(out)


def echoed(port, sent, got, partial_start=False):
    """How many of `sent` came back, each ECHO times in order; the problems.
    partial_start: `got` may begin inside one's run (a client that came
    back), and with any of sent's bytes (those echoed while it was away)"""
    got = got.replace('\0', '')         # (JS sends a NUL through SER1 as it starts)
    problems = []
    foreign = sorted(set(c for c in got if c not in ALPHA[port]))
    if foreign:
        problems.append('foreign bytes %r' % ''.join(foreign)[:40])
    runs = []
    i = 0
    while i < len(got):
        j = i
        while j < len(got) and got[j] == got[i] and j - i < ECHO:
            j += 1
        runs.append((got[i], j - i))
        i = j
    start = 0
    if partial_start and runs:
        # the first run may be cut; find where the rest starts in `sent`
        chars = ''.join(c for c, _ in runs)
        for k in range(len(sent)):
            if sent[k:k + min(len(chars), 40)] == chars[:40] or (runs[0][1] < ECHO and
                                                                  sent[k:k + 40] == chars[1:41]):
                start = k
                break
        else:
            problems.append('no place in the stream for what came back: %r' % chars[:40])
            return 0, problems
        if runs[0][1] < ECHO and sent[start] != runs[0][0]:
            runs = runs[1:]
    count = 0
    for n, (c, k) in enumerate(runs):
        if start + count >= len(sent):
            problems.append('more than was sent')
            break
        if c != sent[start + count]:
            problems.append('byte %d: %r where %r was sent' % (start + count, c, sent[start + count]))
            break
        if k != ECHO and n != len(runs) - 1:
            problems.append('byte %d came back %d times' % (start + count, k))
            break
        count += 1
    return start + count, problems


def program():
    sys.stdout.write(PROGRAM)


def streams(d):
    os.makedirs(d, exist_ok=True)
    for p in (1, 2):
        open(os.path.join(d, 'ser%d.in' % p), 'w').write(stream(p, LENGTH[p]))


def check(d):
    ok = True
    for p in (1, 2):
        sent = open(os.path.join(d, 'ser%d.in' % p)).read()
        got = open(os.path.join(d, 'ser%d.out' % p), 'rb').read().decode('latin-1')
        n, problems = echoed(p, sent, got)
        print('SER%d: %d of %d bytes back %d times each, in order%s' %
              (p, n, len(sent), ECHO, ('; ' + '; '.join(problems)) if problems else ''))
        ok = ok and not problems and n == len(sent)
    return 0 if ok else 1


class Client:
    """One port's client: a sender, and a reader that keeps what comes with times"""
    def __init__(self, host, port):
        self.host, self.port = host, port
        self.got, self.times = [], []
        self.paused = threading.Event()
        self.stop = threading.Event()
        self.connect()

    def connect(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)    # (a slow reader is felt soon)
        s.connect((self.host, 2300 + self.port))
        s.settimeout(0.2)
        self.sock = s

    def send(self, text):
        def run():
            data = text.encode()
            for i in range(0, len(data), 64):
                if self.stop.is_set():
                    return
                try:
                    self.sock.sendall(data[i:i + 64])
                except OSError:
                    return
        t = threading.Thread(target=run, daemon=True)
        t.start()
        return t

    def read(self):
        def run():
            while not self.stop.is_set():
                if self.paused.is_set():
                    time.sleep(0.05)
                    continue
                try:
                    b = self.sock.recv(4096)
                except socket.timeout:
                    continue
                except OSError:
                    return
                if not b:
                    return
                self.got.append(b.decode('latin-1'))
                self.times.append((time.time(), sum(len(x) for x in self.got)))
        t = threading.Thread(target=run, daemon=True)
        t.start()
        return t

    def text(self):
        return ''.join(self.got)


def rate(times, t0, t1):
    """bytes received between t0 and t1"""
    before = [n for t, n in times if t <= t0]
    upto = [n for t, n in times if t <= t1]
    return (upto[-1] if upto else 0) - (before[-1] if before else 0)


def board(host, pause=30.0):
    t0 = time.time()
    c1, c2 = Client(host, 1), Client(host, 2)
    s1, s2 = stream(1, LENGTH[1]), stream(2, LENGTH[2])
    c1.read(), c2.read()
    c1.send(s1), c2.send(s2)

    def log(*a):
        print('%6.1f s' % (time.time() - t0), *a, flush=True)

    # SER2's reader stops once some has come back, for `pause` seconds
    while len(c2.text()) < 1000 and time.time() - t0 < 120:
        time.sleep(0.1)
    log('SER2: %d bytes back; its reader stops for %.0f s' % (len(c2.text()), pause))
    c2.paused.set()
    tp = time.time()
    time.sleep(pause)
    s1_during = (rate(c1.times, tp, tp + pause / 2), rate(c1.times, tp + pause / 2, tp + pause))
    log('SER1 meanwhile: %d bytes in the first half, %d in the second (QDOS held back: none)' % s1_during)
    c2.paused.clear()
    log('SER2: its reader goes on')

    # SER1's client leaves once 3000 of its bytes came back, comes back 5 s later with a new stream
    while len(c1.text()) < 3000 and time.time() - t0 < 300:
        time.sleep(0.1)
    before = c1.text()
    c1.stop.set()
    c1.sock.close()
    log('SER1: the client leaves after %d bytes back' % len(before))
    time.sleep(5)
    s1b = stream(1, 800, seed=7)
    c1b = Client(host, 1)
    c1b.read()
    c1b.send(s1b)
    log('SER1: a new client, a new stream of %d' % len(s1b))

    # until everything is back, or nothing comes for 30 s
    want2 = ECHO * len(s2)
    last, last_n = time.time(), -1
    while time.time() - last < 30:
        n = len(c2.text()) + len(c1b.text())
        if n != last_n:
            last, last_n = time.time(), n
        _, p1 = echoed(1, s1b, c1b.text(), partial_start=True)
        done1 = c1b.text().replace('\0', '').endswith(''.join(c * ECHO for c in s1b[-20:]))
        if len(c2.text().replace('\0', '')) >= want2 and done1:
            break
        time.sleep(0.5)
    c1b.stop.set(), c2.stop.set()
    log('done')

    ok = True
    n, problems = echoed(1, s1, before)
    print('SER1 before it left: %d of %d bytes back %d times each, in order%s' %
          (n, len(s1), ECHO, ('; ' + '; '.join(problems)) if problems else ''))
    ok = ok and not problems
    # after it came back: some of the old stream's tail (those still waiting), then the new one
    got = c1b.text().replace('\0', '')
    new_echo = ''.join(c * ECHO for c in s1b)
    tail = got[:len(got) - len(new_echo)] if got.endswith(new_echo) else None
    if tail is None:
        n, problems = echoed(1, s1b, got, partial_start=True)
        print('SER1 after it came back: the new stream not whole: %d of %d%s' %
              (n, len(s1b), ('; ' + '; '.join(problems)) if problems else ''))
        ok = False
    else:
        n, problems = echoed(1, s1, tail, partial_start=True) if tail else (0, [])
        print('SER1 after it came back: %d bytes of the old stream first (%d bytes), then the new '
              'stream whole: %d of %d bytes back %d times each, in order%s' %
              (len(tail), len(tail) // ECHO, len(s1b), len(s1b), ECHO,
               ('; old part: ' + '; '.join(problems)) if problems else ''))
        ok = ok and not problems
    n, problems = echoed(2, s2, c2.text())
    print('SER2 (its reader stopped for %.0f s): %d of %d bytes back %d times each, in order%s' %
          (pause, n, len(s2), ECHO, ('; ' + '; '.join(problems)) if problems else ''))
    ok = ok and not problems and n == len(s2)
    print('all right' if ok else 'PROBLEMS')
    return 0 if ok else 1


def log_counter(path):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from mdvtool import Cartridge
    cart = Cartridge(path)
    for n, e in cart.entries():
        name = e[16:16 + int.from_bytes(e[14:16], 'big')].decode('latin-1')
        if name == 'log':
            data = cart.read_file(n)
            length = int.from_bytes(data[0:4], 'big')
            print('mdv1_log: %r' % data[64:length].decode('latin-1'))
            return 0
    print('no mdv1_log')
    return 1


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['program']:
        program()
    elif a[:1] == ['streams'] and len(a) == 2:
        streams(a[1])
    elif a[:1] == ['check'] and len(a) == 2:
        sys.exit(check(a[1]))
    elif a[:1] == ['board'] and len(a) >= 2:
        sys.exit(board(a[1], float(a[2]) if len(a) > 2 else 30.0))
    elif a[:1] == ['log'] and len(a) == 2:
        sys.exit(log_counter(a[1]))
    else:
        sys.exit(__doc__)
