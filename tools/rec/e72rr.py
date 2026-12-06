#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""e72rr: read (and write) e72rt flight recordings, format version 1, and e72rt logs.

The format is defined by linux/e5-cell/sim/e72rr.h of the e72rt runtime (rapuyama-linux fork, branch e72; cell/0016);
this module follows it to the letter and refuses any other version. In short:

  header (little-endian): char[6] "E72RR1", u16 version, u32 header size (= offset of the first
    record), u32 flags (bit 0: fake devices), u32 CRC-32 of the binary's __executable_start..etext,
    u32 its size, u32 glibc stack guard, u32 checkpoint interval, u64 CLOCK_MONOTONIC ns at start,
    u64 CLOCK_REALTIME ns at start, u32 ring size, u32 0; then (string = u16 length + bytes) argv,
    every E5RT_* variable ("NAME=value"), the image files {name, u32 size, u32 CRC-32},
    /proc/cpu/alignment at start, uname.
  records, back to back: u8 kind | 0x80 (SAME), u8 site, then (not SAME) the kind's fields as
    unsigned LEB128 varints, then for payload kinds as many payload bytes as the last field says.
    SAME: no fields, no payload; the fields are those of the last full record at the same site,
    which must be of the same kind. A full record with a payload (n > 0) clears that site's
    reference, any other full record sets it. Values wrap at 64 bits; a varint has at most 10 bytes.
  A file may end inside a record (power loss): every complete record before is valid.

Counting follows the replayer (e72rr.c), so the numbers match its DIVERGENCE reports and the
observer syntax "#<n>": a record's index is its 0-based position in the file; its iteration is the
number of ITER records up to and including it; its virtual time is the value of the last CLK record
up to and including it, in us of the phone's CLOCK_MONOTONIC (seconds since boot, the time base of
every e72rt log line). Records before the first CLK get the recording's start time.

