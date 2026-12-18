#!/usr/bin/env python3
"""onkyo-eiscp against a fake eISCP receiver (TCP 127.0.0.1, random port) and a fake Hub
socket (datagrams for the plugin's replies and device state reports).
Usage: test_fake_onkyo.py <bin> <work>"""
import json, os, queue, select, socket, struct, subprocess, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)


def frame(msg):
    data = ('!1' + msg).encode() + b'\x1a\r\n'
    return b'ISCP' + struct.pack('>II', 16, len(data)) + bytes([1, 0, 0, 0]) + data


class FakeOnkyo:
    def __init__(self):
        self.power, self.muted, self.volume, self.selector = 1, 0, 0x38, 0x02
        self.clients = []
        self.lock = threading.Lock()
        self.cmds = queue.Queue()
        self.queries = []
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.port = self.srv.getsockname()[1]
        self.srv.listen(4)
        threading.Thread(target=self._accept, daemon=True).start()

    def state_msg(self, code):
        if code == 'PWR':
            return 'PWR0%d' % self.power
        if code == 'AMT':
            return 'AMT0%d' % self.muted
        if code == 'MVL':
            return 'MVL%02X' % self.volume
        if code == 'SLI':
            return 'SLI%02X' % self.selector
        return ''

    def send(self, c, msg):
        try:
            c.sendall(frame(msg))
        except OSError:
            pass

    def notify(self, code):
        m = self.state_msg(code)
        with self.lock:
            clients = list(self.clients)
        for c in clients:
            self.send(c, m)

    def _accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            with self.lock:
                self.clients.append(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def _serve(self, c):
        buf = b''
        while True:
            try:
                d = c.recv(4096)
            except OSError:
                break
            if not d:
                break
            buf += d
            while True:
                i = buf.find(b'ISCP')
                if i < 0:
                    buf = buf[-3:]
                    break
                if i > 0:
                    buf = buf[i:]
                if len(buf) < 16:
                    break
                hdr, size = struct.unpack('>II', buf[4:12])
                if hdr < 16 or size == 0 or size > 1024:
                    buf = buf[4:]
                    continue
                if len(buf) < hdr + size:
                    break
                data, buf = buf[hdr:hdr + size], buf[hdr + size:]
                s = data.decode('latin1').lstrip('!0123456789')
                end = min([s.find(ch) for ch in ('\x1a', '\r', '\n', '\0') if s.find(ch) >= 0] or [len(s)])
                msg = s[:end]
                if len(msg) >= 3:
                    self.handle(c, msg)
        with self.lock:
            if c in self.clients:
                self.clients.remove(c)
        try:
            c.close()
        except OSError:
            pass

    def handle(self, c, msg):
        code, arg = msg[:3], msg[3:]
        if arg == 'QSTN':
            with self.lock:
                self.queries.append(code)
                send = self.state_msg(code)
            if send:
                self.send(c, send)
            return
        self.cmds.put(msg)
        with self.lock:
            if code == 'PWR' and arg in ('00', '01'):
                self.power = int(arg)
            elif code == 'AMT':
                if arg == 'TG':
                    self.muted = 1 - self.muted
                elif arg in ('00', '01'):
                    self.muted = int(arg)
            elif code == 'MVL':
                if arg == 'UP':
                    self.volume = min(100, self.volume + 1)
                elif arg == 'DOWN':
                    self.volume = max(0, self.volume - 1)
                elif len(arg) == 2 and all(ch in '0123456789abcdefABCDEF' for ch in arg):
                    self.volume = min(100, int(arg, 16))
            elif code == 'SLI':
                if len(arg) == 2 and all(ch in '0123456789abcdefABCDEF' for ch in arg):
                    self.selector = int(arg, 16)
        if code in ('PWR', 'AMT', 'MVL', 'SLI'):
            self.notify(code)

    def cmd(self, timeout=2.0):
        try:
            return self.cmds.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self):
        try:
            self.srv.close()
        except OSError:
            pass


# ------------------------------------------------------------------ fake Hub socket
hub_path = os.path.join(WORK, 'hub.sock')
try:
    os.unlink(hub_path)
except OSError:
    pass
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
reports, replies, pending_ids, cond = [], {}, set(), threading.Condition()
stop_reader = False


