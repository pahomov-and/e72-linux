-- SPDX-License-Identifier: MIT
-- e72-dsp.lua: Wireshark/tshark dissector for the DSP <-> firmware (MDI) messages of the Nokia E72
-- modem firmware, as e72rec-pcap writes them on its "dsp" interface (LINKTYPE_USER0 = 147).
--
--   tshark -X lua_script:e72-dsp.lua -r rec.pcapng -Y e72dsp
--   (or copy it into ~/.local/lib/wireshark/plugins/ for Wireshark)
--
-- Packet layout (e72rec-pcap): u8 version (1), u8 direction (0 DSP -> firmware, 1 firmware -> DSP),
-- u8 descriptor type (d2 >> 24), u8 flags (1 payload cut in the log, 2 Kc zeroed), 16 bytes the MDI
-- descriptor d0..d3 (little-endian words, as in memory), u32 record index, u32 iteration (big-endian,
-- 0xffffffff = none, e.g. from a log), then the payload as recorded:
--   DSP -> firmware, type 0x16/0x17: [0..3] buffer tag, [4] 12, [5] 00, [6] 7c, [7] resource,
--     [8..9] length, [10] receiver object, [11] sender object, [12] sequence, [13] message id, body
--   firmware -> DSP, type 06: [0] 12, [1] 7c, [2] 00, [3] resource, [4..5] length, [6] robj,
--     [7] sobj, [8] transaction, [9] message id, body
--   type 04 (short, both directions): no payload; the descriptor's bytes are the message:
--     [3] resource, [4..5] length, [6] robj, [7] sobj, [8] sequence, [9] message id, body = d3 bytes
--   other types (DSP 09, AP 19): buffer returns, no message
-- Names and layouts: e72dsp.py next to this file (keep the tables in step).

local p = Proto("e72dsp", "E72 DSP message")

local DIR = { [0] = "DSP -> firmware", [1] = "firmware -> DSP" }
local TYPES = { [0x04] = "short message", [0x06] = "message to the DSP", [0x09] = "buffer return",
	[0x16] = "message from the DSP", [0x17] = "message from the DSP", [0x19] = "buffer return" }
local RES = { [0xf0] = "GSM", [0xfd] = "GPRS" }
local OBJ = { [0x03] = "GSM L1", [0x25] = "EGPRS data", [0x26] = "EGPRS meas" }
local CHAN = { [0x40] = "SCH", [0x50] = "BCCH", [0x60] = "CCCH", [0x70] = "SACCH", [0x71] = "PTCCH/D",
	[0x80] = "SDCCH", [0x91] = "PDCH CS-1", [0xe2] = "access bursts", [0xf0] = "UL dummy CS-1" }
for n = 1, 9 do CHAN[0x94 + n] = "MCS-" .. n end
-- [direction][resource][message id] = name
local NAMES = {
	[0] = {
		[0xf0] = { [0x80] = "radio block", [0x83] = "RXLEV report", [0x84] = "RACH sent", [0x85] = "FN report",
			[0x88] = "neighbour sync result", [0x8b] = "power scan", [0x90] = "UL control sent",
			[0x94] = "EGPRS RACH sent", [0xa5] = "52-frame report" },
		[0xfd] = { [0x80] = "EGPRS DL block", [0x81] = "UL block request", [0x82] = "TBF event",
			[0x85] = "EGPRS DL level", [0x86] = "EGPRS DL quality" },
	},
	[1] = {
		[0xf0] = { [0x02] = "channel activation", [0x0c] = "RACH request", [0x0f] = "BA list",
			[0x11] = "neighbour sync/BCCH read", [0x14] = "ciphering start", [0x19] = "EGPRS RACH request",
			[0x1b] = "UL control block", [0x1f] = "before TBF", [0x46] = "before idle/access" },
		[0xfd] = { [0x01] = "EGPRS UL block" },
	},
}

local f = p.fields
f.version = ProtoField.uint8("e72dsp.version", "Version")
f.dir = ProtoField.uint8("e72dsp.dir", "Direction", base.DEC, DIR)
f.type = ProtoField.uint8("e72dsp.type", "Descriptor type", base.HEX, TYPES)
f.flags = ProtoField.uint8("e72dsp.flags", "Flags", base.HEX)
f.cut = ProtoField.bool("e72dsp.flags.cut", "Payload cut in the log", 8, nil, 0x01)
f.kc = ProtoField.bool("e72dsp.flags.kc", "Kc zeroed", 8, nil, 0x02)
f.d0 = ProtoField.uint32("e72dsp.d0", "d0", base.HEX)
f.d1 = ProtoField.uint32("e72dsp.d1", "d1", base.HEX)
f.d2 = ProtoField.uint32("e72dsp.d2", "d2", base.HEX)
f.d3 = ProtoField.uint32("e72dsp.d3", "d3", base.HEX)
f.record = ProtoField.uint32("e72dsp.record", "Record (#index)", base.DEC)
f.iter = ProtoField.uint32("e72dsp.iter", "Iteration", base.DEC)
f.tag = ProtoField.uint32("e72dsp.tag", "Buffer tag", base.HEX)
f.res = ProtoField.uint8("e72dsp.res", "Resource", base.HEX, RES)
f.len = ProtoField.uint16("e72dsp.len", "Length", base.DEC)
f.robj = ProtoField.uint8("e72dsp.robj", "Receiver object", base.HEX, OBJ)
f.sobj = ProtoField.uint8("e72dsp.sobj", "Sender object", base.HEX, OBJ)
f.seq = ProtoField.uint8("e72dsp.seq", "Sequence/transaction", base.HEX)
f.msg = ProtoField.uint8("e72dsp.msg", "Message id", base.HEX)
f.name = ProtoField.string("e72dsp.name", "Message")
f.chan = ProtoField.uint8("e72dsp.chan", "Channel code", base.HEX, CHAN)
f.fn = ProtoField.uint32("e72dsp.fn", "FN", base.DEC)
f.body = ProtoField.bytes("e72dsp.body", "Body")
f.payload = ProtoField.bytes("e72dsp.payload", "Raw payload")