Privacy: a recording holds SIM card bytes, full radio and ISI payloads and Kc (f0/14 to the DSP).
Nothing in this module prints payload bytes or SIM FIFO values; e72dsp.redact() zeroes Kc for
callers that show payloads. The IMEI is never in a recording (only the E5RT_IMEI_FILE path).
"""
import errno as _errno
import mmap
import os
import re
import signal as _signal
import struct
import zlib

MAGIC = b'E72RR1'
VERSION = 1
HEADER_FIXED = 56
HEADER_MAX = 1 << 16            # the replayer's header buffer (rr_hdr)
PAYLOAD_MAX = 64 << 20          # the replayer's bound for a payload length (RR_PAYLOAD_MAX)
MASK64 = (1 << 64) - 1
MASK32 = 0xffffffff
WINDOW = 0xcb500000             # DSP window (MDI_READ payloads land at d3 - 0x140000 in it)
WINDOW_SIZE = 0x80000
DATA_VA, DATA_SIZE, DATA_PA = 0xc6800000, 0x280000, 0x17d50000   # E72 firmware data (MDI_WRITE payloads)

# kinds: number -> (name, field names); a payload kind's last field ("n") is the payload length
KINDS = {
    1: ('CLK', ('dz',)),
    2: ('POLL', ('nfds', 'ret', 'errno', 'revents0', 'revents1', 'revents2')),
    3: ('MDI_STATUS', ('ret', 'errno', 'version', 'ap', 'dsp', 'rx', 'tx', 'event')),
    4: ('MDI_READ', ('ret', 'errno', 'd0', 'd1', 'd2', 'd3', 'n')),
    5: ('MDI_WRITE', ('d0', 'd1', 'd2', 'd3', 'ret', 'errno', 'n')),
    6: ('MDI_DSP_GET', ('offset', 'size', 'ret', 'errno', 'n')),
    7: ('MDI_DSP_PUT', ('offset', 'size', 'crc', 'ret', 'errno')),
    8: ('POOL2_PREAD', ('offset', 'size', 'ret', 'errno', 'n')),
    9: ('MDI_BUFFERS', ('mode', 'ret', 'errno', 'n')),
    10: ('RAMDRIVES', ('ret', 'errno', 'n')),
    11: ('ISI_READ', ('ret', 'errno', 'n')),
    12: ('ISI_WRITE', ('size', 'ret', 'errno', 'n')),
    13: ('SIM_READ', ('ret', 'errno', 'value')),
    14: ('SIM_IOCTL', ('cmd', 'a0', 'a1', 'a2', 'a3', 'ret', 'errno', 'value')),
    15: ('SIM_MMIO', ('pc', 'offset', 'size', 'write', 'value_in', 'ret', 'errno', 'value_out')),
    16: ('OPEN', ('ret', 'errno')),
    17: ('ITER', ()),
    18: ('CKPT', ('crc',)),
    19: ('END', ('reason', 'detail', 'iterations', 'stalls', 'n')),
}
(CLK, POLL, MDI_STATUS, MDI_READ, MDI_WRITE, MDI_DSP_GET, MDI_DSP_PUT, POOL2_PREAD, MDI_BUFFERS, RAMDRIVES,
 ISI_READ, ISI_WRITE, SIM_READ, SIM_IOCTL, SIM_MMIO, OPEN, ITER, CKPT, END) = range(1, 20)
KIND_NUM = {v[0]: k for k, v in KINDS.items()}
PAYLOAD_KINDS = frozenset((MDI_READ, MDI_WRITE, MDI_DSP_GET, POOL2_PREAD, MDI_BUFFERS, RAMDRIVES, ISI_READ, ISI_WRITE, END))
# index of the zigzag "ret" field per kind (errno follows it); None: no result
RET_FIELD = {POLL: 1, MDI_STATUS: 0, MDI_READ: 0, MDI_WRITE: 4, MDI_DSP_GET: 2, MDI_DSP_PUT: 3, POOL2_PREAD: 2,
             MDI_BUFFERS: 1, RAMDRIVES: 0, ISI_READ: 0, ISI_WRITE: 1, SIM_READ: 0, SIM_IOCTL: 5, SIM_MMIO: 5, OPEN: 0}

# call sites (enum e72rr_site): number -> (enum name without RR_S_, the short name the replay prints)
SITES = {
    1: ('CLK_HAL_WAIT', 'hal-wait'), 2: ('CLK_HAL_SERVICE', 'hal-service'), 3: ('CLK_HAL_FIRED', 'hal-fired'),
    4: ('CLK_HAL_CREATE', 'hal-create'), 5: ('CLK_HAL_REMAINING', 'hal-remaining'), 6: ('CLK_DELAY', 'delay'),
    7: ('CLK_DELAY_FIRST', 'delay-first'), 8: ('CLK_DELAY_END', 'delay-end'), 9: ('CLK_SIM_TRACE', 'sim-trace'),
    10: ('CLK_SIM_EVENT', 'sim-event'), 11: ('CLK_SIM_DIAG', 'sim-diag'), 12: ('CLK_OS_REMAINING', 'os-remaining'),
    13: ('CLK_OS_CANCEL', 'os-cancel'), 14: ('CLK_OS_CREATE', 'os-create'), 15: ('CLK_OS_NEXT', 'os-next'),
    16: ('CLK_OS_ELAPSED', 'os-elapsed'), 17: ('CLK_OS_REBASE', 'os-rebase'), 18: ('CLK_OS_ATTACH', 'os-attach'),
    19: ('CLK_OS_SERVICE', 'os-service'), 20: ('CLK_OS_SELFTEST', 'os-selftest'), 21: ('ITER_SERVE', 'serve'),
    22: ('ITER_LIVE', 'live'), 23: ('POLL_SERVE', 'serve'), 24: ('POLL_LIVE', 'live'), 25: ('OPEN_SIM', 'sim'),
    26: ('OPEN_MDI', 'mdi'), 27: ('OPEN_BACKEND', 'backend'), 28: ('OPEN_POOL2', 'pool2'), 29: ('MDI_BUFFERS', 'setup'),
    30: ('MDI_STATUS_SETUP', 'setup'), 31: ('MDI_STATUS_PUMP', 'pump'), 32: ('MDI_STATUS_END', 'end'),
    33: ('MDI_READ', 'pump'), 34: ('MDI_WRITE', 'forward'), 35: ('DSP_GET', 'invalidate'),
    36: ('DSP_GET_TAGS', 'dealloc-tags'), 37: ('DSP_PUT', 'ul-tb'), 38: ('POOL2', 'invalidate'),
    39: ('RAMDRIVES', 'live'), 40: ('ISI_READ', 'serve'), 41: ('ISI_WRITE', 'drain'), 42: ('SIM_PROBE', 'probe'),
    43: ('SIM_READ', 'service'), 44: ('SIM_TRAP', 'trap'), 45: ('REG_TRACE', 'trace'), 46: ('REG_RX_BATCH', 'rx-batch'),
    47: ('REG_DIAG', 'diag'), 48: ('PMIC_READ', 'pmic-read'), 49: ('PMIC_WRITE', 'pmic-write'),
    50: ('PMIC_GAZOO_MASK', 'gazoo-mask'), 51: ('PMIC_GAZOO_PENDING', 'gazoo-pending'), 52: ('ADC', 'adc'),
    53: ('IRQ', 'irq'), 54: ('IRQ_REENABLE', 'irq-reenable'), 55: ('END', 'end'),
}
SITE_NUM = {v[0]: k for k, v in SITES.items()}
NSITES = 56                     # RR_SITES
S_ITER_SERVE, S_ITER_LIVE, S_END = 21, 22, 55

END_REASON = {1: 'main returned', 2: 'exit', 3: 'signal'}
END_EXIT = {1: 'KASUMI patch or batch', 120: 'firmware assert', 121: 'firmware reset', 122: 'SIM fatal',
            123: 'OS timer or MDI ring panic', 124: 'SBIF', 125: 'firmware entry nesting',
            143: 'SIGTERM with E5RT_POOL_DUMP', -1: 'exit() elsewhere'}
SIM_CMD = {0: 'REG', 1: 'PMIC', 2: 'IRQ', 3: 'ADC'}
SIM_FIFO = range(0x20, 0x28)    # SIM controller FIFO registers: card bytes, never shown


class FormatError(Exception):
    """not a recording, another format version, or a damaged header (the replay refuses: exit 2)"""


def zz(v):
    return ((v << 1) ^ (v >> 63)) & MASK64


def unzz(u):
    return (u >> 1) ^ -(u & 1)


def varint(v):
    v &= MASK64
    out = bytearray()
    while v >= 0x80:
        out.append((v & 0x7f) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def crc32(data, crc=0):
    return zlib.crc32(data, crc) & MASK32


def swab16(v):
    return ((v & 0xff) << 8) | ((v >> 8) & 0xff)


def strerror(e):
    try:
        return os.strerror(e)
    except (ValueError, OverflowError):
        return 'errno %d' % e


def errno_name(e):
    return _errno.errorcode.get(e, str(e))


def signal_name(n):
    try:
        return _signal.Signals(n).name
    except ValueError:
        return 'signal %d' % n


def fmt_time(us):
    """virtual time in the common base: seconds with us"""
    if us is None:
        return '-'
    return '%d.%06d' % divmod(us, 1000000)


def parse_when(text):
    """'<seconds>[.<fraction>]' (us resolution) -> ('t', us); '#<n>' -> ('#', n); the syntax of the
    observers' rp_when (e72rr.c): fewer than 24 characters, at most 12 integer digits and 6 decimals
    for a time, 1..18 digits for a record index"""
    text = text.strip()
    if len(text) >= 24:
        raise ValueError('"%s": a time or #record of at most 23 characters' % text)
    if text.startswith('#'):
        if not re.fullmatch(r'#\d{1,18}', text):
            raise ValueError('record index "%s": #<n> with a decimal n of 1..18 digits' % text)
        return ('#', int(text[1:]))
    m = re.fullmatch(r'(\d{1,12})(?:\.(\d{0,6}))?', text)
    if not m:
        raise ValueError('time "%s": seconds in the phone\'s CLOCK_MONOTONIC base, e.g. 1234.567 (at most 12 integer '
                         'digits and 6 decimals), or #<record>' % text)
    return ('t', int(m.group(1)) * 1000000 + int((m.group(2) or '').ljust(6, '0') or 0))


class Header:
    """the recording header, every field"""
    __slots__ = ('magic', 'version', 'size', 'flags', 'text_crc', 'text_size', 'guard', 'ckpt_every', 'mono_ns',
                 'real_ns', 'ring', 'reserved', 'argv', 'env', 'images', 'align', 'uname', 'tail')

    @property
    def fake(self):
        return bool(self.flags & 1)

    @property
    def start_us(self):
        return self.mono_ns // 1000

    def env_dict(self):
        d = {}
        for e in self.env:
            k, _, v = e.partition('=')
            d[k] = v
        return d

    def realtime(self, vt_us):
        """CLOCK_REALTIME (s since the epoch) of a virtual time: realtime at start + (vt - monotonic at start)"""
        return (self.real_ns // 1000 + vt_us - self.mono_ns // 1000) / 1e6


def parse_header(buf, name='recording'):
    """the header of a recording in buf (bytes-like, at least the header); FormatError when the
    replay would refuse it ("not an e72rt recording", version, short or damaged header)"""
    if len(buf) < HEADER_FIXED or bytes(buf[0:6]) != MAGIC:
        raise FormatError('%s: not an e72rt recording' % name)
    h = Header()
    h.magic = MAGIC
    (h.version, h.size, h.flags, h.text_crc, h.text_size, h.guard, h.ckpt_every, h.mono_ns, h.real_ns, h.ring,
     h.reserved) = struct.unpack_from('<HIIIIIIQQII', buf, 6)
    if h.size < HEADER_FIXED or h.size > HEADER_MAX:
        raise FormatError('%s: not an e72rt recording (header size %d)' % (name, h.size))
    if h.version != VERSION:
        raise FormatError('%s: format version %d, this tool reads %d' % (name, h.version, VERSION))
    if len(buf) < h.size:
        raise FormatError('%s: short header (%d of %d bytes)' % (name, len(buf), h.size))
    p = HEADER_FIXED
    end = h.size

    def take(n):
        nonlocal p
        if p + n > end:
            raise FormatError('%s: damaged header' % name)
        v = bytes(buf[p:p + n])
        p += n
        return v

    def u16():
        return struct.unpack('<H', take(2))[0]

    def u32():
        return struct.unpack('<I', take(4))[0]

    def string():
        return take(u16()).decode('utf-8', 'replace')

    h.argv = [string() for _ in range(u16())]
    h.env = [string() for _ in range(u16())]
    h.images = []
    for _ in range(u16()):
        h.images.append((string(), u32(), u32()))
    h.align = string()
    h.uname = string()
    h.tail = end - p            # bytes the replayer skips (none in version 1)
    if len(h.argv) < 4:
        raise FormatError('%s: damaged header (argc %d)' % (name, len(h.argv)))
    return h


class Record:
    """one record. f: the fields (a SAME record carries its reference's); n/poff: payload length
    and file offset; iter: iteration; vt: virtual time in us; status: the MDI_STATUS struct after
    an MDI_STATUS record {version, ap, dsp, rx, tx, event}"""
    __slots__ = ('index', 'offset', 'size', 'kind', 'site', 'same', 'f', 'n', 'poff', 'iter', 'vt', 'status', 'src',
                 'full', 'line')

    @property
    def name(self):
        return KINDS[self.kind][0]

    @property
    def site_name(self):
        return SITES.get(self.site, ('?', '?'))[1]

    @property
    def ret(self):
        i = RET_FIELD.get(self.kind)
        return None if i is None else unzz(self.f[i])

    @property
    def err(self):
        i = RET_FIELD.get(self.kind)
        return 0 if i is None else self.f[i + 1]

    @property
    def value(self):            # CLK: its value in us
        return self.vt

    @property
    def payload(self):
        return self.src.payload(self) if self.n else b''

    def field(self, name):
        return self.f[KINDS[self.kind][1].index(name)]

    def describe(self):
        return describe(self)


def describe(r):
    """a record as the replay's divergence report shows it (fields only: no payload bytes, no
    checksums of them, SIM FIFO values masked)"""
    f = r.f
    k = r.kind
    s = '%s %d/%s' % (KINDS[k][0], r.site, SITES.get(r.site, ('?', '?'))[1])
    ret = None
    if k == CLK:
        s += ' %s s' % fmt_time(r.vt)
    elif k == POLL:
        ret = unzz(f[1])
        s += ' nfds %d ret %d revents %x %x %x' % (f[0], ret, f[3], f[4], f[5])
    elif k == MDI_STATUS:
        ret = unzz(f[0])
        s += ' ret %d' % ret
        if not ret and r.status:
            s += ' version %d ap %08x dsp %08x rx %d tx %d event %d' % tuple(r.status)
    elif k == MDI_READ:
        ret = unzz(f[0])
        s += ' ret %d' % ret
        if ret == 16:
            s += ' d %08x %08x %08x %08x payload %d' % (f[2], f[3], f[4], f[5], r.n)
    elif k == MDI_WRITE:
        ret = unzz(f[4])
        s += ' d %08x %08x %08x %08x payload %d ret %d' % (f[0], f[1], f[2], f[3], r.n, ret)
    elif k in (MDI_DSP_GET, POOL2_PREAD):
        ret = unzz(f[2])
        s += ' offset %05x size %d ret %d' % (f[0], f[1], ret)
    elif k == MDI_DSP_PUT:      # the CRC of the uplink block is compared, not shown
        ret = unzz(f[3])
        s += ' offset %05x size %d ret %d' % (f[0], f[1], ret)
    elif k == MDI_BUFFERS:
        ret = unzz(f[1])
        s += ' mode %d ret %d snapshot %d' % (f[0], ret, r.n)
    elif k in (RAMDRIVES, ISI_READ):
        ret = unzz(f[0])
        s += ' ret %d bytes %d' % (ret, r.n)
    elif k == ISI_WRITE:
        ret = unzz(f[1])
        s += ' size %d ret %d' % (f[0], ret)
    elif k == SIM_READ:
        ret = unzz(f[0])
        s += ' ret %d mask %x' % (ret, f[2])
    elif k == SIM_IOCTL:
        ret = unzz(f[5])
        s += ' ' + SIM_CMD.get(f[0], '?')
        if f[0] == 0 and f[1] in SIM_FIFO:
            s += ' %s %02x/%d value (fifo)' % ('W' if f[4] else 'R', f[1], f[2])
        elif f[0] == 0:
            s += ' %s %02x/%d value %08x' % ('W' if f[4] else 'R', f[1], f[2], f[3] if f[4] else f[7])
        elif f[0] == 1:
            s += ' %s %d.%02x value %04x' % ('W' if f[4] else 'R', f[1], f[2], f[3] if f[4] else f[7])
        elif f[0] == 2:
            s += ' %02x %s' % (f[1], 'on' if f[2] else 'off')
        else:
            s += ' channel %d value %d' % (f[1], f[7])
        s += ' ret %d' % ret
    elif k == SIM_MMIO:
        ret = unzz(f[5])
        s += ' pc %08x %s %02x/%d' % (f[0], 'W' if f[3] else 'R', f[1], f[2])
        s += ' value (fifo)' if f[1] in SIM_FIFO else ' value %08x' % (f[4] if f[3] else f[7])
        s += ' ret %d' % ret
    elif k == OPEN:
        ret = unzz(f[0])
        s += ' ret %d' % ret
    elif k == CKPT:
        s += ' crc %08x' % f[0]
    elif k == END:
        s += ' %s %d after %d iterations' % (END_REASON.get(f[0], '?'), unzz(f[1]), f[2])
    if ret is not None and ret < 0:
        s += ' (%s)' % strerror(r.err)
    return s


def end_text(r):
    """an END record in words: reason, detail, iterations, stalls"""
    f = r.f
    detail = unzz(f[1])
    if f[0] == 2:
        what = 'exit %d (%s)' % (detail, END_EXIT.get(detail, 'exit status'))
    elif f[0] == 3:
        what = 'signal %d (%s%s)' % (detail, signal_name(detail), ', the watchdog' if detail == 14 else '')
    elif f[0] == 1:
        what = 'main returned %d' % detail
    else:
        what = 'reason %d detail %d' % (f[0], detail)
    return '%s after %d iterations, %d ring stall%s' % (what, f[2], f[3], '' if f[3] == 1 else 's')


def end_async(r):
    """an END from outside the firmware's path (a stop by SIGTERM/INT/HUP/QUIT, the watchdog's
    SIGALRM, exit 143): the replay ends with "the recording ends here" (rr_async in e72rr.c)"""
    reason, d = r.f[0], unzz(r.f[1])
    return (reason == 3 and d in (14, 15, 2, 1, 3)) or (reason == 2 and d == 143)


class Reader:
    """a recording: Reader(path) with path = a recording dir (rec.e72rr) or a .e72rr file, or
    Reader(bytes). .header, .records() (a generator, streaming over an mmap of the file). After a
    complete pass: .count records, .iterations, .same, .bytes (records only), .first_clk/.last_clk
    (us), .end (the END record or None), .truncated (None or the file offset of a record cut by the
    end of the file), .partial (None, or (index, offset, kind, site, n, bytes there) when that cut
    record's fields are complete and only its payload is cut: the replay takes such a record, so
    its count is .replay_count = .count + 1), .error (None or (index, offset, why) of a corrupt
    record: the replay stops there with a divergence), .kinds (Counter of (kind, site) -> [count,
    bytes, same])."""

    def __init__(self, src, name=None):
        self._file = None
        self._map = None
        if isinstance(src, (bytes, bytearray, memoryview)):
            self.path = name or '<bytes>'
            self.buf = src
        else:
            path = str(src)
            if os.path.isdir(path):
                path = os.path.join(path, 'rec.e72rr')
            self.path = path
            self._file = open(path, 'rb')
            size = os.fstat(self._file.fileno()).st_size
            if size:
                self._map = mmap.mmap(self._file.fileno(), size, access=mmap.ACCESS_READ)
                self.buf = self._map
            else:
                self.buf = b''
        self.header = parse_header(self.buf, name or self.path)
        self.complete = False

    def close(self):
        if self._map is not None:
            self._map.close()
            self._map = None
        if self._file is not None:
            self._file.close()
            self._file = None

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    def __del__(self):
        try:
            self.close()
        except (AttributeError, ValueError, BufferError):
            pass

    def payload(self, r):
        return bytes(self.buf[r.poff:r.poff + r.n])

    def records(self, stats=False):
        """yields every complete record in file order. stats=True also counts per kind and site
        (self.kinds). The pass ends at the end of the file, a record cut short, or a corrupt record."""
        b = self.buf
        end = len(b)
        p = self.header.size
        start_us = self.header.start_us
        idx = 0
        it = 0
        clk = 0
        vt = start_us
        first_clk = last_clk = None
        st = [0, 0, 0, 0, 0, 0]
        ref = [None] * NSITES       # per site: (kind, fields) of the last full record without payload
        same_n = 0
        nbytes = 0
        endrec = None
        kinds = {} if stats else None
        self.truncated = None
        self.partial = None
        self.error = None
        self.complete = False
        nf_of = [len(KINDS[k][1]) if k in KINDS else 0 for k in range(20)]
        pl_of = [k in PAYLOAD_KINDS for k in range(20)]
        while p < end:
            if p + 2 > end:
                self.truncated = p
                break
            k = b[p]
            s = b[p + 1]
            kind = k & 0x7f
            same = k & 0x80
            if not 1 <= kind <= 19 or not 1 <= s < NSITES:
                self.error = (idx, p, 'unknown kind %d or site %d' % (kind, s))
                break
            q = p + 2
            n = 0
            if same:
                r0 = ref[s]
                if r0 is None or r0[0] != kind:
                    self.error = (idx, p, 'SAME %s at site %d without a reference of that kind' % (KINDS[kind][0], s))
                    break
                f = r0[1]
            else:
                nf = nf_of[kind]
                fl = []
                cut = False
                bad = False
                for _ in range(nf):
                    if q >= end:
                        cut = True
                        break
                    c = b[q]
                    q += 1
                    if c < 0x80:
                        fl.append(c)
                        continue
                    v = c & 0x7f
                    sh = 7
                    while True:
                        if q >= end:
                            cut = True
                            break
                        c = b[q]
                        q += 1
                        v |= (c & 0x7f) << sh
                        if c < 0x80:
                            break
                        sh += 7
                        if sh > 63:     # a 10th byte with its continuation bit: corrupt (rp_varint)
                            bad = True
                            break
                    if cut or bad:
                        break
                    fl.append(v & MASK64)
                if cut:
                    self.truncated = p
                    break
                if bad:
                    self.error = (idx, p, 'a varint longer than 10 bytes')
                    break
                f = tuple(fl)
                if pl_of[kind]:
                    n = f[-1]
                    if n > PAYLOAD_MAX:
                        self.error = (idx, p, 'payload length %d' % n)
                        break
                ref[s] = None if n else (kind, f)
            if q + n > end:
                self.truncated = p
                # its fields decoded: the replay takes it (rp_decode needs no payload bytes) and
                # stops at its payload ("end of the recording (inside a record)")
                self.partial = (idx, p, kind, s, n, end - q)
                break
            if kind == ITER:
                it += 1
            elif kind == CLK:
                clk = (clk + unzz(f[0])) & MASK64
                vt = clk
                if first_clk is None:
                    first_clk = clk
                last_clk = clk
            r = Record()
            r.index = idx
            r.offset = p
            r.size = q + n - p
            r.kind = kind
            r.site = s
            r.same = bool(same)
            r.f = f
            r.n = n
            r.poff = q
            r.iter = it
            r.vt = vt
            r.src = self
            r.full = None
            r.line = None
            if kind == MDI_STATUS:
                if f[0] == 0:
                    for i in range(6):
                        st[i] = (st[i] + unzz(f[2 + i])) & MASK32
                r.status = tuple(st)
            else:
                r.status = None
            if kind == END:
                endrec = r
            if same:
                same_n += 1
            nbytes += r.size
            if kinds is not None:
                e = kinds.get((kind, s))
                if e is None:
                    kinds[(kind, s)] = [1, r.size, 1 if same else 0]
                else:
                    e[0] += 1
                    e[1] += r.size
                    if same:
                        e[2] += 1
            p = q + n
            idx += 1
            # exposed while iterating too (a consumer that stops early sees the counts so far)
            self.count = idx
            self.iterations = it
            yield r
        self.count = idx
        self.iterations = it
        self.same = same_n
        self.bytes = nbytes
        self.first_clk = first_clk
        self.last_clk = last_clk
        self.end = endrec
        self.kinds = kinds
        self.complete = self.error is None

    @property
    def replay_count(self):
        """the record count of the replay's closing line: a record cut inside its payload counts"""
        return self.count + (1 if self.partial else 0)

    def count_text(self):
        """'records N, iterations M' as the replay's closing line counts them"""
        t = 'records %d, iterations %d' % (self.replay_count, self.iterations)
        if self.partial:
            t += ' (%d complete + record #%d cut inside its payload)' % (self.count, self.partial[0])
        return t


