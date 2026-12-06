#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""test_rec.py: self-test of the flight-recorder host tools (e72rr.py, e72dsp.py, e72rec-info,
e72rec-pcap, e72-dsp.lua, e72-replay's checks). Needs no phone, no qemu and no private data: it
writes small synthetic recordings and logs (test network values only: PLMN 001/01, LAC 1, CI 1,
ARFCN 1, a fake TLLI, a fake Kc, a computed IMEI) into a temporary directory and deletes it.
With tshark it also checks the decodes (and the Lua dissector when this tshark has Lua).

usage: test_rec.py [-v] [unittest options]
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import e72rr      # noqa: E402
import e72dsp     # noqa: E402

KC = bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88])     # fake key
FIFO_BYTE = 0x3b                                                  # a fake card byte in the SIM FIFO
MONO_NS, REAL_NS = 100 * 10**9, 1700000000 * 10**9
TLLI = 0xc0000001                                                 # a fake (random-range) TLLI
TOOLS = {n: os.path.join(HERE, n) for n in ('e72rec-info', 'e72rec-pcap', 'e72-replay')}


def rb(path):
    with open(path, 'rb') as f:
        return f.read()


def rt(path):
    with open(path) as f:
        return f.read()


def wb(path, data):
    with open(path, 'wb') as f:
        f.write(data)


def wt(path, text):
    with open(path, 'w') as f:
        f.write(text)


# ---- synthetic radio blocks (3GPP layouts, test values) ----
SI3 = bytes([0x49, 0x06, 0x1b, 0x00, 0x01, 0x00, 0xf1, 0x10, 0x00, 0x01, 0x48, 0x03, 0x0a, 0x28, 0x65, 0x04,
             0x79, 0x00, 0x00, 0x2b, 0x2b, 0x2b, 0x2b])          # SI3: CI 1, MCC 001 MNC 01, LAC 1
DUMMY = bytes([0x47, 0x94]) + b'\x2b' * 21                        # Packet Downlink Dummy Control Block
UA = bytes([0x01, 0x73, 0x01]) + b'\x2b' * 20                     # LAPDm UA
SABM = bytes([0x01, 0x3f, 0x01]) + b'\x2b' * 20                   # LAPDm SABM


def bits(v, n):
    return [(v >> (n - 1 - i)) & 1 for i in range(n)]


def pca_block():
    """Packet Control Acknowledgement with the fake TLLI"""
    b = [0, 1, 0, 0, 0, 0, 0, 0] + bits(0x01, 6) + bits(TLLI, 32) + bits(3, 2) + [0]
    b += [0] * (-len(b) % 8)
    out = bytearray(int(''.join(map(str, b[i:i + 8])), 2) for i in range(0, len(b), 8))
    return bytes(out).ljust(23, b'\x2b')


PCA = pca_block()
MCS1_DL = struct.pack('<I', 7 | (1 << 7) | (5 << 14) | (11 << 25)) + bytes([0x00, 0xc0]) + b'\x2b' * 22   # TFI 1 BSN 5
MCS1_UL = struct.pack('<I', (15 << 2) | (1 << 6) | (3 << 11) | (11 << 22)) + bytes([0x00, 0x40]) + b'\x2b' * 22 + b'\0'


# ---- MDI messages as the runtime sees them ----
def be16(v):
    return struct.pack('>H', v)


def dl_long(res, robj, msg, body, tag, seq, off):
    """DSP -> firmware long form: payload + descriptor (d0 tag, d1 swapped length, type 16, d3 window address)"""
    length = 4 + len(body)
    p = struct.pack('>I', tag) + bytes([0x12, 0x00, 0x7c, res]) + be16(length) + bytes([robj, 0x10, seq, msg]) + bytes(body)
    d = (tag, e72rr.swab16(length), 0x16000000, 0x140000 + off)
    return d, p


def ul_long(res, robj, sobj, msg, body, pa=0x17d60000):
    p = bytes([0x12, 0x7c, 0x00, res]) + be16(4 + len(body)) + bytes([robj, sobj, 0, msg]) + bytes(body)
    d = (struct.unpack('<I', p[0:4])[0], struct.unpack('<I', p[4:8])[0], 0x06000000 | struct.unpack('<H', p[8:10])[0], pa)
    return d, p


def dl_short(res, robj, msg, seq, body4, length=8):
    q = bytes([0x12, 0x00, 0x7c, res]) + be16(length) + bytes([robj, 0x10, seq, msg, 0x00, 0x04]) + bytes(body4)
    return struct.unpack('<4I', q)


def radio_body(chan, flags, fn, block, arfcn=1):
    return bytes([chan, 0, flags]) + fn.to_bytes(3, 'big') + be16(arfcn) + be16(625) + bytes(block)


def f002(base, sub, chan, dl, ul, arfcn=1):
    b = bytearray(50)
    b[0], b[2], b[6], b[7], b[8] = 4, 3, base, sub, chan
    b[10:12] = be16(arfcn)
    b[20], b[21] = dl, ul
    return bytes(b)


# frame numbers: an SDCCH/8 sub-channel 3 downlink block ends at FN % 51 = 15
FN_BCCH = 51 * 100 + 5
FN_SDCCH = 51 * 101 + 15
FN_PDCH = 52 * 200 + 3
FN_UL_PACCH = FN_PDCH + 13
FN_RACH = 51 * 102 + 7


def luhn_complete(d14):
    s = 0
    for i, c in enumerate(d14):
        d = int(c)
        if i & 1:
            d *= 2
            d -= 9 if d > 9 else 0
        s += d
    return d14 + str((10 - s % 10) % 10)