local function hex2(v) return string.format("%02x", v) end

function p.dissector(tvb, pinfo, tree)
	if tvb:len() < 28 then return 0 end
	pinfo.cols.protocol = "E72-DSP"
	local t = tree:add(p, tvb(), "E72 DSP message")
	local dir = tvb(1, 1):uint()
	local typ = tvb(2, 1):uint()
	t:add(f.version, tvb(0, 1))
	t:add(f.dir, tvb(1, 1))
	t:add(f.type, tvb(2, 1))
	local fl = t:add(f.flags, tvb(3, 1))
	fl:add(f.cut, tvb(3, 1))
	fl:add(f.kc, tvb(3, 1))
	local desc = tvb(4, 16)
	t:add_le(f.d0, tvb(4, 4))
	t:add_le(f.d1, tvb(8, 4))
	t:add_le(f.d2, tvb(12, 4))
	t:add_le(f.d3, tvb(16, 4))
	if tvb(20, 4):uint() ~= 0xffffffff then t:add(f.record, tvb(20, 4)) end
	if tvb(24, 4):uint() ~= 0xffffffff then t:add(f.iter, tvb(24, 4)) end
	local arrow = dir == 0 and "dsp>fw" or "fw>dsp"
	-- the message header and body: from the payload (long forms) or the descriptor (short form)
	local m, h, b
	local plen = tvb:len() - 28
	if dir == 0 and (typ == 0x16 or typ == 0x17) and plen >= 14 then
		m = tvb(28, plen)
		t:add(f.tag, tvb(28, 4))
		h = 32
	elseif dir == 1 and typ == 0x06 and plen >= 10 then
		m = tvb(28, plen)
		h = 28
	elseif typ == 0x04 then
		h = 4
	else
		local what = dir == 0 and ((typ == 0x09 or typ == 0x19) and "AP buffer done" or "control")
			or (typ == 0x19 and "DSP buffers returned" or "control")
		pinfo.cols.info = string.format("%s %s (type %s) d %08x %08x %08x %08x", arrow, what, hex2(typ),
			tvb(4, 4):le_uint(), tvb(8, 4):le_uint(), tvb(12, 4):le_uint(), tvb(16, 4):le_uint())
		if plen > 0 then t:add(f.payload, tvb(28, plen)) end
		return tvb:len()
	end
	local res = tvb(h + 3, 1):uint()
	local len = tvb(h + 4, 2):uint()
	local robj = tvb(h + 6, 1):uint()
	local sobj = tvb(h + 7, 1):uint()
	local msg = tvb(h + 9, 1):uint()
	t:add(f.res, tvb(h + 3, 1))
	t:add(f.len, tvb(h + 4, 2))
	t:add(f.robj, tvb(h + 6, 1))
	t:add(f.sobj, tvb(h + 7, 1))
	t:add(f.seq, tvb(h + 8, 1))
	t:add(f.msg, tvb(h + 9, 1))
	local name = NAMES[dir] and NAMES[dir][res] and NAMES[dir][res][msg]
	t:add(f.name, name or "?")
	-- the body: after the 10-byte header; short form: the bytes of d3
	local body
	if h == 4 then
		local n = math.max(0, math.min(4, len - 4))
		if n > 0 then body = tvb(16, n) end
	elseif tvb:len() > h + 10 then
		body = tvb(h + 10, tvb:len() - h - 10)
	end
	local info = string.format("%s %s %s>%s %s", arrow, hex2(res), hex2(sobj), hex2(robj), hex2(msg))
	if name then info = info .. " " .. name end
	if body then
		local bl = body:len()
		local chan
		if dir == 0 and msg == 0x80 and (res == 0xf0 or res == 0xfd) then
			chan = body(0, 1)
			if bl >= 6 then t:add(f.fn, body(3, 3)) ; info = info .. " fn " .. body(3, 3):uint() end
		elseif dir == 1 and ((res == 0xf0 and msg == 0x1b) or (res == 0xfd and msg == 0x01)) and bl > 1 then
			chan = body(1, 1)
		elseif dir == 1 and res == 0xf0 and msg == 0x02 and bl > 8 then
			chan = body(8, 1)
		elseif dir == 0 and (msg == 0x90 or msg == 0x81 or msg == 0x82 or msg == 0x84 or msg == 0x88 or msg == 0xa5 or msg == 0x85) and bl >= 4 then
			t:add(f.fn, body(1, 3))
			info = info .. " fn " .. body(1, 3):uint()
		elseif dir == 0 and res == 0xf0 and msg == 0x94 and bl >= 6 then
			t:add(f.fn, body(3, 3))
			info = info .. " fn " .. body(3, 3):uint()
		end
		if chan then
			t:add(f.chan, chan)
			info = info .. " " .. (CHAN[chan:uint()] or ("code " .. hex2(chan:uint())))
		end
		t:add(f.body, body)
	end
	if m then t:add(f.payload, m) end
	if tvb(3, 1):uint() % 2 == 1 then info = info .. " [cut in the log]" end
	pinfo.cols.info = info
	return tvb:len()
end

local encaps = wtap_encaps or wtap
DissectorTable.get("wtap_encap"):add(encaps.USER0, p)