def open_recording(path):
    """a Reader for a recording dir (rec.e72rr) or file"""
    return Reader(path)


def recording_file(path):
    return os.path.join(path, 'rec.e72rr') if os.path.isdir(path) else path


def is_recording(path):
    try:
        with open(recording_file(path), 'rb') as f:
            return f.read(6) == MAGIC
    except OSError:
        return False


def read_meta(path):
    """meta.txt of a recording dir (the boot script's, or e72-replay --fake's) as a dict of its
    "key: value" lines (repeated keys: a list) plus 'lines'; {} without one"""
    d = path if os.path.isdir(path) else os.path.dirname(os.path.abspath(path))
    meta = {}
    try:
        with open(os.path.join(d, 'meta.txt'), errors='replace') as f:
            lines = f.read().splitlines()
    except OSError:
        return meta
    meta['lines'] = lines
    for line in lines:
        k, sep, v = line.partition(':')
        if not sep:
            continue
        k = k.strip()
        v = v.strip()
        if k in meta:
            if not isinstance(meta[k], list):
                meta[k] = [meta[k]]
            meta[k].append(v)
        else:
            meta[k] = v
    return meta


def meta_md5(meta):
    v = meta.get('e72rt md5')
    if isinstance(v, list):
        v = v[0]
    m = re.fullmatch(r'[0-9a-f]{32}', v or '')
    return m.group(0) if m else None


