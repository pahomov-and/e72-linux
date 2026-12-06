#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""e72dsp: the DSP <-> firmware (MDI) messages of the E72 modem firmware, ISI frame helpers, and
the mapping of radio blocks to GSMTAP. Used by e72rec-info and e72rec-pcap.

MDI messages (both directions carry a Phonet-like header; offsets as in the runtime's logs):
  DSP -> firmware (MDI_READ), long form, descriptor type 0x16/0x17: the payload the kernel copied
    into the DSP window: [0..3] buffer tag (big-endian, = d0), [4] 12, [5] 00, [6] 7c, [7] resource,
    [8..9] length (big-endian, counts from [10]), [10] receiver object, [11] sender object, [12]
    sequence, [13] message id, [14..] body.
  DSP -> firmware, short form, type 04: the 16-byte descriptor is the message: its little-endian
    bytes [0] 12, [1] 00, [2] 7c, [3] resource, [4..5] length, [6] robj, [7] sobj, [8] sequence,
    [9] message id, [10..11] 00 04, body = the bytes of d3 (length - 4 of them).
  firmware -> DSP (MDI_WRITE), type 06: the payload [0] 12, [1] 7c, [2] 00, [3] resource, [4..5]
    length, [6] robj, [7] sobj, [8] transaction, [9] message id, [10..] body (no tag); type 04: short,
    as above. Other descriptor types (DSP 09, AP 19) return buffers: no message.
In this module "body" is the message after its 10-byte header: DSP->fw [14] = body[0], fw->DSP
[10] = body[0].

Radio blocks (GSMTAP v2, type UM): what the DSP delivers and the firmware sends is mapped as
derived from the logs and decoded with tshark:
  f0/80 [14] channel code: 50 BCCH, 60 CCCH (PCH/AGCH by message type), 80 SDCCH/8, 70 SACCH/8,
    71 PTCCH/D, 91 PDCH CS-1 (PACCH for MAC payload type 01/10, else PDTCH), 40 SCH (no GSMTAP);
    [16] bit 0 CRC failure, bits 1-3 receive-slot index; [17..19] FN of the last burst (GSMTAP FN =
    FN - 3, PTCCH/D FN - 78); [20..21] ARFCN; [24..46] the 23-octet block.
  fd/80 EGPRS downlink MCS-1..9 (code 0x94 + n): re-packed into the 3GPP 44.060 bit layout.
  fw->DSP f0/1b: SDCCH, SACCH, PACCH (CS-1) and the 4-access-burst Packet Control Ack (code e2);
    fd/01: EGPRS uplink MCS-1..9 (re-packed) and the CS-1 uplink dummy block (code f0).
  RACH: f0/84 (DSP report of an 8-bit access burst: RA, FN) and f0/94 (11-bit EGPRS).
Timeslot: the receive-slot index (DSP [16] bits 1-3, uplink f0/1b [10] bits 0-2) counts from the
base TN in byte [16] of the last f0/02 (channel activation) for that channel, whose [30] and [31]
are the downlink and uplink slot bitmaps relative to it, MSB first (0x80 = the base TN). Checked
against every decoded Packet Downlink/Uplink Assignment, Timeslot Reconfigure and Immediate
Assignment in the logs. BCCH is TN 0.
Uplink FN: f0/1b PACCH blocks and access bursts take the exact FN of their f0/90 confirmation
(matched by the block's first two bytes, 00 04 for access bursts, and the FN for scheduled ones;
f0/90 [14] 01 = sent at the polled FN, 00 = sent on a USF; another status (0f seen once, its FN
field = the requested FN & 0xffff) is noted as "not sent");
an unconfirmed scheduled block rebuilds the FN from [12..13] (FN & 0xffff) and the downlink FN;
SDCCH/SACCH blocks get the first burst of the next uplink block of their sub-channel after the last
downlink FN (uplink = downlink + 15 frames on SDCCH/8 and SACCH/C8); fd/01 the FN of the fd/81
request (0x51/0x41) before it. Uplink ARFCN: the last downlink block of the same channel family.

Privacy: f0/14 (fw->DSP, ciphering start) carries Kc in [12..19]: redact() zeroes it, and every
output path calls it.
"""
import struct

DL, UL = 0, 1                   # DSP -> firmware, firmware -> DSP
HYPERFRAME = 2715648

RES_NAMES = {0xf0: 'GSM', 0xfd: 'GPRS'}
OBJ_NAMES = {0x03: 'GSM L1', 0x25: 'EGPRS data', 0x26: 'EGPRS meas'}
# message names (formats.txt): (direction, resource, message id) -> name; None: seen, meaning unknown
MSG_NAMES = {
    (DL, 0xf0, 0x80): 'radio block', (DL, 0xf0, 0x83): 'RXLEV report', (DL, 0xf0, 0x84): 'RACH sent',
    (DL, 0xf0, 0x85): 'FN report', (DL, 0xf0, 0x88): 'neighbour sync result', (DL, 0xf0, 0x8b): 'power scan',
    (DL, 0xf0, 0x90): 'UL control sent', (DL, 0xf0, 0x94): 'EGPRS RACH sent', (DL, 0xf0, 0xa5): '52-frame report',
    (DL, 0xfd, 0x80): 'EGPRS DL block', (DL, 0xfd, 0x81): 'UL block request', (DL, 0xfd, 0x82): 'TBF event',
    (DL, 0xfd, 0x85): 'EGPRS DL level', (DL, 0xfd, 0x86): 'EGPRS DL quality',
    (UL, 0xf0, 0x02): 'channel activation', (UL, 0xf0, 0x0c): 'RACH request', (UL, 0xf0, 0x0f): 'BA list',
    (UL, 0xf0, 0x11): 'neighbour sync/BCCH read', (UL, 0xf0, 0x14): 'ciphering start', (UL, 0xf0, 0x19): 'EGPRS RACH request',
    (UL, 0xf0, 0x1b): 'UL control block', (UL, 0xf0, 0x1f): 'before TBF', (UL, 0xf0, 0x46): 'before idle/access',
    (UL, 0xfd, 0x01): 'EGPRS UL block',
}
CHAN_NAMES = {0x40: 'SCH', 0x50: 'BCCH', 0x60: 'CCCH', 0x70: 'SACCH', 0x71: 'PTCCH/D', 0x80: 'SDCCH', 0x91: 'PDCH CS-1',
              0xe2: 'access bursts', 0xf0: 'UL dummy CS-1'}
CHAN_NAMES.update({0x94 + n: 'MCS-%d' % n for n in range(1, 10)})
ISI_RES_NAMES = {0x01: 'Call', 0x02: 'SMS', 0x06: 'SS', 0x08: 'SIM auth', 0x09: 'SIM', 0x0a: 'Network',
                 0x10: 'Indication', 0x15: 'MTC', 0x1b: 'Phone info', 0x31: 'GPDS', 0x32: 'GSS', 0x54: 'GPS',
                 0x62: 'EPOC info', 0xb4: 'Radio settings', 0xd9: 'Pipe'}


def be(b):
    return int.from_bytes(b, 'big')


class Msg:
    """one MDI message. form: 'long' (payload), 'short' (in the descriptor), 'nopayload' (a long
    message whose payload a log did not show), 'ctl' (buffer return, no message). raw: the payload
    as recorded (Kc zeroed for f0/14), full: its length when only a part is known (logs)"""
    __slots__ = ('dir', 'd', 'type', 'form', 'raw', 'full', 'res', 'robj', 'sobj', 'seq', 'msg', 'length', 'body',
                 'redacted')

    @property
    def name(self):
        return MSG_NAMES.get((self.dir, self.res, self.msg))

    @property
    def chan(self):
        """the channel code of a radio message (None for others)"""
        b = self.body
        if self.form not in ('long', 'nopayload') or b is None or not b:
            return None
        if self.dir == DL and self.msg == 0x80 and self.res in (0xf0, 0xfd):
            return b[0]
        if self.dir == UL and ((self.res == 0xf0 and self.msg == 0x1b) or (self.res == 0xfd and self.msg == 0x01)) and len(b) > 1:
            return b[1]
        if self.dir == UL and self.res == 0xf0 and self.msg == 0x02 and len(b) > 8:
            return b[8]
        return None

    @property
    def fn(self):
        """the 24-bit FN a message carries (radio blocks: of the last burst), else None"""
        b = self.body
        if b is None:
            return None
        k = (self.dir, self.res, self.msg)
        if k in ((DL, 0xf0, 0x80), (DL, 0xfd, 0x80), (DL, 0xf0, 0x94)) and len(b) >= 6:
            return be(b[3:6])
        if k in ((DL, 0xf0, 0x90), (DL, 0xfd, 0x81), (DL, 0xfd, 0x82), (DL, 0xf0, 0x84), (DL, 0xf0, 0x88),
                 (DL, 0xf0, 0xa5), (DL, 0xf0, 0x85)) and len(b) >= 4:
            return be(b[1:4])
        return None

    @property
    def truncated(self):
        return self.full is not None and self.full > len(self.raw or b'')


def desc_bytes(d):
    return struct.pack('<4I', *[x & 0xffffffff for x in d])


def parse(direction, d, payload=b'', full=None):
    """the message of an MDI_READ (direction DL) or MDI_WRITE (UL) record: its descriptor d (4 words)
    and its payload; Kc is zeroed (redact)"""
    m = Msg()
    m.dir = direction
    m.d = tuple(x & 0xffffffff for x in d)
    m.type = m.d[2] >> 24
    m.raw = bytes(payload)
    m.full = full
    m.res = m.robj = m.sobj = m.seq = m.msg = m.length = None
    m.body = None
    m.redacted = False
    p = m.raw
    if direction == DL and (m.type & 0x1e) == 0x16:
        if len(p) >= 14:
            m.form = 'long'
            m.res, m.length, m.robj, m.sobj, m.seq, m.msg = p[7], be(p[8:10]), p[10], p[11], p[12], p[13]
            m.body = p[14:]
        else:
            m.form = 'nopayload'
            m.length = ((m.d[1] & 0xff) << 8 | (m.d[1] >> 8) & 0xff)
    elif direction == UL and m.type == 0x06:
        q = desc_bytes(m.d)
        if len(p) >= 10:
            m.form = 'long'
            m.res, m.length, m.robj, m.sobj, m.seq, m.msg = p[3], be(p[4:6]), p[6], p[7], p[8], p[9]
            m.body = p[10:]
        else:                   # the header is also in the descriptor (its first 10 bytes)
            m.form = 'nopayload'
            m.res, m.length, m.robj, m.sobj, m.seq, m.msg = q[3], be(q[4:6]), q[6], q[7], q[8], q[9]
            m.body = None
    elif m.type == 0x04:
        q = desc_bytes(m.d)
        m.form = 'short'
        m.res, m.length, m.robj, m.sobj, m.seq, m.msg = q[3], be(q[4:6]), q[6], q[7], q[8], q[9]
        m.body = q[12:12 + max(0, min(4, m.length - 4))]
    else:
        m.form = 'ctl'
    if m.full is None and m.form in ('long', 'nopayload'):     # less payload than its header says (a log)
        n = m.length + (10 if direction == DL else 6)
        if n > len(p):
            m.full = n
    redact(m)
    return m


def redact(m):
    """zero Kc: f0/14 to the DSP carries the algorithm in [10] and Kc in [12..19] (a short form
    would carry key bytes in d3: zeroed as a whole)"""
    if m.dir != UL or m.res != 0xf0 or m.msg != 0x14:
        return m
    if m.form == 'long' and len(m.raw) > 12:
        m.raw = m.raw[:12] + bytes(len(m.raw[12:20])) + m.raw[20:]
        m.body = m.raw[10:]
        m.redacted = True
    elif m.form == 'short':
        m.d = m.d[:3] + (0,)
        m.body = bytes(len(m.body))
        m.redacted = True
    elif m.form == 'nopayload':
        m.redacted = True
    return m


def _named(v, names):
    return '%02x(%s)' % (v, names[v]) if v in names else '%02x' % v


def describe(m):
    """one line: direction, resource, objects (sender>receiver), sequence (DSP) or transaction (firmware),
    message id and name, channel, FN"""
    if m.form == 'ctl':
        what = ('AP buffer done' if m.type in (0x09, 0x19) else 'control') if m.dir == DL else \
            ('DSP buffers returned' if m.type == 0x19 else 'control')
        return '%s ctl type %02x %s: %08x %08x %08x %08x' % ('dsp>fw' if m.dir == DL else 'fw>dsp', m.type, what, *m.d)
    arrow = 'dsp>fw' if m.dir == DL else 'fw>dsp'
    if m.res is None:           # a DSP message whose payload a log did not print (or outside the window)
        return '%s type %02x message, payload not captured (%d bytes): %08x %08x %08x %08x' % (arrow, m.type, m.full or 0, *m.d)
    s = '%s %s %s>%s %s%02x' % (arrow, _named(m.res, RES_NAMES), _named(m.sobj, OBJ_NAMES), _named(m.robj, OBJ_NAMES),
                               '#%02x ' % m.seq if m.dir == DL else 't%02x ' % m.seq, m.msg)
    if m.name:
        s += ' ' + m.name
    if m.form == 'short':
        s += ' (short)'
    b = m.body
    k = (m.dir, m.res, m.msg)
    ch = m.chan
    if ch is not None and k != (UL, 0xf0, 0x02):
        s += ' ' + CHAN_NAMES.get(ch, 'code %02x' % ch)
    if b:
        if k in ((DL, 0xf0, 0x80), (DL, 0xfd, 0x80)) and len(b) >= 8:
            s += ' fn %d slot %d%s arfcn %d' % (be(b[3:6]), (b[2] >> 1) & 7, ' CRC-fail' if b[2] & 1 else '', be(b[6:8]))
            if ch == 0x40 and len(b) >= 14:
                s += ' bsic %d' % (b[10] >> 2)
        elif k == (DL, 0xf0, 0x90) and len(b) >= 6:
            how = 'polled' if b[0] == 1 else 'usf' if b[0] == 0 else 'status %02x' % b[0]
            s += ' %s fn %d first %02x%02x' % (how, be(b[1:4]), b[4], b[5])
        elif k == (DL, 0xfd, 0x81) and len(b) >= 4:
            s += ' mode %02x fn %d' % (b[0], be(b[1:4]))
        elif k in ((DL, 0xfd, 0x82), (DL, 0xf0, 0x88), (DL, 0xf0, 0xa5), (DL, 0xf0, 0x85)) and len(b) >= 4:
            s += ' fn %d' % be(b[1:4])
        elif k == (DL, 0xf0, 0x84) and len(b) >= 4:
            s += ' ra %02x fn %d' % (b[0], be(b[1:4]))
        elif k == (DL, 0xf0, 0x94) and len(b) >= 6:
            s += ' ra11 %03x fn %d' % ((b[1] << 3) | (b[0] & 7), be(b[3:6]))
        elif k == (UL, 0xf0, 0x1b) and len(b) >= 4:
            s += ' slot %d%s fn16 %04x' % (b[0] & 7, ' sacch' if b[0] & 0x10 else '', be(b[2:4])) if b[0] & 8 else \
                ' slot %d%s next' % (b[0] & 7, ' sacch' if b[0] & 0x10 else '')
        elif k == (UL, 0xfd, 0x01) and len(b) >= 2:
            s += ' ps %02x' % b[0]
        elif k == (UL, 0xf0, 0x02) and len(b) >= 22:
            s += ' %s base tn %d sub %d arfcn %d dl %02x ul %02x' % (CHAN_NAMES.get(b[8], 'code %02x' % b[8]), b[6], b[7] & 15,
                                                                    be(b[10:12]), b[20], b[21])
        elif k == (UL, 0xf0, 0x14):
            s += ' algorithm %d, Kc not shown' % b[0]
    full = m.full if m.full is not None else len(m.raw) if m.form == 'long' else None
    if full is not None:
        s += ' (%d bytes%s)' % (full, ', %d shown in the input' % len(m.raw) if m.truncated else '')
    return s


# ---- ISI frames (the runtime's backend side: [media][rdev][sdev][res][len LE16][robj][sobj][tid][msg]...) ----

def isi_describe(direction, frame, size=None):
    """an ISI frame: direction UL = from Linux into the firmware (ISI_READ), DL = to Linux (ISI_WRITE)"""
    size = len(frame) if size is None else size
    arrow = 'linux>fw' if direction == UL else 'fw>linux'
    if len(frame) < 10:
        return 'ISI %s %d bytes' % (arrow, size)
    res = frame[3]
    s = 'ISI %s %s(%02x) dev %02x>%02x obj %02x>%02x t%02x msg %02x' % (arrow, ISI_RES_NAMES.get(res, 'res'), res, frame[2], frame[1],
                                                                       frame[7], frame[6], frame[8], frame[9])
    if frame[9] == 0xf0 and len(frame) > 10:
        s += '/%02x' % frame[10]
    return s + ' len %d' % size


def isi_sll(direction, frame, full=None):
    """an ISI frame as LINKTYPE_LINUX_SLL (protocol 0x00f5, ARPHRD_PHONET): the media byte becomes
    the link address, the length big-endian (what Linux shows on phonet0); (data, original length)"""
    if len(frame) < 6:
        return None
    size = full if full is not None else len(frame)
    pkttype = 0 if direction == DL else 4         # to the host / sent by the host
    hdr = struct.pack('>HHH8sH', pkttype, 820, 1, bytes([frame[0]]) + bytes(7), 0x00f5)
    # the Phonet length is 16 bits (frames of at most 65541 bytes); a larger size (a damaged record
    # or log line) is clamped, the pcapng original length keeps the claimed size
    body = bytes(frame[1:4]) + struct.pack('>H', min(max(size - 6, 0), 0xffff)) + bytes(frame[6:])
    return hdr + body, 16 + size - 1


# ---- EGPRS: the DSP's byte-aligned blocks -> the 3GPP 44.060 bit layout ----

MCS_DATA = {0x95: 22, 0x96: 28, 0x97: 37, 0x98: 44, 0x99: 56, 0x9a: 74, 0x9b: 56, 0x9c: 68, 0x9d: 74}
DL_LEN = {0x95: 27, 0x96: 33, 0x97: 42, 0x98: 49, 0x99: 60, 0x9a: 78, 0x9b: 118, 0x9c: 142, 0x9d: 154}
UL_LEN = {0x95: 27, 0x96: 33, 0x97: 42, 0x98: 49, 0x99: 61, 0x9a: 79, 0x9b: 119, 0x9c: 143, 0x9d: 155}


def _pack(hdr, hdr_bits, units, total):
    """the first hdr_bits of hdr unchanged, then per data unit two flag bits and the octets, LSB first"""
    out = bytearray(total)
    for i in range(hdr_bits):
        if (hdr[i // 8] >> (i % 8)) & 1:
            out[i // 8] |= 1 << (i % 8)
    pos = hdr_bits
    for b1, b2, data in units:
        for v, n in ((b1, 1), (b2, 1)):
            if v:
                out[pos // 8] |= 1 << (pos % 8)
            pos += n
        for o in data:
            for i in range(8):
                if (o >> i) & 1:
                    out[(pos + i) // 8] |= 1 << ((pos + i) % 8)
            pos += 8
    return bytes(out)


def egprs_dl(code, blk):
    """an EGPRS downlink block (fd/80 [24..]) re-packed: header type 3 (MCS-1..4) 31 bits, type 2
    (MCS-5/6) 28 bits, type 1 (MCS-7..9) 40 bits + two data units; per unit E then FBI"""
    n = MCS_DATA[code]
    blk = bytes(blk).ljust(10 + 2 * n, b'\0')
    if code <= 0x98:
        units = [((blk[5] >> 6) & 1, (blk[5] >> 7) & 1, blk[6:6 + n])]
        return _pack(blk[0:4], 31, units, DL_LEN[code])
    if code <= 0x9a:
        units = [((blk[7] >> 6) & 1, (blk[7] >> 7) & 1, blk[8:8 + n])]
        return _pack(blk[0:4], 28, units, DL_LEN[code])
    units = [((blk[7] >> 6) & 1, (blk[7] >> 7) & 1, blk[8:8 + n]),
             ((blk[9 + n] >> 6) & 1, (blk[9 + n] >> 7) & 1, blk[10 + n:10 + 2 * n])]
    return _pack(blk[0:5], 40, units, DL_LEN[code])


def egprs_ul(code, blk):
    """an EGPRS uplink block (fd/01 [12..]) re-packed: header type 3 31 bits, type 2 37 bits, type 1
    46 bits; per unit E then TI"""
    n = MCS_DATA[code]
    blk = bytes(blk).ljust(10 + 2 * n, b'\0')
    if code <= 0x98:
        units = [((blk[5] >> 6) & 1, (blk[5] >> 7) & 1, blk[6:6 + n])]
        return _pack(blk[0:4], 31, units, UL_LEN[code])
    if code <= 0x9a:
        units = [((blk[7] >> 6) & 1, (blk[7] >> 7) & 1, blk[8:8 + n])]
        return _pack(blk[0:6], 37, units, UL_LEN[code])
    units = [((blk[7] >> 6) & 1, (blk[7] >> 7) & 1, blk[8:8 + n]),
             ((blk[9 + n] >> 6) & 1, (blk[9 + n] >> 7) & 1, blk[10 + n:10 + 2 * n])]
    return _pack(blk[0:6], 46, units, UL_LEN[code])


def egprs_need(direction, code):
    """bytes of the DSP block the re-packing reads (egprs_dl/egprs_ul: the same layout both ways):
    header type 3 (MCS-1..4) 6 + N, type 2 (MCS-5/6) 8 + N, type 1 (MCS-7..9) two units, 10 + 2N"""
    n = MCS_DATA[code]
    if code <= 0x98:
        return 6 + n
    if code <= 0x9a:
        return 8 + n
    return 10 + 2 * n


# ---- GSMTAP mapping ----

# GSMTAP UM sub-types
G_BCCH, G_CCCH, G_RACH, G_AGCH, G_PCH, G_SDCCH8, G_PACCH, G_PDTCH, G_PTCCH, G_ACCH = 1, 2, 3, 4, 5, 8, 11, 13, 14, 0x80
G_NAMES = {G_BCCH: 'BCCH', G_CCCH: 'CCCH', G_RACH: 'RACH', G_AGCH: 'AGCH', G_PCH: 'PCH', G_SDCCH8: 'SDCCH/8',
           G_SDCCH8 | G_ACCH: 'SACCH/8', G_PACCH: 'PACCH', G_PDTCH: 'PDTCH', G_PTCCH: 'PTCCH'}


class Gsmtap:
    __slots__ = ('sub', 'tn', 'arfcn', 'uplink', 'fn', 'sub_slot', 'payload', 'notes', 't', 'src')

    def __init__(self, sub, tn, arfcn, uplink, fn, payload, sub_slot=0, notes=(), t=None, src=None):
        self.sub, self.tn, self.arfcn, self.uplink, self.fn, self.payload = sub, tn & 7, arfcn or 0, uplink, fn % HYPERFRAME, payload
        self.sub_slot, self.notes, self.t, self.src = sub_slot, list(notes), t, src

    def header(self):
        a = (self.arfcn & 0x3fff) | (0x4000 if self.uplink else 0)
        return struct.pack('>BBBBHbbIBBBB', 2, 4, 1, self.tn, a, 0, 0, self.fn, self.sub, 0, self.sub_slot, 0)


def _next_fn(after, mod, target):
    """the first FN > after with FN % mod == target"""
    f = after + 1
    return f + (target - f) % mod


class RadioMapper:
    """turns MDI messages into GSMTAP radio blocks. feed(msg, t, src) returns (radio, packets): radio
    = the message is a radio block or a RACH report (exported as GSMTAP, not as a DSP message);
    packets = GSMTAP blocks ready now (an uplink PACCH block waits for its f0/90 confirmation, at most
    hold us of virtual time; flush(t) gives those that waited longer, end() the rest). Packets carry
    .t (the time to stamp: the confirmation's for confirmed uplink blocks) and .src (the caller's)."""

    def __init__(self, hold=1000000):
        self.cfg = {}           # 'pdch' / 'ded' / 'ccch' -> f0/02 body (the last one for that channel)
        self.arfcn = {}         # channel family -> the ARFCN of its last downlink block
        self.dl_fn = None       # the last downlink FN (last burst)
        self.ul_fn = None       # FN of the last fd/81 uplink block request (0x51/0x41)
        self.pending = []       # [t, Gsmtap, first2, fn16 or None]
        self.hold = hold
        self.stats = {}
        self.ready = []

    def _note(self, key):
        self.stats[key] = self.stats.get(key, 0) + 1

    def _base(self, fam):
        c = self.cfg.get(fam)
        return None if c is None else c[6] & 7

    def tn(self, fam, idx):
        """absolute TN: the base TN of the last f0/02 for the channel + the DSP's slot index"""
        base = self._base(fam)
        if base is None:
            self._note('tn: no f0/02 seen, the slot index used')
            return idx & 7
        return (base + idx) & 7

    def _feed(self, m, t, src):
        out = []
        if m.form not in ('long', 'short') or m.body is None:
            return False, out
        b = m.body
        k = (m.dir, m.res, m.msg)
        if k == (UL, 0xf0, 0x02) and len(b) >= 22:
            fam = 'pdch' if 0x91 <= b[8] <= 0x9d else 'ded' if b[8] in (0x80, 0x70) else 'ccch' if b[8] == 0x60 else None
            if fam:
                self.cfg[fam] = b
            return False, out
        if k == (DL, 0xf0, 0x80) and len(b) >= 10:
            return self._dl_block(b, t, src)
        if k == (DL, 0xfd, 0x80) and len(b) >= 10 and b[0] in MCS_DATA:
            return self._dl_egprs(b, t, src)
        if k == (DL, 0xf0, 0x90) and len(b) >= 6:
            self._confirm(b, t)
            return False, out
        if k == (DL, 0xfd, 0x81) and len(b) >= 4:
            if b[0] in (0x51, 0x41):
                self.ul_fn = be(b[1:4])
            return False, out
        if k == (DL, 0xf0, 0x84) and len(b) >= 4:   # 8-bit access burst sent: RA, FN
            fn = be(b[1:4])
            out.append(Gsmtap(G_RACH, 0, self.arfcn.get('ccch'), True, fn, bytes([b[0]]), t=t, src=src))
            self._note('RACH')
            return True, out
        if k == (DL, 0xf0, 0x94) and len(b) >= 6:   # 11-bit EGPRS access burst sent: [RA11 >> 3, RA11 & 7]
            out.append(Gsmtap(G_RACH, 0, self.arfcn.get('ccch'), True, be(b[3:6]), bytes([b[1], b[0] & 7]),
                              notes=['11-bit RACH (tshark shows the first byte as an 8-bit request)'], t=t, src=src))
            self._note('RACH 11-bit')
            return True, out
        if k == (UL, 0xf0, 0x1b) and len(b) >= 4:
            return self._ul_control(b, t, src, m)
        if k == (UL, 0xfd, 0x01) and len(b) >= 2:
            return self._ul_data(b, t, src, m)
        return False, out

    def _dl_block(self, b, t, src):
        ch, flags, fn, arfcn = b[0], b[2], be(b[3:6]), be(b[6:8])
        blk = bytes(b[10:33])
        notes = []
        if len(blk) < 23:
            notes.append('block cut in the input (%d of 23 octets)' % len(blk))
            blk = blk.ljust(23, b'\0')
        if flags & 1:
            notes.append('DSP: CRC failed')
        idx = (flags >> 1) & 7
        if ch == 0x40 or ch not in (0x50, 0x60, 0x70, 0x71, 0x80, 0x91):
            return False, []    # SCH and unknown codes: DSP messages, not radio blocks
        self.dl_fn = fn
        ss = 0
        if ch == 0x50:
            sub, tn = G_BCCH, 0
        elif ch == 0x60:
            mt = blk[2]
            sub = G_PCH if mt in (0x21, 0x22, 0x24) else G_AGCH if mt in (0x3f, 0x39, 0x3a) else G_CCCH
            base = self._base('ccch')
            tn = base if base is not None else 0
            self.arfcn['ccch'] = arfcn
        elif ch in (0x80, 0x70):
            tn = self.tn('ded', idx)
            self.arfcn['ded'] = arfcn
            if ch == 0x80:
                sub = G_SDCCH8
                x = fn % 51
                ss = (x - 3) // 4 if 3 <= x <= 31 and (x - 3) % 4 == 0 else self._sub()
            else:
                sub = G_SDCCH8 | G_ACCH
                x = fn % 102
                ss = (x - 35) // 4 if 35 <= x <= 47 else 4 + (x - 86) // 4 if 86 <= x <= 98 else self._sub()
        else:
            tn = self.tn('pdch', idx)
            self.arfcn['pdch'] = arfcn
            if ch == 0x71:
                sub = G_PTCCH
            else:
                sub = G_PACCH if (blk[0] >> 6) in (1, 2) else G_PDTCH
        g = Gsmtap(sub, tn, arfcn, False, fn - (78 if ch == 0x71 else 3), blk, sub_slot=ss, notes=notes, t=t, src=src)
        self._note('DL ' + G_NAMES.get(sub, str(sub)))
        return True, [g]

    def _sub(self):
        c = self.cfg.get('ded')
        return 0 if c is None else c[7] & 15

    def _dl_egprs(self, b, t, src):
        code, flags, fn, arfcn = b[0], b[2], be(b[3:6]), be(b[6:8])
        blk = b[10:]
        notes = []
        need = egprs_need(DL, code)
        if len(blk) < need:
            notes.append('block cut in the input (%d of %d bytes): zero-padded' % (len(blk), need))
        if flags & 1:
            notes.append('DSP: data block 1 CRC failed')
        if code >= 0x9b and flags & 0x10:
            notes.append('DSP: data block 2 CRC failed or absent')
        self.dl_fn = fn
        self.arfcn['pdch'] = arfcn
        g = Gsmtap(G_PDTCH, self.tn('pdch', (flags >> 1) & 7), arfcn, False, fn - 3, egprs_dl(code, blk), notes=notes, t=t, src=src)
        self._note('DL EGPRS ' + CHAN_NAMES[code])
        return True, [g]

    def _ul_fn16(self, fn16):
        """a 24-bit FN from FN & 0xffff and the last downlink FN (the uplink block lies ahead of it)"""
        ref = self.dl_fn
        if ref is None:
            return fn16
        best = None
        for c in ((ref & ~0xffff) - 0x10000 + fn16, (ref & ~0xffff) + fn16, (ref & ~0xffff) + 0x10000 + fn16):
            if best is None or abs(c - ref - 26) < abs(best - ref - 26):
                best = c
        return best % HYPERFRAME

    def _ul_control(self, b, t, src, m):
        flags, ch = b[0], b[1]
        fn16 = be(b[2:4]) if flags & 8 else None
        if ch in (0x80, 0x70):
            blk = bytes(b[4:27]).ljust(23, b'\0')
            sub = self._sub()
            ref = self.dl_fn
            if ref is None:
                fn = 0
                note = 'FN unknown (no downlink FN yet)'
            elif ch == 0x80:    # SDCCH/8 uplink sub-channel n: frames 15 + 4n .. 18 + 4n of the 51-multiframe
                fn = _next_fn(ref, 51, 15 + 4 * sub)
                note = 'FN: the next SDCCH/8 uplink block after the downlink FN'
            else:               # SACCH/C8: downlink position + 15 frames in the 102-frame cycle
                fn = _next_fn(ref, 102, (32 + 4 * (sub % 4) + 51 * (sub // 4) + 15) % 102)
                note = 'FN: the next SACCH/C8 uplink block after the downlink FN'
            g = Gsmtap(G_SDCCH8 | (G_ACCH if ch == 0x70 else 0), self.tn('ded', flags & 7), self.arfcn.get('ded'), True,
                       fn, blk, sub_slot=sub, notes=[note], t=t, src=src)
            self._note('UL ' + G_NAMES[g.sub])
            return True, [g]
        if ch == 0x91:
            blk = bytes(b[4:27]).ljust(23, b'\0')
            first2 = blk[0:2]
        elif ch == 0xe2:        # Packet Control Ack as 4 access bursts: RA11 left-aligned in 2 octets
            if len(b) < 6:
                return False, []
            blk = bytes([b[4], (b[5] & 7) << 5])
            first2 = b'\x00\x04'
        else:
            return False, []
        g = Gsmtap(G_PACCH, self.tn('pdch', flags & 7), self.arfcn.get('pdch'), True, 0, blk, t=t, src=src)
        if fn16 is not None:
            g.fn = self._ul_fn16(fn16)
        self.pending.append([t, g, first2, fn16])
        return True, []

    def _confirm(self, b, t):
        status, fn, first2 = b[0], be(b[1:4]), bytes(b[4:6])
        for i, (_, g, f2, fn16) in enumerate(self.pending):
            if f2 == first2 and (fn16 is None or fn16 == fn & 0xffff):
                del self.pending[i]
                g.t = t
                if status in (0, 1):
                    g.fn = fn
                    g.notes.append('FN from the f0/90 confirmation (%s)' % ('polled' if status == 1 else 'usf'))
                    self._note('UL PACCH confirmed')
                else:           # seen once: status 0f, its FN field the requested FN & 0xffff only
                    if fn16 is None:
                        g.fn = self.dl_fn or 0
                    g.notes.append('f0/90 status %02x: the DSP reports it not sent; FN as requested' % status)
                    self._note('UL PACCH not sent (f0/90 status)')
                self.ready.append(g)
                return
        self._note('f0/90 without a pending block')

    def _ul_data(self, b, t, src, m):
        code = b[1]             # b[0]: the puncturing scheme per data block
        blk = b[2:]
        notes = []
        if code in MCS_DATA:
            need = egprs_need(UL, code)
            if len(blk) < need:
                notes.append('block cut in the input (%d of %d bytes): zero-padded' % (len(blk), need))
            payload = egprs_ul(code, blk)
        elif code == 0xf0:
            payload = bytes(blk[0:23]).ljust(23, b'\0')
        else:
            return False, []
        c = self.cfg.get('pdch')
        ul = c[21] if c is not None else 0
        idx = next((k for k in range(8) if ul & (0x80 >> k)), 0)
        fn = self.ul_fn if self.ul_fn is not None else (self.dl_fn or 0)
        notes.append('FN of the fd/81 request' if self.ul_fn is not None else 'FN: the last downlink FN (no fd/81 yet)')
        g = Gsmtap(G_PDTCH, self.tn('pdch', idx), self.arfcn.get('pdch'), True, fn, payload, notes=notes, t=t, src=src)
        self._note('UL ' + ('EGPRS ' + CHAN_NAMES[code] if code in MCS_DATA else 'dummy'))
        return True, [g]

    def tn_of(self, m):
        """the absolute TN of a radio message (as exported), None for other messages"""
        if m.form not in ('long', 'short') or not m.body:
            return None
        b = m.body
        k = (m.dir, m.res, m.msg)
        if k == (DL, 0xf0, 0x80) and len(b) >= 3:
            idx = (b[2] >> 1) & 7
            if b[0] == 0x50:
                return 0
            if b[0] == 0x60:
                base = self._base('ccch')
                return base if base is not None else 0
            if b[0] in (0x80, 0x70):
                return self.tn('ded', idx)
            if b[0] in (0x71, 0x91):
                return self.tn('pdch', idx)
            return None
        if k == (DL, 0xfd, 0x80) and len(b) >= 3 and b[0] in MCS_DATA:
            return self.tn('pdch', (b[2] >> 1) & 7)
        if k == (UL, 0xf0, 0x1b) and len(b) >= 2:
            if b[1] in (0x80, 0x70):
                return self.tn('ded', b[0] & 7)
            if b[1] in (0x91, 0xe2):
                return self.tn('pdch', b[0] & 7)
            return None
        if k == (UL, 0xfd, 0x01):
            c = self.cfg.get('pdch')
            ul = c[21] if c is not None else 0
            return self.tn('pdch', next((i for i in range(8) if ul & (0x80 >> i)), 0))
        if k in ((DL, 0xf0, 0x84), (DL, 0xf0, 0x94)):
            return 0
        return None

    def feed(self, m, t, src=None):
        """one message at virtual time t: (radio, [Gsmtap ready now, confirmed uplink blocks included])"""
        self.ready = []
        radio, out = self._feed(m, t, src)
        return radio, out + self.ready

    def flush(self, t):
        """uplink PACCH blocks that waited for a confirmation longer than hold"""
        out = []
        keep = []
        for e in self.pending:
            if t is None or t - e[0] > self.hold:
                g = e[1]
                if e[3] is None:
                    g.fn = self.dl_fn or 0
                    g.notes.append('no f0/90 confirmation: FN = the downlink FN when it was sent')
                else:
                    g.notes.append('no f0/90 confirmation: FN from [12..13] and the downlink FN')
                self._note('UL PACCH unconfirmed')
                out.append(g)
            else:
                keep.append(e)
        self.pending = keep
        return out

    def end(self):
        return self.flush(None)