def hub_reader():
    while not stop_reader:
        r, _, _ = select.select([hub], [], [], 0.2)
        if not r:
            continue
        try:
            msg = json.loads(hub.recv(65536).decode())
        except (OSError, ValueError):
            continue
        with cond:
            if 'reporter' in msg:
                reports.append(msg)
            elif 'id' in msg and msg['id'] in pending_ids:
                replies[msg['id']] = msg
            cond.notify_all()


threading.Thread(target=hub_reader, daemon=True).start()


def wait_report(pred, timeout=6.0):
    end = time.time() + timeout
    with cond:
        while time.time() < end:
            for r in reports:
                if pred(r):
                    return r
            cond.wait(max(0.05, end - time.time()))
    return None


def wait_reply(rid, timeout=4.0):
    end = time.time() + timeout
    with cond:
        pending_ids.add(rid)
        while time.time() < end:
            if rid in replies:
                return replies.pop(rid)
            cond.wait(max(0.05, end - time.time()))
    return None


def state_of(report, device):
    for s in report.get('states', []):
        if s.get('device') == device:
            return s
    return None


fake = FakeOnkyo()
# an address that refuses connections immediately
tmp = socket.socket()
tmp.bind(('127.0.0.1', 0))
closed_port = tmp.getsockname()[1]
tmp.close()

devfile = os.path.join(WORK, 'devices.json')
with open(devfile, 'w') as f:
    json.dump({'devices': [
        {'id': '5', 'name': 'Onkyo TX-NR609', 'plugin': 'onkyo-eiscp', 'type': 'plugin:onkyo-eiscp',
         'config': {'host': '127.0.0.1', 'port': fake.port},
         'inputs': [{'name': 'Game', 'command': 'InputGame'}, {'name': 'TV/CD', 'command': 'InputTv/Cd'},
                    {'name': 'BD/DVD', 'command': 'InputBd/Dvd'}]},
        {'id': '9', 'name': 'Offline receiver', 'plugin': 'onkyo-eiscp',
         'config': {'host': '127.0.0.1', 'port': closed_port}},
        {'id': '6', 'name': 'Other', 'plugin': 'samsung-tv', 'config': {'host': '127.0.0.1', 'port': 1}},
    ]}, f)

p = Plugin(BIN, WORK, 'onkyo-eiscp', env_extra={'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_DEVICES_FILE': devfile})
cfg = {'host': '127.0.0.1', 'port': fake.port}


def send(device, command, action='tap', **kw):
    fields = dict(device_id=device, config=cfg)
    fields.update(kw)
    p.send(command, action, **fields)


def report_with(pred, timeout=6.0):
    return wait_report(pred, timeout)