# E5RT_* settings whose values are switches (flags, numbers, firmware addresses, resource lists):
# shown; every other value (paths, E5RT_PEER_RX card bytes, anything new) as <hidden>, like the boot
# script's meta.txt (e72-mobile-boot.sh rec_env)
_SHOWN = re.compile(r'E5RT_(REC|QUIET|FIFO|[A-Z0-9]+_TRACE|[A-Z0-9]+_TRACE_OFF|[TR]X_DUMP|DUMP_RES|INV_LOG|PERIPH_WATCH|NO_[A-Z0-9_]+'
                    r'|OS_CLOCK|DSP_DIRECT|MEAS_FILTER|REC_FAKEDEV|REPLAY_CONTINUE|REPLAY_WATCHDOG)$')


def shown_env(entry):
    k, _, v = entry.partition('=')
    if _SHOWN.match(k) and '/' not in v:
        return entry
    return k + '=<hidden>'


# ---- writer: synthetic recordings (tests, logs turned into recordings) ----

class Writer:
    """writes a recording the way the recorder does (the same SAME rule, CLK and MDI_STATUS delta
    coding, ITER/CKPT pattern, END). Header values are free (synthetic)."""

    def __init__(self, f, argv=('e72rt', 'img', '--mdi', '/dev/rapuyama-mdi', '--backend', '/dev/rapuyama-isi'),
                 env=(), images=(), flags=0, text_crc=0, text_size=0, guard=0, ckpt_every=128, mono_ns=0,
                 real_ns=0, ring=4 << 20, align='', uname='Linux 6.12.0 #1 armv6l'):
        self.f = f
        h = bytearray(MAGIC)
        h += struct.pack('<HIIIIIIQQII', VERSION, 0, flags, text_crc, text_size, guard, ckpt_every, mono_ns, real_ns, ring, 0)

        def s(x):
            x = x.encode() if isinstance(x, str) else bytes(x)
            return struct.pack('<H', len(x)) + x
        h += struct.pack('<H', len(argv)) + b''.join(s(a) for a in argv)
        h += struct.pack('<H', len(env)) + b''.join(s(e) for e in env)
        h += struct.pack('<H', len(images))
        for name, size, crc in images:
            h += s(name) + struct.pack('<II', size, crc)
        h += s(align) + s(uname)
        struct.pack_into('<I', h, 8, len(h))
        f.write(bytes(h))
        self.header_size = len(h)
        self.ckpt_every = ckpt_every
        self.last = [None] * NSITES
        self.clk_prev = 0
        self.st = [0] * 6
        self.records = self.same = self.bytes = self.iters = 0

    def rec(self, kind, site, fields=(), payload=b''):
        """one record; fields as values (the caller zigzags signed ones: zz()); a payload kind's
        last field is set to len(payload)"""
        fields = list(fields)
        if kind in PAYLOAD_KINDS:
            fields[-1] = len(payload)
        if len(fields) != len(KINDS[kind][1]):
            raise ValueError('%s takes %d fields' % (KINDS[kind][0], len(KINDS[kind][1])))
        fields = tuple(v & MASK64 for v in fields)
        pn = len(payload) if kind in PAYLOAD_KINDS else 0
        if not pn and kind < ITER and self.last[site] == (kind, fields):
            data = bytes((kind | 0x80, site))
            self.same += 1
        else:
            data = bytes((kind, site)) + b''.join(varint(v) for v in fields) + bytes(payload)
            self.last[site] = None if pn else (kind, fields)
        self.f.write(data)
        self.records += 1
        self.bytes += len(data)

    def clk(self, site, us):
        self.rec(CLK, site, (zz(us - self.clk_prev),))
        self.clk_prev = us

    def iter(self, site=S_ITER_SERVE, checkpoint=0):
        self.iters += 1
        self.rec(ITER, site)
        if self.iters == 1 or not self.iters % self.ckpt_every:
            self.rec(CKPT, site, (checkpoint,))

    def status(self, site, ret=0, err=0, st=None):
        if ret == 0:
            d = [zz((((st[i] - self.st[i]) & MASK32) ^ 0x80000000) - 0x80000000) for i in range(6)]
            self.st = list(st)
        else:
            d = [0] * 6
        self.rec(MDI_STATUS, site, [zz(ret), err] + d)

    def end(self, reason=1, detail=0, stalls=0, align=b''):
        self.rec(END, S_END, (reason, zz(detail), self.iters, stalls, 0), align)


