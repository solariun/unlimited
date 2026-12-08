#!/usr/bin/env python3
# ============================================================================
#  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
# ----------------------------------------------------------------------------
#  File:   hs/integration/ax25net_link.py
#
#  AX.25 and TCP over Unlimited HS, end to end, with no radio:
#
#    unlimited_hs_airhub            the simulated channel (real time, noise, each
#       |            |              station its own mistuning and level)
#    unlimited_hs_modem A    unlimited_hs_modem B      KISS TNCs (KISS over TCP)
#       |                          |
#    ax25net W1AW            ax25net N0CALL            AX.25 (AX25Toolkit) stacks
#       |                          |
#    TCP client  ->  forward 127.0.0.1:2323 ... service N0CALL-7  ->  TCP echo server
#
#  Checks, in order:
#    1. W1AW's host API connects to N0CALL over the air and gets its node prompt;
#    2. bytes written to W1AW's forward port cross the air in an AX.25 connected
#       session to N0CALL's gateway service, reach a TCP echo server there and
#       come back, byte for byte (TCP -> AX.25 -> HS -> AX.25 -> TCP);
#    3. the throughput of that transfer;
#    4. a one-way bulk transfer (TCP sink on N0CALL-8): the AX.25 goodput;
#    5. IPv4 over AX.25: AX25Net's IP router (UI frames, PID 0xCC) on two more
#       stacks over the same modems, pinged with ICMP echo (unlimited_hs_ax25net_ip,
#       "make hs_ax25net"; a TUN interface would need root, so socket pairs
#       stand in for it, as in AX25Net's own tests).
#
#  usage: hs/integration/ax25net_link.py [--ax25net PATH] [--bin DIR] [--profile ssb] [--snr 25]
#                                        [--bytes 8000] [--mode auto] [--keep]
# ============================================================================
import argparse, os, random, signal, socket, subprocess, sys, tempfile, threading, time

ap = argparse.ArgumentParser()
here = os.path.dirname(os.path.abspath(__file__))
ap.add_argument('--ax25net', default=os.path.join(here, '../../../AX25Net/bin/ax25net'))
ap.add_argument('--bin', default=os.path.join(here, '../../bin'))
ap.add_argument('--profile', default='ssb')
ap.add_argument('--snr', type=float, default=25)
ap.add_argument('--bytes', type=int, default=8000)
ap.add_argument('--oneway', type=int, default=30000)
ap.add_argument('--pings', type=int, default=10)
ap.add_argument('--ping-size', type=int, default=500)
ap.add_argument('--mode', default='auto')
ap.add_argument('--max-seconds', default='8')
ap.add_argument('--base-port', type=int, default=18100)
ap.add_argument('--keep', action='store_true', help='keep the logs directory')
a = ap.parse_args()

for exe in [a.ax25net, os.path.join(a.bin, 'unlimited_hs_airhub'), os.path.join(a.bin, 'unlimited_hs_modem')]:
    if not os.access(exe, os.X_OK):
        sys.exit('not found: %s (build AX25Net, and "make hs" here)' % exe)

P = a.base_port
HUB, KA, KB, HA, HB, FWD, ECHO, FWD2, SINK = P, P + 1, P + 2, P + 3, P + 4, P + 5, P + 6, P + 7, P + 8
logs = tempfile.mkdtemp(prefix='hs-ax25net-')
procs = []


def start(name, argv):
    f = open(os.path.join(logs, name + '.log'), 'w')
    procs.append((name, subprocess.Popen(argv, stdout=f, stderr=subprocess.STDOUT)))


def stop_all():
    for name, p in reversed(procs):
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
    for name, p in procs:
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()


def wait_port(port, secs=10):
    t = time.time()
    while time.time() - t < secs:
        try:
            socket.create_connection(('127.0.0.1', port), timeout=0.5).close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


# the TCP service on N0CALL's side: an echo server
def echo_server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', ECHO))
    s.listen(4)
    while True:
        c, _ = s.accept()

        def serve(c):
            while True:
                d = c.recv(4096)
                if not d:
                    break
                c.sendall(d)
            c.close()
        threading.Thread(target=serve, args=(c,), daemon=True).start()