try:
    # 1. startup: connects, queries PWR/AMT/MVL/SLI and reports the state and the offline device
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on'
                    and state_of(r, '5').get('input') == 'Game', 8.0)
    check('startup state report (power on, volume, mute, input Game)', r is not None)
    if r:
        s = state_of(r, '5')
        check('reporter/session/device ids', r.get('reporter') == 'onkyo-eiscp' and isinstance(r.get('session'), int)
              and r.get('seq', 0) >= 1 and s.get('available') is True)
        check('volume 0.56 and muted false', abs((s.get('volume') if s.get('volume') is not None else -1) - 0.56) < 1e-6
              and s.get('muted') is False)
        s9 = state_of(r, '9')
        check('unreachable receiver reported unavailable/unknown', s9 and s9.get('available') is False
              and s9.get('power') == 'unknown')
        check('device of another plugin not reported', state_of(r, '6') is None)
    check('queries sent on connect', set(('PWR', 'AMT', 'MVL', 'SLI')).issubset(set(fake.queries)))

    # 2. discrete power with wait reply
    send('5', 'PowerOff', id='r1')
    rep = wait_reply('r1')
    check('PowerOff -> PWR00 and ok reply', rep and rep.get('ok') is True and fake.cmd() == 'PWR00')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'off')
    check('state report power off after PowerOff', r is not None)
    send('5', 'PowerOn', id='r2')
    rep = wait_reply('r2')
    check('PowerOn -> PWR01', rep and rep.get('ok') is True and fake.cmd() == 'PWR01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on')
    check('state report power on after PowerOn', r is not None)

    # 3. toggle uses the known state
    send('5', 'PowerToggle', id='r3')
    rep = wait_reply('r3')
    check('PowerToggle on -> PWR00', rep and rep.get('ok') is True and fake.cmd() == 'PWR00')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'off')
    check('toggle power off reported', r is not None)
    send('5', 'PowerToggle', id='r4')
    rep = wait_reply('r4')
    check('PowerToggle off -> PWR01', rep and rep.get('ok') is True and fake.cmd() == 'PWR01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on')
    check('toggle power on reported', r is not None)

    # 4. held volume: once per press and each repeat, nothing on release
    for a in ('press', 'repeat', 'repeat', 'release'):
        send('5', 'VolumeUp', a)
    check('held VolumeUp -> 3 x MVLUP', [fake.cmd() for _ in range(3)] == ['MVLUP', 'MVLUP', 'MVLUP']
          and fake.cmd(0.5) is None)
    send('5', 'VolumeDown')
    check('VolumeDown tap -> MVLDOWN', fake.cmd() == 'MVLDOWN')

    # 5. absolute volume uses the value and the hex scale
    send('5', 'Volume', value=42, id='r5')
    rep = wait_reply('r5')
    check('Volume 42 -> MVL2A', rep and rep.get('ok') is True and fake.cmd() == 'MVL2A')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('volume') is not None
                    and abs(state_of(r, '5')['volume'] - 0.42) < 1e-6)
    check('state report volume 0.42', r is not None)

    # 6. mute
    send('5', 'MuteOn', id='r6')
    rep = wait_reply('r6')
    check('MuteOn -> AMT01', rep and rep.get('ok') is True and fake.cmd() == 'AMT01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('muted') is True)
    check('state report muted true', r is not None)
    send('5', 'MuteOff')
    check('MuteOff -> AMT00', fake.cmd() == 'AMT00')
    send('5', 'MuteToggle')
    check('MuteToggle -> AMTTG', fake.cmd() == 'AMTTG')

    # 7. inputs: the stock names and the configured input spelling in state
    send('5', 'InputTv/Cd', id='r7')
    rep = wait_reply('r7')
    check('InputTv/Cd -> SLI23', rep and rep.get('ok') is True and fake.cmd() == 'SLI23')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'TV/CD')
    check('state report input TV/CD', r is not None)
    send('5', 'InputBd/Dvd')
    check('InputBd/Dvd -> SLI10', fake.cmd() == 'SLI10')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'BD/DVD')
    check('state report input BD/DVD', r is not None)

    # 8. unsolicited change from the receiver (front panel / its own remote)
    fake.selector = 0x02
    fake.notify('SLI')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'Game')
    check('notification from the receiver updates the reported input', r is not None)
    # an input the device's list does not have is left out of the report
    fake.selector = 0x2B
    fake.notify('SLI')
    r = report_with(lambda r: state_of(r, '5') and 'input' not in state_of(r, '5'))
    check('input not in the device inputs is omitted', r is not None)
    fake.selector = 0x02
    fake.notify('SLI')

    # 9. raw eISCP message, unknown command, unreachable device
    send('5', 'eiscp:LMD0B', id='r8')
    rep = wait_reply('r8')
    check('raw eiscp:LMD0B sent', rep and rep.get('ok') is True and fake.cmd() == 'LMD0B')
    send('5', 'Nope', id='r9')
    rep = wait_reply('r9')
    check('unknown command refused', rep and rep.get('ok') is False and rep.get('reason') == 'unknown command')
    send('9', 'PowerOn', id='r10', config={'host': '127.0.0.1', 'port': closed_port})
    rep = wait_reply('r10')
    check('unreachable receiver answered with a refusal', rep and rep.get('ok') is False)

    # reports are ordered and sane
    with cond:
        seqs = [r.get('seq') for r in reports if r.get('reporter') == 'onkyo-eiscp']
    check('state reports have increasing seq', len(seqs) >= 3 and all(b > a for a, b in zip(seqs, seqs[1:])))
finally:
    rc = p.stop()
stop_reader = True
fake.close()
try:
    hub.close()
except OSError:
    pass
check('stops on SIGTERM', rc == 0)
print('onkyo-eiscp: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
