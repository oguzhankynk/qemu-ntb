#!/usr/bin/env python3
"""Requests of a guest test that need QMP (scripts/run-fabric.sh starts it).

qmp-request.py unplug <vm> <qmp dir> <sync dir> <qemu pid> [peers=b,c] [key=value ...]
  device_del of the device ntb0, until DEVICE_DELETED. Then waits until the
  peers have written sync/<peer>.down ("the link to <vm> is down").
qmp-request.py sysreset <vm> <qmp dir> <sync dir> <qemu pid> [buf=<addr>:<len>,...] [cont=<vm>]
  system_reset. Right after it (the RESET event comes when the devices have
  been reset) the buffers are filled with 0xee through QEMU's memfd, the VM is
  stopped, and for 1 s nothing may be written there any more, also when the
  stopped peer <cont> goes on. Then the VM runs on and boots.
All the while a second QMP connection asks for the status: the longest answer
shows how long the main loop stood still. The result, one line of "key value"
pairs, goes to sync/<vm>.unplugged or sync/<vm>.sysreset-done.
"""
import json
import mmap
import os
import socket
import sys
import threading
import time


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(60)
        self.s.connect(path)
        self.f = self.s.makefile('rw')
        self.events = {}
        self.read()
        self.cmd('qmp_capabilities')

    def read(self):
        line = self.f.readline()
        if not line:
            raise EOFError('QEMU closed QMP')
        m = json.loads(line)
        if 'event' in m:
            self.events.setdefault(m['event'], (time.monotonic(), m))
        return m

    def cmd(self, name, **args):
        self.f.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
        self.f.flush()
        while True:
            m = self.read()
            if 'return' in m or 'error' in m:
                return m

    def wait(self, event):
        while event not in self.events:
            self.read()
        return self.events[event][0]


class Alive(threading.Thread):
    """The longest answer to query-status, in ms."""
    def __init__(self, path):
        super().__init__(daemon=True)
        self.q = Qmp(path)
        self.worst = 0
        self.stop = False

    def run(self):
        while not self.stop:
            t = time.monotonic()
            self.q.cmd('query-status')
            self.worst = max(self.worst, time.monotonic() - t)
            time.sleep(0.005)


def ms(t):
    return round(t * 1000)


def unplug(q, vm, sync, args):
    t0 = time.monotonic()
    r = q.cmd('device_del', id='ntb0')
    if 'error' in r:
        return {'error': r['error']['desc'].replace(' ', '_')}
    t1 = q.wait('DEVICE_DELETED')
    res = {'deleted_ms': ms(t1 - t0)}
    for p in filter(None, args.get('peers', '').split(',')):
        f = f'{sync}/{p}.down'
        while not os.path.exists(f) and time.monotonic() - t1 < 60:
            time.sleep(0.002)
        res[f'down_{p}_ms'] = ms(time.monotonic() - t1) if os.path.exists(f) else -1
    return res


def guest_ram(pid):
    for fd in os.listdir(f'/proc/{pid}/fd'):
        p = f'/proc/{pid}/fd/{fd}'
        try:
            if 'memfd:' in os.readlink(p) and os.stat(p).st_size >= 512 << 20:
                with open(p, 'r+b') as f:
                    return mmap.mmap(f.fileno(), 0)
        except OSError:
            pass
    raise RuntimeError('guest RAM not found')


def sysreset(q, vm, sync, pid, args):
    ram = guest_ram(pid)
    page = 4096
    places = []         # the first and the last page of every buffer
    for b in filter(None, args.get('buf', '').split(',')):
        a, n = (int(x, 0) for x in b.split(':'))
        places += [a, a + n - page]
    before = [ram[a:a + page] for a in places]
    q.cmd('set-action', reboot='reset')
    t0 = time.monotonic()
    q.cmd('system_reset')
    t1 = q.wait('RESET')
    for a in places:
        ram[a:a + page] = b'\xee' * page
    t2 = time.monotonic()
    q.cmd('stop')
    if 'cont' in args:
        open(f"{sync}/{args['cont']}.cont", 'w').close()
    seen = {}
    while time.monotonic() - t1 < 1.0:
        for a in places:
            if a not in seen and ram[a:a + page] != b'\xee' * page:
                seen[a] = ms(time.monotonic() - t1)
        time.sleep(0.001)
    resumed = 'cont' not in args or os.path.exists(f"{sync}/{args['cont']}.resumed")
    with open(f'{sync}/{vm}.boot') as f:
        boot = int(f.read())
    with open(f'{sync}/{vm}.boot', 'w') as f:
        f.write(f'{boot + 1}\n')
    q.cmd('cont')
    return {'reset_ms': ms(t1 - t0), 'painted_us': round((t2 - t1) * 1e6),
            'pages': len(places),
            # the copies did write there: the pattern of the source
            'used': sum(b.count(0x5a) == page for b in before),
            'late': len(seen), 'late_at_ms': min(seen.values(), default=-1),
            'resumed': int(resumed)}


def main():
    verb, vm, qdir, sync, pid = sys.argv[1:6]
    args = dict(a.split('=', 1) for a in sys.argv[6:])
    done = {'unplug': 'unplugged', 'sysreset': 'sysreset-done'}[verb]
    try:
        q, alive = Qmp(f'{qdir}/{vm}.qmp'), Alive(f'{qdir}/{vm}.qmp2')
        alive.start()
        if verb == 'unplug':
            res = unplug(q, vm, sync, args)
        else:
            res = sysreset(q, vm, sync, int(pid), args)
        time.sleep(0.05)
        alive.stop = True
        res['mainloop_ms'] = ms(alive.worst)
    except Exception as e:      # QEMU went away or hangs: the test must hear it
        res = {'error': repr(e).replace(' ', '_')}
    line = ' '.join(f'{k} {v}' for k, v in res.items())
    print(line)
    with open(f'{sync}/{vm}.{done}.tmp', 'w') as f:
        f.write(line + '\n')
    os.rename(f'{sync}/{vm}.{done}.tmp', f'{sync}/{vm}.{done}')


main()