class Synth:
    """writes the synthetic recording; remembers what it wrote"""

    def __init__(self, path, images=(), text=(0, 0), env=None):
        self.f = open(path, 'wb')
        env = env if env is not None else ['E5RT_REC=/card/x/rec.e72rr', 'E5RT_QUIET=1', 'E5RT_IMEI_FILE=/run/x/imei',
                                           'E5RT_SIM_DEVICE=/dev/rapuyama-sim', 'E5RT_OS_CLOCK=1', 'E5RT_PROBES=/x/p.txt']
        self.w = e72rr.Writer(self.f, env=env, images=images, flags=1, text_crc=text[0], text_size=text[1], guard=0x12345600,
                              mono_ns=MONO_NS, real_ns=REAL_NS, align='User:\t\t0\nSystem:\t\t0\n')
        self.t = MONO_NS // 1000
        self.marks = {}

    def mark(self, name):
        self.marks[name] = (self.w.records - 1, self.w.iters, self.w.clk_prev)

    def clk(self, site=2, dt=1000):
        self.t += dt
        self.w.clk(site, self.t)

    def idle(self):
        w = self.w
        self.clk(1, 2000)
        w.rec(e72rr.POLL, 23, (2, e72rr.zz(0), 0, 0, 0, 0))
        self.clk(2, 100)
        w.rec(e72rr.SIM_READ, 43, (e72rr.zz(-1), 11, 0))
        self.clk(19, 10)
        w.status(31, 0, 0, self.st)
        w.rec(e72rr.MDI_READ, 33, (e72rr.zz(-1), 11, 0, 0, 0, 0, 0))

    def rx(self, d, p=b''):
        self.w.rec(e72rr.MDI_READ, 33, (e72rr.zz(16), 0) + tuple(d) + (0,), p)

    def tx(self, d, p=b''):
        self.w.rec(e72rr.MDI_WRITE, 34, tuple(d) + (e72rr.zz(16), 0, 0), p)

    def build(self):
        w = self.w
        w.rec(e72rr.OPEN, 26, (e72rr.zz(3), 0))
        w.rec(e72rr.MDI_BUFFERS, 29, (1, e72rr.zz(0), 0, 0), bytes(0x80000))
        self.st = [2, 0, 0, 0, 0, 0]
        w.status(30, 0, 0, self.st)
        w.rec(e72rr.RAMDRIVES, 39, (e72rr.zz(-1), 13, 0))
        w.rec(e72rr.OPEN, 27, (e72rr.zz(4), 0))
        for i in range(1, 301):
            w.iter(21, checkpoint=0xc0ffee00 + i)
            if i == 1:
                self.mark('iter1')
            self.idle()
            if i == 10:
                self.clk()
                self.tx(*ul_long(0xf0, 0x10, 0x03, 0x02, f002(1, 3, 0x80, 0, 0)))
                self.mark('f002 sdcch')
            elif i == 11:
                self.clk()
                self.rx(*dl_long(0xf0, 0x03, 0x80, radio_body(0x50, 0, FN_BCCH, SI3 + b'\0'), 0x0001b800, 1, 0x1000))
                self.mark('bcch')
            elif i == 12:
                self.clk()
                self.rx(*dl_long(0xf0, 0x03, 0x80, radio_body(0x80, 0, FN_SDCCH, UA + b'\0'), 0x0001b804, 2, 0x1100))
                self.mark('sdcch dl')
            elif i == 13:
                self.clk()
                self.tx(*ul_long(0xf0, 0x10, 0x03, 0x1b, bytes([0x00, 0x80, 0, 0]) + SABM))
                self.mark('sdcch ul')
            elif i == 14:
                self.clk()
                self.tx(*ul_long(0xf0, 0x10, 0x03, 0x14, bytes([2, 0]) + KC))
                self.mark('kc')
            elif i == 20:
                self.clk()
                self.tx(*ul_long(0xf0, 0x10, 0x03, 0x02, f002(3, 0x23, 0x91, 0xf0, 0x10)))
            elif i == 21:
                self.clk()
                self.rx(*dl_long(0xf0, 0x03, 0x80, radio_body(0x91, 2 << 1, FN_PDCH, DUMMY + b'\0'), 0x0001b808, 3, 0x1200))
                self.mark('pdch')
            elif i == 22:
                self.clk()
                self.rx(*dl_long(0xfd, 0x25, 0x80, radio_body(0x95, 0x10 | (1 << 1), FN_PDCH + 4, MCS1_DL), 0x0001b80c, 4, 0x1300))
                self.mark('egprs dl')
            elif i == 23:
                self.clk()
                self.tx(*ul_long(0xf0, 0x10, 0x03, 0x1b, bytes([0x08 | 3, 0x91]) + be16(FN_UL_PACCH & 0xffff) + PCA))
                self.mark('pacch ul')
            elif i == 24:
                self.clk(2, 30000)
                self.rx(*dl_long(0xf0, 0x03, 0x90, bytes([1]) + FN_UL_PACCH.to_bytes(3, 'big') + PCA[0:2], 0x0001b810, 5, 0x1400))
                self.mark('f090')
            elif i == 25:
                self.clk()
                self.rx(dl_short(0xf0, 0x03, 0x84, 6, bytes([0x05]) + FN_RACH.to_bytes(3, 'big')))
                self.mark('rach')
            elif i == 26:
                self.clk()
                self.rx(*dl_long(0xfd, 0x25, 0x81, bytes([0x51]) + (FN_PDCH + 26).to_bytes(3, 'big') + b'\x00\x01', 0x0001b814, 7, 0x1500))
                self.tx(*ul_long(0xfd, 0x00, 0x25, 0x01, bytes([0x01, 0x95]) + MCS1_UL))
                self.mark('egprs ul')
            elif i == 30:
                frame = bytes([0x15, 0x00, 0x6c, 0x15, 6, 0, 0x00, 0xa1, 0x01, 0xf0, 0x12, 0x00])
                w.rec(e72rr.POLL, 23, (2, e72rr.zz(1), 0, 0, 1, 0))
                w.rec(e72rr.ISI_READ, 40, (e72rr.zz(len(frame)), 0, 0), frame)
                self.mark('isi read')
                reply = bytes([0x15, 0x6c, 0x00, 0x15, 10, 0, 0xa1, 0x1f, 0x01, 0xf0, 0x13, 0x00, 0x01, 0x02, 0x00, 0x00])
                w.rec(e72rr.ISI_WRITE, 41, (len(reply), e72rr.zz(len(reply)), 0, 0), reply)
                self.mark('isi write')
            elif i == 31:
                w.rec(e72rr.SIM_MMIO, 44, (0xc6300100, 0x20, 1, 0, 0, e72rr.zz(0), 0, FIFO_BYTE))
                self.mark('sim fifo mmio')
                w.rec(e72rr.SIM_IOCTL, 45, (0, 0x21, 1, 0, 0, e72rr.zz(0), 0, FIFO_BYTE))
                self.mark('sim fifo reg')
                w.rec(e72rr.SIM_IOCTL, 48, (1, 2, 3, 0, 0, e72rr.zz(0), 0, 0x45fd))
                w.rec(e72rr.SIM_READ, 43, (e72rr.zz(4), 0, 0x10))
            elif i == 32:
                w.rec(e72rr.MDI_DSP_GET, 35, (0x2000, 16, e72rr.zz(0), 0, 0), bytes(range(16)))
                self.mark('dsp get')
                w.rec(e72rr.MDI_DSP_PUT, 37, (0x3000, 32, 0x1234abcd, e72rr.zz(0), 0))
                w.rec(e72rr.OPEN, 28, (e72rr.zz(9), 0))
                w.rec(e72rr.POOL2_PREAD, 38, (0x100, 16, e72rr.zz(16), 0, 0), bytes(16))
            elif i == 40:
                self.clk()
                self.rx(*dl_long(0xf0, 0x03, 0x83, bytes([0xc4, 0x80, 0x80]), 0x0001b818, 8, 0x1600))
                self.mark('f083')
                self.rx((0, 0, 0x09020004, 0x17d60000))
                self.mark('ctl')
                self.st = [2, 5, 0x00050005, 6, 5, 0]
                w.status(31, 0, 0, self.st)
                self.mark('status change')
        w.end(2, 121, 0, b'User:\t\t0\nSystem:\t\t0\n')
        self.mark('end')
        self.f.close()