threading.Thread(target=echo_server, daemon=True).start()


# and a sink: counts what arrives, answers "DONE <n>" once a.oneway bytes are in
def sink_server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', SINK))
    s.listen(4)
    while True:
        c, _ = s.accept()
        n = 0
        while n < a.oneway:
            d = c.recv(65536)
            if not d:
                break
            n += len(d)
        c.sendall(b'DONE %d\n' % n)
        time.sleep(2)
        c.close()


threading.Thread(target=sink_server, daemon=True).start()

ok = True
try:
    start('hub', [os.path.join(a.bin, 'unlimited_hs_airhub'), '--profile', a.profile, '--listen', '127.0.0.1:%d' % HUB,
                  '--snr', str(a.snr)])
    time.sleep(0.5)
    for name, kp in (('A', KA), ('B', KB)):  # A joins first: the hub's station 0 (+42 Hz, 0 dB); B: -71 Hz, -8 dB
        time.sleep(0.5)
        start('modem_' + name, [os.path.join(a.bin, 'unlimited_hs_modem'), '--profile', a.profile, '--mode', a.mode,
                                '--air', '127.0.0.1:%d' % HUB, '--kiss', '127.0.0.1:%d' % kp, '--name', name, '-v',
                                '--max-seconds', a.max_seconds])
    for kp in (KA, KB):
        if not wait_port(kp):
            raise RuntimeError('modem did not start (see %s)' % logs)
    # AX.25 on a channel of a few kbit/s with seconds of turnaround: big frames, a full window, and a T1 longer
    # than two of the modem's longest frames (--max-seconds 8) plus the turnaround, or T1 resends what is still
    # on its way and the queue snowballs
    common = ['--set', 'irc.enabled=no', '--set', 'transport.radio.type=kiss-tcp', '--set', 'transport.radio.host=127.0.0.1',
              '--set', 'transport.radio.mtu=1024', '--set', 'transport.radio.window=7', '--set', 'transport.radio.t1=20000',
              '--set', 'transport.radio.t2=500', '--set', 'transport.radio.txdelay=100', '--set', 'transport.radio.link_baud=20000', '--set', 'station.monitor=yes',
              '--set', 'transport.radio.n2=10']
    start('ax25net_W1AW', [a.ax25net, 'run', '--config', os.path.join(logs, 'a.ini'), '--callsign', 'W1AW',
                           '--set', 'host.listen=127.0.0.1:%d' % HA, '--set', 'transport.radio.port=%d' % KA,
                           '--set', 'forward.echo.listen=127.0.0.1:%d' % FWD, '--set', 'forward.echo.remote=N0CALL-7',
                           '--set', 'forward.sink.listen=127.0.0.1:%d' % FWD2, '--set', 'forward.sink.remote=N0CALL-8'] + common)
    start('ax25net_N0CALL', [a.ax25net, 'run', '--config', os.path.join(logs, 'b.ini'), '--callsign', 'N0CALL',
                             '--set', 'host.listen=127.0.0.1:%d' % HB, '--set', 'transport.radio.port=%d' % KB,
                             '--set', 'service.echo.ssid=7', '--set', 'service.echo.target=127.0.0.1:%d' % ECHO,
                             '--set', 'service.echo.description=TCP echo',
                             '--set', 'service.sink.ssid=8', '--set', 'service.sink.target=127.0.0.1:%d' % SINK,
                             '--set', 'service.sink.description=TCP sink'] + common)
    if not wait_port(HA) or not wait_port(HB):  # (not the forward port: a probe there would open a session)
        raise RuntimeError('ax25net did not start (see %s)' % logs)
    time.sleep(1.5)

    # 1. the node prompt over the air
    t = time.time()
    h = socket.create_connection(('127.0.0.1', HA), timeout=60)
    h.settimeout(60)
    buf = b''
    while b'ready' not in buf:
        buf += h.recv(4096)
    h.sendall(b'CONNECT N0CALL\r\n')
    buf = b''
    while b'N0CALL>' not in buf:
        d = h.recv(4096)
        if not d:
            break
        buf += d
    good = b'OK CONNECTED' in buf and b'N0CALL>' in buf
    print('1. AX.25 connect W1AW -> N0CALL, node prompt: %s (%.1f s)' % ('OK' if good else 'FAILED', time.time() - t))
    print('   ' + buf.decode('latin-1').strip().replace('\r', '').replace('\n', '\n   '))
    ok &= good
    h.sendall(b'B\r\n')
    time.sleep(1)
    h.close()

    # 2. TCP through the gateway, both ways
    random.seed(1)
    data = bytes(random.getrandbits(8) for _ in range(a.bytes))
    t = time.time()
    c = socket.create_connection(('127.0.0.1', FWD), timeout=180)
    c.settimeout(180)
    sent = [0]

    def sender():
        for i in range(0, len(data), 1024):
            c.sendall(data[i:i + 1024])
            sent[0] = i + 1024
    threading.Thread(target=sender, daemon=True).start()
    back = b''
    while len(back) < len(data):
        d = c.recv(65536)
        if not d:
            break
        back += d
    dt = time.time() - t
    good = back == data
    print('2. TCP %d bytes W1AW:%d -> AX.25 over HS -> N0CALL-7 -> TCP echo -> back: %s' % (len(data), FWD, 'OK, byte for byte' if good else
          'FAILED (%d bytes back)' % len(back)))
    print('3. %d bytes each way in %.1f s: %.0f bit/s each way, %.0f bit/s on the channel (both directions)' %
          (len(data), dt, 8 * len(data) / dt, 16 * len(data) / dt))
    ok &= good
    c.close()
    time.sleep(3)

    # 4. one way: bulk data W1AW -> N0CALL, the AX.25 goodput
    data = bytes(random.getrandbits(8) for _ in range(a.oneway))
    t = time.time()
    c = socket.create_connection(('127.0.0.1', FWD2), timeout=300)
    c.settimeout(300)
    c.sendall(data)
    r = b''
    while b'\n' not in r:
        d = c.recv(100)
        if not d:
            break
        r += d
    dt = time.time() - t
    good = r.strip() == b'DONE %d' % len(data)
    print('4. one way, %d bytes W1AW -> N0CALL-8 (TCP sink): %s in %.1f s: %.0f bit/s of TCP payload' %
          (len(data), 'OK' if good else 'FAILED (%r)' % r, dt, 8 * len(data) / dt))
    ok &= good
    c.close()
    time.sleep(1)

    # 5. IPv4 over AX.25 over HS: the ax25net daemons go, two IP stacks come
    ipbin = os.path.join(a.bin, 'unlimited_hs_ax25net_ip')
    if os.access(ipbin, os.X_OK):
        for name, p in procs:
            if name.startswith('ax25net') and p.poll() is None:
                p.send_signal(signal.SIGTERM)
                p.wait(timeout=5)
        time.sleep(1)
        print('5. IPv4 over AX.25 over HS: ping 44.0.0.2 (N0CALL-4) from 44.0.0.1 (W1AW-4), AX25Net IpRouter, %d bytes' % a.ping_size)
        r = subprocess.run([ipbin, str(KA), str(KB), str(a.pings), str(a.ping_size)], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=900)
        print(r.stdout.decode().rstrip())
        ok &= r.returncode == 0
    else:
        print('5. IPv4 over AX.25: skipped (make hs_ax25net AX25NET=path builds %s)' % ipbin)
except Exception as e:
    print('FAILED: %s' % e)
    ok = False
finally:
    stop_all()
    for name in ('modem_A', 'modem_B'):
        lines = open(os.path.join(logs, name + '.log')).read().splitlines()
        tx = [l for l in lines if ' TX ' in l]
        rx = [l for l in lines if ' RX ' in l]
        print('   modem %s: %d HS frames sent, %d heard; last: %s' % (name[-1], len(tx), len(rx), (lines[-1] if lines else '')))
    print('logs: %s' % logs if a.keep or not ok else '')
    if not a.keep and ok:
        for f in os.listdir(logs):
            os.remove(os.path.join(logs, f))
        os.rmdir(logs)
sys.exit(0 if ok else 1)