# ---- e72rt logs (the runtime's stdout): DSP/ISI traffic as records ----

_LOG_RE = re.compile(r'(?:(mdi) (rx|tx) ([0-9a-f]{8}) ([0-9a-f]{8}) ([0-9a-f]{8}) ([0-9a-f]{8})'
                     r'|(rxfull|txfull) (\d+) (\d+):((?: [0-9a-f]{2})*)'
                     r'|host (rx|tx) \((\d+)\):((?: [0-9a-f]{2})*)'
                     r'|(txptr|ultb|mdi txp|periph) (\d+) )')


# the largest lengths a log line can carry: an MDI payload is a 16-bit length + 10 (rx) or + 6 (tx),
# a Phonet frame a 16-bit length + 6; the time stamps are ms since the phone's boot
LOG_RX_MAX = 0xffff + 10
LOG_TX_MAX = 0xffff + 6
LOG_ISI_MAX = 0xffff + 6
LOG_MS_MAX = 10 ** 12


class LogReader:
    """the DSP and ISI traffic of an e72rt log as records (kinds MDI_READ, MDI_WRITE, ISI_READ,
    ISI_WRITE), for the exporter's log mode and for turning a log into a recording.

    What the runtime prints (e5rt-sim.c): "mdi rx d0 d1 d2 d3" for every descriptor from the DSP and
    "mdi tx ..." for every one published to it (both only without E5RT_QUIET); "rxfull <ms> <len>:"
    with the first 64 bytes of a type 0x16/0x17 payload = the MDI_READ payload (E5RT_RX_DUMP, the
    line follows its "mdi rx"); "txfull <ms> <size>:" with up to 1024 bytes of a type-06 payload =
    the MDI_WRITE payload (E5RT_TX_DUMP, not resource 3b, printed before its "mdi tx"); "host tx (n):"
    / "host rx (n):" the first 48 bytes of a frame from / to Linux (ISI_READ / ISI_WRITE). Records get
    .vt = the last printed ms (us), .line = the log line, .full = the full payload length when the
    line shows less (.n = bytes known), .index/.iter = None. A line of one of these forms with an
    impossible length or time (a damaged log) is skipped and counted in .garbage (its line numbers
    in .garbage_lines, at most 10)."""

    def __init__(self, path):
        self.path = path
        self.header = None
        self.garbage = 0
        self.garbage_lines = []

    def payload(self, r):
        return r._p

    def records(self, stats=False):
        ms = 0
        pending_rx = None       # (line, ms, d) of an "mdi rx" type 16/17 whose rxfull may follow
        pending_tx = None       # (line, ms, bytes, size) of a txfull whose "mdi tx" may follow
        self.count = 0
        self.garbage = 0
        self.garbage_lines = []

        def plausible(m):
            """False for a matched line whose length or time cannot come from the runtime"""
            if m.group(7):
                return int(m.group(8)) <= LOG_MS_MAX and \
                    int(m.group(9)) <= (LOG_RX_MAX if m.group(7) == 'rxfull' else LOG_TX_MAX)
            if m.group(11):
                return int(m.group(12)) <= LOG_ISI_MAX
            if m.group(14):
                return int(m.group(15)) <= LOG_MS_MAX
            return True

        def mk(kind, line, t_ms, d=None, payload=b'', full=None, ret=None, size=None):
            r = _LogRecord()
            r.index = None
            r.iter = None
            r.offset = None
            r.line = line
            r.vt = t_ms * 1000
            r.kind = kind
            r.same = False
            r.status = None
            r.src = self
            r._p = bytes(payload)
            r.n = len(payload)
            r.poff = 0
            r.size = 0
            r.full = full if full is not None and full > r.n else None
            if kind == MDI_READ:
                r.site = 33
                r.f = (zz(16), 0) + tuple(d) + (r.n,)
            elif kind == MDI_WRITE:
                r.site = 34
                r.f = tuple(d) + (zz(16), 0, r.n)
            elif kind == ISI_READ:
                r.site = 40
                r.f = (zz(ret), 0, r.n)
            else:
                r.site = 41
                r.f = (size, zz(size), 0, r.n)
            self.count += 1
            return r

        def flush_rx():
            nonlocal pending_rx
            if not pending_rx:
                return []
            line, t, d = pending_rx
            pending_rx = None
            # its payload line is missing (no E5RT_RX_DUMP, E5RT_DUMP_RES, the line budget): n = 0
            return [mk(MDI_READ, line, t, d, full=swab16(d[1] & 0xffff) + 10)]

        def flush_tx():
            nonlocal pending_tx
            if not pending_tx:
                return []
            line, t, data, size = pending_tx
            pending_tx = None
            # no "mdi tx" line for it (E5RT_QUIET, or the publish failed): the descriptor from the payload
            w = data[0:12].ljust(12, b'\0')
            d = (struct.unpack_from('<I', w, 0)[0], struct.unpack_from('<I', w, 4)[0],
                 0x06000000 | struct.unpack_from('<H', w, 8)[0], 0)
            return [mk(MDI_WRITE, line, t, d, data, full=size)]

        with open(self.path, errors='replace') as fh:     # lines before the first time stamp: its time
            for text in fh:
                m = _LOG_RE.match(text)
                if m and (m.group(8) or m.group(15)) and plausible(m):
                    ms = int(m.group(8) or m.group(15))
                    break
        with open(self.path, errors='replace') as fh:
            for ln, text in enumerate(fh, 1):
                m = _LOG_RE.match(text)
                if not m:
                    continue
                if not plausible(m):
                    self.garbage += 1
                    if len(self.garbage_lines) < 10:
                        self.garbage_lines.append(ln)
                    continue
                out = []
                if m.group(1):                          # mdi rx / mdi tx
                    d = tuple(int(m.group(i), 16) for i in range(3, 7))
                    out += flush_rx()
                    if m.group(2) == 'rx':
                        out += flush_tx()
                        if ((d[2] >> 24) & 0x1e) == 0x16:
                            pending_rx = (ln, ms, d)
                        else:
                            out.append(mk(MDI_READ, ln, ms, d))
                    elif pending_tx and (d[2] >> 24) == 6 and swab16(d[1] & 0xffff) + 6 == pending_tx[3] and \
                            struct.pack('<I', d[0]) == pending_tx[2][0:4]:
                        line, t, data, size = pending_tx
                        pending_tx = None
                        out.append(mk(MDI_WRITE, line, t, d, data, full=size))
                    else:
                        out += flush_tx()
                        # a publish without its payload line (resource 3b, no E5RT_TX_DUMP): n = 0
                        out.append(mk(MDI_WRITE, ln, ms, d, full=swab16(d[1] & 0xffff) + 6 if (d[2] >> 24) == 6 else None))
                elif m.group(7):                        # rxfull / txfull
                    ms = int(m.group(8))
                    size = int(m.group(9))
                    data = bytes.fromhex(m.group(10).replace(' ', ''))
                    out += flush_tx()
                    if m.group(7) == 'rxfull':
                        if pending_rx and swab16(pending_rx[2][1] & 0xffff) + 10 == size and \
                                data[0:4] == struct.pack('>I', pending_rx[2][0]):
                            d = pending_rx[2]
                            pending_rx = None
                        else:
                            out += flush_rx()
                            # no "mdi rx" line (E5RT_QUIET): the descriptor rebuilt, its d3 unknown (0)
                            d = (struct.unpack('>I', data[0:4].ljust(4, b'\0'))[0], swab16(max(size - 10, 0) & 0xffff), 0x16000000, 0)
                        out.append(mk(MDI_READ, ln, ms, d, data, full=size))
                    else:
                        out += flush_rx()
                        pending_tx = (ln, ms, data, size)
                elif m.group(11):                       # host tx / host rx: ISI frames
                    size = int(m.group(12))
                    data = bytes.fromhex(m.group(13).replace(' ', ''))
                    out += flush_rx() + flush_tx()
                    if m.group(11) == 'tx':             # "host tx": a frame from Linux into the firmware
                        out.append(mk(ISI_READ, ln, ms, payload=data, ret=size, full=size))
                    else:
                        out.append(mk(ISI_WRITE, ln, ms, payload=data, size=size, full=size))
                else:                                   # other lines with a time stamp (ms)
                    ms = int(m.group(15))
                    if m.group(14) != 'txptr':          # txptr lines sit between a txfull and its mdi tx
                        out += flush_rx()
                for r in out:
                    yield r
        for r in flush_rx() + flush_tx():
            yield r
        self.complete = True


class _LogRecord(Record):
    __slots__ = ('_p',)


def log_to_recording(log, out, flags=0):
    """an e72rt log's DSP and ISI traffic (LogReader) as a synthetic recording into the binary file
    out: a CLK record (site hal-service) wherever the time changes, then the records as logged
    (payloads as far as the log shows them); header times 0, so recording and log time stamps agree.
    Returns the Writer (its counts)."""
    w = Writer(out, flags=flags, uname='(converted from an e72rt log)')
    t = None
    for r in LogReader(log).records():
        if r.vt != t:
            w.clk(2, r.vt)
            t = r.vt
        w.rec(r.kind, r.site, r.f, r.payload)
    w.end()
    return w