class T(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix='test_rec-')
        os.chmod(cls.tmp, 0o700)
        cls.rec = os.path.join(cls.tmp, 'rec')
        os.mkdir(cls.rec)
        cls.images = []
        for name, size in (('10480000.bin', 64), ('17d50000.bin', 32)):
            data = bytes((i * 7) & 255 for i in range(size))
            with open(os.path.join(cls.rec, name), 'wb') as f:
                f.write(data)
            cls.images.append((name, size, e72rr.crc32(data)))
        cls.binary = b'\x7fELF' + bytes(range(256)) * 4         # a stand-in for e72rt (the replay never runs here)
        cls.s = Synth(os.path.join(cls.rec, 'rec.e72rr'), images=cls.images, text=(e72rr.crc32(cls.binary), len(cls.binary)))
        cls.s.build()
        cls.md5 = __import__('hashlib').md5(cls.binary).hexdigest()
        with open(os.path.join(cls.rec, 'meta.txt'), 'w') as f:
            f.write('e72rt flight recording (test_rec.py)\nkernel: Linux 6.12.0 armv6l\ne72rt md5: %s\n'
                    'debug.env: E5RT_REC=1\nend: uptime 200 s, e72rt exit status 121\n' % cls.md5)
        cls.pcap = os.path.join(cls.tmp, 'rec.pcapng')
        cls.run_tool('e72rec-pcap', cls.rec, '-o', cls.pcap, '-q')

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    @staticmethod
    def run_tool(name, *args, env=None, check=True):
        e = dict(os.environ)
        e.update(env or {})
        p = subprocess.run([sys.executable, TOOLS[name]] + list(args), capture_output=True, text=True, env=e)
        if check and p.returncode != 0:
            raise AssertionError('%s %s: exit %d\n%s%s' % (name, ' '.join(args), p.returncode, p.stdout, p.stderr))
        return p

    def records(self):
        rd = e72rr.Reader(self.rec)
        return rd, list(rd.records())

    def at(self, mark):
        return self.records()[1][self.s.marks[mark][0]]

    # ---- the format ----
    def test_header(self):
        h = e72rr.Reader(self.rec).header
        self.assertEqual((h.version, h.flags, h.guard, h.ckpt_every, h.mono_ns, h.real_ns, h.ring),
                         (1, 1, 0x12345600, 128, MONO_NS, REAL_NS, 4 << 20))
        self.assertTrue(h.fake)
        self.assertEqual(h.images, self.images)
        self.assertEqual(h.env_dict()['E5RT_QUIET'], '1')
        self.assertEqual(h.size, self.s.w.header_size)
        self.assertEqual(h.tail, 0)

    def test_counts(self):
        rd, recs = self.records()
        w = self.s.w
        self.assertTrue(rd.complete)
        self.assertEqual((rd.count, rd.iterations, rd.same, rd.bytes), (w.records, w.iters, w.same, w.bytes))
        self.assertEqual(len(recs), w.records)
        self.assertEqual(os.path.getsize(os.path.join(self.rec, 'rec.e72rr')), rd.header.size + rd.bytes)
        self.assertGreater(rd.same, rd.count // 3)
        self.assertEqual([r.index for r in recs], list(range(len(recs))))

    def test_iterations_and_time(self):
        rd, recs = self.records()
        iters = [r for r in recs if r.kind == e72rr.ITER]
        self.assertEqual([r.iter for r in iters], list(range(1, 301)))
        ck = [r for r in recs if r.kind == e72rr.CKPT]
        self.assertEqual([r.iter for r in ck], [1, 128, 256])
        self.assertEqual([r.f[0] for r in ck], [0xc0ffee01, 0xc0ffee80, 0xc0ffef00])
        for name, (idx, it, t) in self.s.marks.items():
            self.assertEqual((recs[idx].iter, recs[idx].vt), (it, t if t else MONO_NS // 1000), name)
        self.assertEqual(recs[0].vt, MONO_NS // 1000)          # before the first CLK: the start time
        clks = [r.vt for r in recs if r.kind == e72rr.CLK]
        self.assertEqual(clks, sorted(clks))
        self.assertEqual((rd.first_clk, rd.last_clk), (clks[0], clks[-1]))

    def test_same_and_status(self):
        rd, recs = self.records()
        polls = [r for r in recs if r.kind == e72rr.POLL and r.same]
        self.assertTrue(polls and all(r.f == (2, 0, 0, 0, 0, 0) for r in polls))
        st = [r for r in recs if r.kind == e72rr.MDI_STATUS]
        self.assertEqual(st[0].status, (2, 0, 0, 0, 0, 0))
        self.assertEqual(self.at('status change').status, (2, 5, 0x00050005, 6, 5, 0))
        self.assertEqual(st[-1].status, (2, 5, 0x00050005, 6, 5, 0))

    def test_end(self):
        rd, recs = self.records()
        e = rd.end
        self.assertIs(recs[-1].kind, e72rr.END)
        self.assertEqual((e.f[0], e72rr.unzz(e.f[1]), e.f[2], e.f[3]), (2, 121, 300, 0))
        self.assertIn('exit 121 (firmware reset) after 300 iterations', e72rr.end_text(e))
        self.assertEqual(e.payload, b'User:\t\t0\nSystem:\t\t0\n')

    def test_truncated(self):
        data = rb(os.path.join(self.rec, 'rec.e72rr'))
        rd, recs = self.records()
        big = next(r for r in recs if r.kind == e72rr.MDI_BUFFERS)
        # (cut, records before, the cut record's fields complete: the replay counts it too)
        for cut, want, partial in ((big.poff + 1000, big.index, True), (recs[-2].offset + 1, recs[-2].index, False),
                                   (len(data) - 1, len(recs) - 1, True), (big.offset + 3, big.index, False)):
            r2 = e72rr.Reader(data[:cut])
            n = sum(1 for _ in r2.records())
            self.assertEqual((n, r2.truncated, r2.error), (want, recs[want].offset, None))
            self.assertIsNone(r2.end)
            self.assertEqual(r2.replay_count, want + partial)
            if partial:
                self.assertEqual(r2.partial[:4], (want, recs[want].offset, recs[want].kind, recs[want].site))
                self.assertEqual(r2.partial[5], cut - recs[want].poff)
            else:
                self.assertIsNone(r2.partial)
        # the inspector gives the replay's count for a file cut inside a payload
        cutf = os.path.join(self.tmp, 'cut.e72rr')
        wb(cutf, data[:big.poff + 1000])
        out = self.run_tool('e72rec-info', cutf).stdout
        self.assertIn('the replay counts %d' % (big.index + 1), out)
        self.assertRegex(out, r'cut +record #%d \(MDI_BUFFERS' % big.index)
        out = self.run_tool('e72rec-info', cutf, '--stats').stdout
        self.assertIn('records %d, iterations %d (%d complete + record #%d cut inside its payload)' % (
            big.index + 1, recs[big.index].iter, big.index, big.index), out)

    def test_corrupt(self):
        data = bytearray(rb(os.path.join(self.rec, 'rec.e72rr')))
        rd, recs = self.records()
        r = recs[40]
        bad = bytes(data)
        b = bytearray(bad)
        b[r.offset] = 0x7f
        r2 = e72rr.Reader(bytes(b))
        self.assertEqual(sum(1 for _ in r2.records()), 40)
        self.assertEqual(r2.error[:2], (40, r.offset))
        sm = next(x for x in recs if x.same and x.kind == e72rr.POLL)     # SAME of another kind than the reference
        b = bytearray(bad)
        b[sm.offset] = 0x80 | e72rr.SIM_READ
        r3 = e72rr.Reader(bytes(b))
        list(r3.records())
        self.assertEqual(r3.error[0], sm.index)
        b = bytearray(bad[:r.offset]) + bytes([e72rr.CLK, 2]) + b'\xff' * 10 + b'\x01'   # an 11-byte varint
        r4 = e72rr.Reader(bytes(b))
        list(r4.records())
        self.assertEqual(r4.error[0], 40)

    def test_header_refusals(self):
        data = rb(os.path.join(self.rec, 'rec.e72rr'))
        cases = {'magic': b'E72RR2' + data[6:], 'version': data[:6] + b'\x02\x00' + data[8:],
                 'size': data[:8] + struct.pack('<I', 40) + data[12:], 'short': data[:100],
                 'lists': data[:56] + b'\xff\xff' + data[58:]}
        for what, b in cases.items():
            with self.assertRaises(e72rr.FormatError, msg=what):
                e72rr.Reader(b)

    def test_parse_when(self):
        self.assertEqual(e72rr.parse_when('1234.567'), ('t', 1234567000))
        self.assertEqual(e72rr.parse_when('12'), ('t', 12000000))
        self.assertEqual(e72rr.parse_when('0.000001'), ('t', 1))
        self.assertEqual(e72rr.parse_when('#77'), ('#', 77))
        self.assertEqual(e72rr.parse_when('123456789012.5'), ('t', 123456789012500000))
        self.assertEqual(e72rr.parse_when('#' + '9' * 18), ('#', 10 ** 18 - 1))
        # the runtime's limits (rp_when): 12 integer digits, 6 decimals, 18 index digits, < 24 characters
        for bad in ('-1', '1.2345678', '#x', 'abc', '1e3', '1234567890123.5', '#' + '1' * 19, '1' * 12 + '.' + '1' * 11, '#', ''):
            with self.assertRaises(ValueError, msg=bad):
                e72rr.parse_when(bad)

    def test_writer_roundtrip_values(self):
        for v in (0, 1, 127, 128, 300, 2**32 - 1, 2**63, 2**64 - 1):
            self.assertEqual(e72rr.Reader(self._one(e72rr.CKPT, (v,))).records().__next__().f, (v,))
        for v in (0, -1, 1, -2**31, 2**31 - 1, -2**63):
            self.assertEqual(e72rr.unzz(e72rr.zz(v)), v)

    def _one(self, kind, fields, payload=b''):
        import io
        f = io.BytesIO()
        w = e72rr.Writer(f)
        w.rec(kind, 21, fields, payload)
        return f.getvalue()

    # ---- DSP messages ----
    def test_dsp_parse(self):
        d, p = ul_long(0xf0, 0x10, 0x03, 0x14, bytes([2, 0]) + KC)
        m = e72dsp.parse(e72dsp.UL, d, p)
        self.assertTrue(m.redacted)
        self.assertNotIn(KC, m.raw)
        self.assertEqual(m.raw[12:20], bytes(8))
        self.assertEqual(m.name, 'ciphering start')
        d = dl_short(0xf0, 0x03, 0x84, 6, bytes([0x05]) + FN_RACH.to_bytes(3, 'big'))
        m = e72dsp.parse(e72dsp.DL, d)
        self.assertEqual((m.form, m.res, m.msg, m.seq, m.fn, m.name), ('short', 0xf0, 0x84, 6, FN_RACH, 'RACH sent'))
        d, p = dl_long(0xf0, 0x03, 0x80, radio_body(0x50, 0, FN_BCCH, SI3 + b'\0'), 0x0001b800, 1, 0x1000)
        m = e72dsp.parse(e72dsp.DL, d, p)
        self.assertEqual((m.chan, m.fn, len(m.raw)), (0x50, FN_BCCH, 48))
        self.assertIn('radio block BCCH fn %d' % FN_BCCH, e72dsp.describe(m))
        m = e72dsp.parse(e72dsp.DL, d, p[:30])             # a log line shows less: the full length from the header
        self.assertTrue(m.truncated)
        self.assertEqual(m.full, 48)

    # ---- e72rec-info ----
    def test_info_summary(self):
        out = self.run_tool('e72rec-info', self.rec, check=False)
        self.assertEqual(out.returncode, 0, out.stderr)
        w = self.s.w
        self.assertIn('%d records (%d%% repeats), %d bytes, %d iterations' % (w.records, w.same * 100 // w.records, w.bytes, w.iters),
                      out.stdout)
        self.assertIn('E5RT_REC=<hidden> E5RT_QUIET=1 E5RT_IMEI_FILE=<hidden> E5RT_SIM_DEVICE=<hidden> E5RT_OS_CLOCK=1 '
                      'E5RT_PROBES=<hidden>', out.stdout)
        self.assertIn('exit 121 (firmware reset) after 300 iterations', out.stdout)
        self.assertIn('e72rt md5: ' + self.md5, out.stdout)
        self.assertIn('fake devices', out.stdout)

    def test_info_stats(self):
        out = self.run_tool('e72rec-info', self.rec, '--stats').stdout
        w = self.s.w
        self.assertRegex(out, r'total\s+%d\s+%d\s+%d' % (w.records, w.bytes, w.same))
        self.assertIn('records %d, iterations %d' % (w.records, w.iters), out)
        self.assertRegex(out, r'POLL\s+23/serve\s+301\s')       # one per iteration + the one before the ISI frame

    def test_info_timeline(self):
        out = self.run_tool('e72rec-info', self.rec, '--timeline').stdout
        lines = out.splitlines()
        idx, it, t = self.s.marks['bcch']

        def line(mark):
            i = self.s.marks[mark][0]
            return next(x for x in lines if re.search(r' #%d +' % i, x))
        self.assertIn('%s it %7d #%-8d' % (e72rr.fmt_time(t), it, idx), line('bcch'))
        self.assertIn('radio block BCCH fn %d' % FN_BCCH, line('bcch'))
        self.assertIn('tn 1', line('sdcch dl'))
        self.assertIn('channel activation SDCCH base tn 1 sub 3', line('f002 sdcch'))
        self.assertIn('ciphering start algorithm 2, Kc not shown', line('kc'))
        self.assertIn('PDCH CS-1 fn %d slot 2' % FN_PDCH, line('pdch'))
        self.assertIn('tn 5', line('pdch'))
        self.assertIn('MCS-1', line('egprs dl'))
        self.assertIn('UL control block PDCH CS-1 slot 3 fn16', line('pacch ul'))
        self.assertIn('tn 6', line('pacch ul'))
        self.assertIn('RACH sent (short) ra 05 fn %d' % FN_RACH, line('rach'))
        self.assertIn('ISI linux>fw MTC(15)', line('isi read'))
        self.assertIn('msg f0/12 len 12', line('isi read'))
        self.assertIn('value (fifo)', line('sim fifo mmio'))
        self.assertIn('value (fifo)', line('sim fifo reg'))
        self.assertIn('AP buffer done', line('ctl'))
        self.assertIn('END  exit 121 (firmware reset)', out)
        self.assertIn('records %d, iterations %d' % (self.s.w.records, self.s.w.iters), out)
        self.assertNotIn('MDI_READ 33/pump ret -1', out)       # EAGAIN reads only with --every
        every = self.run_tool('e72rec-info', self.rec, '--timeline', '--every', '--kinds', 'mdi').stdout
        self.assertIn('MDI_READ 33/pump ret -1 (Resource temporarily unavailable)', every)
        # windows: by time and by record
        a, b = self.s.marks['bcch'][2], self.s.marks['pacch ul'][2]
        win = self.run_tool('e72rec-info', self.rec, '--timeline', '--from', e72rr.fmt_time(a), '--to', e72rr.fmt_time(b)).stdout
        self.assertIn('radio block BCCH', win)
        self.assertIn('UL control block', win)
        self.assertNotIn('channel activation SDCCH', win)
        self.assertNotIn('RACH sent', win)
        win = self.run_tool('e72rec-info', self.rec, '--timeline', '--from', '#%d' % self.s.marks['rach'][0],
                            '--to', '#%d' % self.s.marks['rach'][0]).stdout
        self.assertEqual(len([x for x in win.splitlines() if ' it ' in x]), 1)

    def test_info_hex_private(self):
        out = self.run_tool('e72rec-info', self.rec, '--timeline', '--hex', '--kinds', 'all', '--every', '--hex-max', '600000').stdout
        flat = out.replace('\n', ' ')
        self.assertNotIn(' '.join('%02x' % x for x in KC), flat)
        self.assertNotIn(KC.hex(), flat)
        kc_line = next(i for i, x in enumerate(out.splitlines()) if 'ciphering start' in x)
        self.assertIn('12 7c 00 f0 00 0e 10 03 00 14 02 00 00 00 00 00 00 00 00 00', out.splitlines()[kc_line + 1])
        for x in out.splitlines():
            if 'SIM_MMIO' in x or ('SIM_IOCTL' in x and 'REG' in x):
                self.assertNotIn('%08x' % FIFO_BYTE, x)
        self.assertIn('0000: 00 01 b8 00 12 00 7c f0 00 26 03 10 01 80 50 00 00', out)     # the BCCH message as recorded

    # ---- e72rec-pcap ----
    def read_pcap(self, path=None):
        b = rb(path or self.pcap)
        p, ifs, pk = 0, [], []
        while p < len(b):
            t, n = struct.unpack_from('<II', b, p)
            if t == 1:
                ifs.append(struct.unpack_from('<H', b, p + 8)[0])
            elif t == 6:
                ifid, hi, lo, cap, orig = struct.unpack_from('<IIIII', b, p + 8)
                opts = b[p + 28 + cap + (-cap % 4):p + n - 4]
                comment, flags, q = None, None, 0
                while q + 4 <= len(opts):
                    code, ln = struct.unpack_from('<HH', opts, q)
                    if code == 1:
                        comment = opts[q + 4:q + 4 + ln].decode()
                    elif code == 2:
                        flags = struct.unpack_from('<I', opts, q + 4)[0]
                    q += 4 + ln + (-ln % 4)
                pk.append(dict(ifid=ifid, ts=(hi << 32) | lo, data=b[p + 28:p + 28 + cap], orig=orig, comment=comment, flags=flags))
            p += n
        return ifs, pk

    def gsmtaps(self, pk):
        out = []
        for x in pk:
            if x['ifid'] == 0:
                g = x['data'][42:]
                ts, arfcn, fn, sub, ss = g[3], struct.unpack('>H', g[4:6])[0], struct.unpack('>I', g[8:12])[0], g[12], g[14]
                out.append(dict(x, tn=ts, arfcn=arfcn & 0x3fff, ul=bool(arfcn & 0x4000), fn=fn, sub=sub, ss=ss, block=g[16:]))
        return out

    def test_pcap_structure(self):
        ifs, pk = self.read_pcap()
        self.assertEqual(ifs, [1, 113, 147])
        self.assertNotIn(KC, rb(self.pcap))
        g = self.gsmtaps(pk)
        self.assertEqual(sorted((x['sub'], x['ul']) for x in g),
                         sorted([(1, False), (8, False), (8, True), (11, False), (13, False), (11, True), (3, True), (13, True)]))
        ts = [x['ts'] for x in pk]
        self.assertEqual(ts, sorted(ts))

    def test_pcap_gsmtap_fields(self):
        g = {(x['sub'], x['ul']): x for x in self.gsmtaps(self.read_pcap()[1])}
        bcch = g[(1, False)]
        self.assertEqual((bcch['tn'], bcch['fn'], bcch['arfcn'], bcch['block']), (0, FN_BCCH - 3, 1, SI3))
        t = self.s.marks['bcch'][2]
        self.assertEqual(bcch['ts'], REAL_NS // 1000 + t - MONO_NS // 1000)
        self.assertEqual(bcch['flags'], 1)
        self.assertIn('#%d it %d' % self.s.marks['bcch'][:2], bcch['comment'])
        sd = g[(8, False)]
        self.assertEqual((sd['tn'], sd['ss'], sd['fn']), (1, 3, FN_SDCCH - 3))
        su = g[(8, True)]
        self.assertEqual((su['tn'], su['ss'], su['arfcn'], su['block']), (1, 3, 1, SABM))
        self.assertEqual(su['fn'] % 51, 15 + 4 * 3)
        self.assertTrue(0 < su['fn'] - FN_SDCCH <= 51)
        pd = g[(11, False)]
        self.assertEqual((pd['tn'], pd['fn'], pd['block']), (3 + 2, FN_PDCH - 3, DUMMY))
        pu = g[(11, True)]
        self.assertEqual((pu['tn'], pu['fn'], pu['block'], pu['flags']), (3 + 3, FN_UL_PACCH, PCA, 2))
        self.assertIn('f0/90 confirmation', pu['comment'])
        self.assertEqual(pu['ts'], REAL_NS // 1000 + self.s.marks['f090'][2] - MONO_NS // 1000)
        ra = g[(3, True)]
        self.assertEqual((ra['fn'], ra['block'], ra['tn']), (FN_RACH, b'\x05', 0))
        ed = g[(13, False)]
        self.assertEqual((ed['tn'], ed['fn'], len(ed['block'])), (3 + 1, FN_PDCH + 4 - 3, 27))
        eu = g[(13, True)]
        self.assertEqual((eu['tn'], eu['fn'], len(eu['block'])), (3 + 3, FN_PDCH + 26, 27))

    def test_pcap_isi_dsp(self):
        pk = self.read_pcap()[1]
        isi = [x for x in pk if x['ifid'] == 1]
        self.assertEqual(len(isi), 2)
        hdr = struct.unpack('>HHH8sH', isi[0]['data'][:16])
        self.assertEqual((hdr[0], hdr[1], hdr[2], hdr[3][0], hdr[4]), (4, 820, 1, 0x15, 0x00f5))
        self.assertEqual(isi[0]['data'][16:21], bytes([0x00, 0x6c, 0x15, 0x00, 6]))
        self.assertEqual(struct.unpack('>H', isi[1]['data'][16:18])[0], 0x6c00)
        dsp = [x for x in pk if x['ifid'] == 2]
        kc = [x for x in dsp if x['data'][1] == 1 and x['data'][28 + 3] == 0xf0 and x['data'][28 + 9] == 0x14]
        self.assertEqual(len(kc), 1)
        self.assertEqual(kc[0]['data'][3], 2)                     # flag: Kc zeroed
        self.assertEqual(kc[0]['data'][28 + 12:28 + 20], bytes(8))
        names = {e72dsp.MSG_NAMES.get((x['data'][1], x['data'][28 + (7 if x['data'][1] == 0 else 3)],
                                       x['data'][28 + (13 if x['data'][1] == 0 else 9)])) for x in dsp if len(x['data']) > 40}
        self.assertTrue({'channel activation', 'ciphering start', 'RXLEV report', 'UL block request'} <= names, names)
        self.assertTrue(any(x['data'][2] == 0x09 for x in dsp))  # the control descriptor
        radio = [x for x in dsp if len(x['data']) > 41 and x['data'][1] == 0 and x['data'][28 + 13] == 0x80]
        self.assertEqual(radio, [])                               # radio blocks only as GSMTAP (without --dsp-all)
        idx = struct.unpack('>I', kc[0]['data'][20:24])[0]
        self.assertEqual(idx, self.s.marks['kc'][0])

    def test_pcap_options(self):
        out = os.path.join(self.tmp, 'w.pcapng')
        a, b = self.s.marks['bcch'][2], self.s.marks['pdch'][2]
        self.run_tool('e72rec-pcap', self.rec, '-o', out, '-q', '--if', 'gsmtap', '--from', e72rr.fmt_time(a), '--to', e72rr.fmt_time(b))
        g = self.gsmtaps(self.read_pcap(out)[1])
        self.assertEqual(sorted(x['sub'] for x in g), [1, 8, 8, 11])
        self.assertEqual({x['ifid'] for x in self.read_pcap(out)[1]}, {0})
        self.run_tool('e72rec-pcap', self.rec, '-o', out, '-q', '--dsp-all', '--no-comments')
        pk = self.read_pcap(out)[1]
        self.assertTrue(all(x['comment'] is None for x in pk))
        self.assertTrue(any(x['ifid'] == 2 and len(x['data']) > 41 and x['data'][28 + 13] == 0x80 for x in pk))
        self.assertNotIn(KC, rb(out))

    def synth_log(self):
        """the same traffic as an e72rt log (mdi rx + rxfull, txfull + mdi tx, host lines)"""
        lines = []
        ms = 100500

        def hexs(b):
            return ''.join(' %02x' % x for x in b)
        for kind, d, p in (('rx',) + dl_long(0xf0, 0x03, 0x80, radio_body(0x50, 0, FN_BCCH, SI3 + b'\0'), 0x0001b800, 1, 0x1000),
                           ('tx',) + ul_long(0xf0, 0x10, 0x03, 0x02, f002(1, 3, 0x80, 0, 0)),
                           ('rx',) + dl_long(0xf0, 0x03, 0x80, radio_body(0x80, 0, FN_SDCCH, UA + b'\0'), 0x0001b804, 2, 0x1100),
                           ('tx',) + ul_long(0xf0, 0x10, 0x03, 0x1b, bytes([0x00, 0x80, 0, 0]) + SABM),
                           ('tx',) + ul_long(0xf0, 0x10, 0x03, 0x14, bytes([2, 0]) + KC),
                           ('tx',) + ul_long(0xf0, 0x10, 0x03, 0x02, f002(3, 0x23, 0x91, 0xf0, 0x10)),
                           ('rx',) + dl_long(0xfd, 0x25, 0x80, radio_body(0x95, 0x10 | 2, FN_PDCH + 4, MCS1_DL), 0x0001b80c, 4, 0x1300),
                           ('tx',) + ul_long(0xf0, 0x10, 0x03, 0x1b, bytes([0x0b, 0x91]) + be16(FN_UL_PACCH & 0xffff) + PCA),
                           ('rx',) + dl_long(0xf0, 0x03, 0x90, bytes([1]) + FN_UL_PACCH.to_bytes(3, 'big') + PCA[0:2],
                                             0x0001b810, 5, 0x1400)):
            ms += 7
            if kind == 'rx':
                lines.append('mdi rx %08x %08x %08x %08x' % d)
                lines.append('rxfull %d %d:%s' % (ms, len(p), hexs(p[:64])))
            else:
                lines.append('txfull %d %d:%s' % (ms, len(p), hexs(p[:1024])))
                lines.append('mdi tx %08x %08x %08x %08x' % d)
        lines.append('mdi rx %08x %08x %08x %08x' % dl_short(0xf0, 0x03, 0x84, 6, bytes([0x05]) + FN_RACH.to_bytes(3, 'big')))
        frame = bytes([0x15, 0x00, 0x6c, 0x15, 6, 0, 0x00, 0xa1, 0x01, 0xf0, 0x12, 0x00])
        lines.append('host tx (%d):%s' % (len(frame), hexs(frame)))
        path = os.path.join(self.tmp, 'e72rt.log')
        with open(path, 'w') as f:
            f.write('\n'.join(['some other line', 'SBIF RAM drives 9/10: test'] + lines) + '\n')
        return path

    # lines of a damaged log: the exporter skips them (counted) or exports what they show, never fails
    GARBAGE = ('rxfull 100600 99999999999: 00', 'rxfull 5 4294967300: 00', 'txfull 100601 4294967300: 01 02',
               'host tx (4294967300): 00 01 02 03 04 05 06', 'host rx (70000): 15 00 6c 15 06 00 00 a1 01 f0',
               'periph 99999999999999999999 x', 'rxfull 99999999999999999999 12: 00 01',
               'txfull 0:', 'mdi rx ffffffff ffffffff ffffffff ffffffff', 'mdi tx 00000000 00000000 00000000 00000000',
               'rxfull 100602 12: 00', 'txfull 100603 30: 00 80 00 03 0a 00 14 10 01', '\x00\xff binary junk \x80')

    def test_log_garbage(self):
        good = self.synth_log()
        text = rt(good).splitlines()
        path = os.path.join(self.tmp, 'garbage.log')
        with open(path, 'w', errors='surrogateescape') as f:
            f.write('\n'.join(text[:4] + list(self.GARBAGE) + text[4:]) + '\n')
        out = os.path.join(self.tmp, 'garbage.pcapng')
        r = self.run_tool('e72rec-pcap', path, '-o', out, check=False)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn('Traceback', r.stderr)
        self.assertIn('7 line(s) with an impossible length or time skipped (line 5, 6, 7, 8, 9, 10, 11)', r.stderr)
        self.assertTrue(self.read_pcap(out)[1])
        self.assertNotIn(KC, rb(out))
        if shutil.which('tshark'):
            t = subprocess.run(['tshark', '-r', out], capture_output=True, text=True)
            self.assertEqual(t.returncode, 0, t.stderr)
        for line in self.GARBAGE:      # each line on its own
            wt(path, line + '\n')
            r = self.run_tool('e72rec-pcap', path, '-o', out, '-q', check=False)
            self.assertEqual(r.returncode, 0, (line, r.stderr))
            self.read_pcap(out)

    def test_huge_lengths_recording(self):
        """syntactically valid records whose length fields are larger than any packet can say"""
        path = os.path.join(self.tmp, 'huge.e72rr')
        frame = bytes([0x15, 0x00, 0x6c, 0x15, 6, 0, 0x00, 0xa1, 0x01, 0xf0, 0x12, 0x00])
        with open(path, 'wb') as f:
            w = e72rr.Writer(f)
            w.clk(2, 1000000)
            w.rec(e72rr.ISI_WRITE, 41, (100000, e72rr.zz(100000), 0, len(frame)), frame)
            w.rec(e72rr.ISI_READ, 40, (e72rr.zz(100000), 0, len(frame)), frame)
            w.rec(e72rr.ISI_WRITE, 41, (2 ** 40, e72rr.zz(2 ** 40), 0, len(frame)), frame)
            w.rec(e72rr.ISI_READ, 40, (e72rr.zz(2 ** 62), 0, len(frame)), frame)
            d, p = dl_long(0xf0, 0x03, 0x80, radio_body(0x50, 0, FN_BCCH, SI3 + b'\0'), 0x0001b800, 1, 0x1000)
            w.rec(e72rr.MDI_READ, 33, (e72rr.zz(2 ** 40), 0) + d + (len(p),), p)
            w.rec(e72rr.MDI_WRITE, 34, (0xffffffff, 0xffffffff, 0x06ffffff, 0xffffffff, e72rr.zz(16), 0, 4), b'\xff' * 4)
            w.clk(2, 2 ** 63)
            w.rec(e72rr.ISI_WRITE, 41, (len(frame), e72rr.zz(len(frame)), 0, len(frame)), frame)
            w.end()
        out = os.path.join(self.tmp, 'huge.pcapng')
        r = self.run_tool('e72rec-pcap', path, '-o', out, check=False)
        self.assertEqual(r.returncode, 0, r.stderr)
        pk = self.read_pcap(out)[1]
        isi = [x for x in pk if x['ifid'] == 1]
        self.assertEqual(len(isi), 5)
        self.assertEqual((isi[0]['orig'], struct.unpack('>H', isi[0]['data'][19:21])[0]), (16 + 100000 - 1, 0xffff))
        self.assertEqual(isi[2]['orig'], 0xffffffff)
        if shutil.which('tshark'):
            t = subprocess.run(['tshark', '-r', out], capture_output=True, text=True)
            self.assertEqual(t.returncode, 0, t.stderr)
        r = self.run_tool('e72rec-info', path, '--timeline', '--hex', '--kinds', 'all', check=False)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_log_mode(self):
        log = self.synth_log()
        a = os.path.join(self.tmp, 'log.pcapng')
        r = self.run_tool('e72rec-pcap', log, '-o', a)
        self.assertIn('Kc zeroed in 1 message(s)', r.stderr)
        g = {(x['sub'], x['ul']): x for x in self.gsmtaps(self.read_pcap(a)[1])}
        self.assertEqual(set(g), {(1, False), (8, False), (8, True), (13, False), (11, True), (3, True)})
        self.assertEqual(g[(1, False)]['ts'], 100507000)
        self.assertEqual((g[(8, True)]['tn'], g[(11, True)]['tn'], g[(11, True)]['fn']), (1, 6, FN_UL_PACCH))
        self.assertNotIn(KC, rb(a))
        self.assertEqual(len([x for x in self.read_pcap(a)[1] if x['ifid'] == 1]), 1)
        # the log as a recording: the recording path exports the same packets
        rec = os.path.join(self.tmp, 'fromlog.e72rr')
        with open(rec, 'wb') as f:
            e72rr.log_to_recording(log, f)
        b = os.path.join(self.tmp, 'fromlog.pcapng')
        self.run_tool('e72rec-pcap', rec, '-o', b, '-q', '--no-comments')
        self.run_tool('e72rec-pcap', log, '-o', a, '-q', '--no-comments')
        pa, pb = self.read_pcap(a)[1], self.read_pcap(b)[1]
        for ifid in (0, 1):
            self.assertEqual([(x['ts'], x['data'], x['orig']) for x in pa if x['ifid'] == ifid],
                             [(x['ts'], x['data'], x['orig']) for x in pb if x['ifid'] == ifid])
        def strip(pk):          # the DSP packets without their record index and iteration (none in a log)
            return [(x['ts'], x['data'][:20] + x['data'][28:], x['orig']) for x in pk if x['ifid'] == 2]
        self.assertEqual(strip(pa), strip(pb))

    @unittest.skipUnless(shutil.which('tshark'), 'no tshark')
    def test_tshark(self):
        out = subprocess.run(['tshark', '-r', self.pcap], capture_output=True, text=True).stdout
        for want in ('System Information Type 3', 'func=UA', 'func=SABM', 'PACKET_DOWNLINK_DUMMY_CONTROL_BLOCK',
                     'PACKET_CONTROL_ACKNOWLEDGEMENT',
                     'EGPRS DL DATA: MCS1 TFI=1 BSN1=5', 'EGPRS UL DATA: MCS1 TFI=1 BSN1=3', 'RACH', 'Host → Modem', 'Modem → Host'):
            self.assertIn(want, out)
        self.assertNotIn('Malformed', out)
        v = subprocess.run(['tshark', '-r', self.pcap, '-V', '-Y', 'gsmtap.chan_type == 1'], capture_output=True, text=True).stdout
        self.assertIn('Location Area Code (LAC): 0x0001 (1)', v)
        self.assertIn('Cell CI: 0x0001 (1)', v)

    @unittest.skipUnless(shutil.which('tshark'), 'no tshark')
    def test_lua_dissector(self):
        lua = os.path.join(HERE, 'e72-dsp.lua')
        if not re.search(r'\+Lua|with Lua', subprocess.run(['tshark', '-v'], capture_output=True, text=True).stdout):
            self.skipTest('this tshark has no Lua')
        p = subprocess.run(['tshark', '-X', 'lua_script:' + lua, '-r', self.pcap, '-Y', 'e72dsp'], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertNotIn('Lua: Error', p.stderr)
        for want in ('channel activation SDCCH', 'ciphering start', 'RXLEV report', 'UL block request', 'AP buffer done',
                     'fw>dsp f0 03>10'):
            self.assertIn(want, p.stdout)
        v = subprocess.run(['tshark', '-X', 'lua_script:' + lua, '-r', self.pcap, '-V', '-Y', 'e72dsp.msg == 0x14'],
                           capture_output=True, text=True).stdout
        self.assertIn('Kc zeroed: True', v)
        self.assertIn('Record (#index): %d' % self.s.marks['kc'][0], v)

    def test_lua_tables_match(self):
        """the Lua dissector names what e72dsp.py names"""
        lua = rt(os.path.join(HERE, 'e72-dsp.lua'))
        for (_, _, msg), name in e72dsp.MSG_NAMES.items():
            self.assertRegex(lua, r'\[0x%02x\] = "%s"' % (msg, re.escape(name)))
        for code, name in e72dsp.CHAN_NAMES.items():
            if code < 0x95 or code > 0x9d:
                self.assertIn('[0x%02x] = "%s"' % (code, name), lua)

    # ---- e72-replay's checks (no qemu runs: --dry-run) ----
    def replay_env(self, imei=None):
        var = os.path.join(self.tmp, 'var')
        priv = os.path.join(self.tmp, 'private')
        store = os.path.join(var, 'out', 'cell-debug', self.md5)
        os.makedirs(store, exist_ok=True)
        with open(os.path.join(store, 'e72rt'), 'wb') as f:
            f.write(self.binary)
        os.makedirs(priv, exist_ok=True)
        if imei is not None:
            os.makedirs(os.path.join(priv, 'cell'), exist_ok=True)
            with open(os.path.join(priv, 'cell', 'imei'), 'w') as f:
                f.write(imei)
            os.chmod(os.path.join(priv, 'cell', 'imei'), 0o600)
        elif os.path.exists(os.path.join(priv, 'cell', 'imei')):
            os.remove(os.path.join(priv, 'cell', 'imei'))
        return {'E72_VAR': var, 'E72_PRIVATE': priv}

    def test_replay_dry_run(self):
        imei = luhn_complete('00101' + '000000001')
        env = self.replay_env(imei + '\n')
        p = self.run_tool('e72-replay', self.rec, '--dry-run', '--gdb', '4321', '--watch', 'c6836e00:64,0xcb500000:0x100',
                          '--dump', '#5,100.25', '--break', '#7', '--continue', '--quiet', '--env', 'E5RT_PROBES=/x', env=env)
        out = p.stdout + p.stderr
        self.assertNotIn(imei, out)
        for want in ('E5RT_WATCH=c6836e00:64,0xcb500000:0x100', 'E5RT_REPLAY_DUMP=%s:#5,100.25' % os.path.join(self.rec, 'dumps'),
                     'E5RT_REPLAY_BREAK=#7', 'E5RT_REPLAY_CONTINUE=1', 'E5RT_REPLAY_WATCHDOG=0', 'E5RT_QUIET=1',
                     'E5RT_IMEI_FILE=' + os.path.join(env['E72_PRIVATE'], 'cell', 'imei'), 'E5RT_PROBES=/x',
                     '-cpu arm1176 -g 4321', '--replay ' + os.path.join(self.rec, 'rec.e72rr')):
            self.assertIn(want, out)
        self.assertTrue(out.split('env -i ')[1].startswith('E5RT_'))
        gdb = rt(os.path.join(self.rec, 'e72-replay.gdb'))
        for want in ('target remote localhost:4321', 'set arm fallback-mode thumb', 'handle SIGALRM nostop noprint nopass'):
            self.assertIn(want, gdb)
        self.assertFalse(os.path.exists(os.path.join(self.rec, 'dumps')))
        # a time before the first CLK: a note (the replay's virtual time is 0 until that CLK)
        p = self.run_tool('e72-replay', self.rec, '--dry-run', '--break', '0.5,#3', env=env)
        self.assertIn('0.500000 is before the first CLK record', p.stderr)

    def test_replay_refusals(self):
        env = self.replay_env()
        p = self.run_tool('e72-replay', self.rec, '--dry-run', env=env, check=False)
        self.assertEqual(p.returncode, 2)
        self.assertIn('is missing', p.stderr)
        self.assertIn('mkdir -p', p.stderr)
        self.assertFalse(os.path.exists(os.path.join(env['E72_PRIVATE'], 'cell', 'imei')))
        bad = luhn_complete('00101' + '000000001')
        bad = bad[:-1] + str((int(bad[-1]) + 1) % 10)
        for content, why in ((bad, 'Luhn'), (bad[:14], 'not 15 digits'), (bad + '\n\n', 'not 15 digits')):
            env = self.replay_env(content)
            p = self.run_tool('e72-replay', self.rec, '--dry-run', env=env, check=False)
            self.assertEqual(p.returncode, 2, why)
            self.assertIn(why, p.stderr)
            self.assertNotIn(bad[:14], p.stdout + p.stderr)
        good = self.replay_env(luhn_complete('00101' + '000000001'))
        meta = os.path.join(self.rec, 'meta.txt')
        text = rt(meta)
        try:
            wt(meta, text.replace(self.md5, '0' * 32))
            p = self.run_tool('e72-replay', self.rec, '--dry-run', env=good, check=False)
            self.assertEqual(p.returncode, 2)
            self.assertIn('0' * 32, p.stderr)
            stored = os.path.join(good['E72_VAR'], 'out', 'cell-debug', self.md5, 'e72rt')
            p = self.run_tool('e72-replay', self.rec, '--dry-run', '--rt', stored,
                              env=good, check=False)
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertIn('warning', p.stderr)
        finally:
            wt(meta, text)
        data = rb(os.path.join(self.rec, 'rec.e72rr'))
        broken = os.path.join(self.tmp, 'broken')
        os.makedirs(broken, exist_ok=True)
        for n in os.listdir(self.rec):
            if n.endswith('.bin') or n == 'meta.txt':
                shutil.copy(os.path.join(self.rec, n), broken)
        for what, b in (('header', data[:8] + struct.pack('<I', 40) + data[12:]), ('text crc', data[:16] + b'\0\0\0\0' + data[20:])):
            wb(os.path.join(broken, 'rec.e72rr'), b)
            p = self.run_tool('e72-replay', broken, '--dry-run', env=good, check=False)
            self.assertEqual(p.returncode, 2, what)
            self.assertIn('verdict: refused', p.stderr)
        # the observer syntax as the runtime takes it (e72rr.c rp_watches / rp_whens / rp_obs_init)
        for opt, val in (('--watch', 'zz:1'), ('--watch', 'c6800000:5000'), ('--break', '1.2.3'), ('--dump', 'd:#x'),
                         ('--watch', 'c6800000:000100'), ('--watch', '0x' + '0' * 40 + 'c6800000:4'),
                         ('--watch', ','.join('c68%05x:4' % (i * 16) for i in range(17))),
                         ('--break', '1234567890123.5'), ('--break', ','.join('#%d' % i for i in range(65))),
                         ('--dump', '/' + 'd' * 420 + ':#1')):
            p = self.run_tool('e72-replay', self.rec, '--dry-run', opt, val, env=good, check=False)
            self.assertEqual(p.returncode, 2, (opt, val))
            self.assertNotIn('Traceback', p.stderr)
            self.assertNotIn('invalid literal', p.stderr)
        for opt, val, want in (('--watch', 'c6800000:0100', 'E5RT_WATCH=c6800000:0100'),
                               ('--watch', ','.join('c68%05x:4' % (i * 16) for i in range(16)), 'E5RT_WATCH=c6800000:4,'),
                               ('--break', '123456789012.5', 'E5RT_REPLAY_BREAK=123456789012.5'),
                               ('--break', ','.join('#%d' % i for i in range(64)), 'E5RT_REPLAY_BREAK=#0,#1,')):
            p = self.run_tool('e72-replay', self.rec, '--dry-run', opt, val, env=good, check=False)
            self.assertEqual(p.returncode, 0, (opt, val, p.stderr))
            self.assertIn(want, p.stdout + p.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2 if '-v' in sys.argv else 1)
