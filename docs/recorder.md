**English** | [Українська](recorder.uk.md)

# Modem flight recorder for e72rt

The flight recorder records on the phone **all inputs** of the modem firmware (ISASW), which runs under Linux as
the `e72rt` process. On the PC the same binary under `qemu-arm -cpu arm1176` feeds these inputs back, and the firmware
goes down the same command path as on the phone. A failure from the phone can be repeated as many times as you like:
under gdb, with memory watchers, with dumps at the right moment. Neither the radio nor the SIM is needed for this.

> **Status.** The recorder (commits `cell/0015`, `0016` of the rapuyama-linux fork, branch `e72`), the boot
> step (`cell-boot/0002`) and the PC tools (`tools/rec/`) work on the phone since 2026-12-05: recordings from
> the phone replay on the PC with no divergence, and they found the GPRS T3192 and SIM FIFO faults.

The file format and all the recording and replay rules are described in the header `sim/e72rr.h`. It appears in
`linux/e5-cell/sim/` of the `rapuyama-linux` fork (commit `cell/0016`). **This header is the primary source.**
This page covers how to use it.

## 1. How it works

- `0015` (determinism): the firmware is called on a fixed private stack, registers are zeroed on entry, the C hooks
  of the firmware run on their own stack. Before this, the Linux stack address and glibc frames ended up in firmware
  memory, and those differ between the phone and qemu.
- `0016` (recorder): every input is intercepted where the runtime receives it:
  - the clock the firmware sees;
  - `poll`/`read`/`write`/`ioctl` of three devices (MDI, ISI, SIM bridge);
  - memory the kernel writes behind the process's back: DSP payloads, DSP_GET, pool 2, the DSP window snapshot,
    SBIF RAM drives.
  Firmware outputs are recorded too. During replay they are **compared**: payloads to the DSP, ISI
  frames, DSP_PUT blocks, requests to the SIM bridge. Every 128 iterations a checksum of the firmware state is written:
  task queues, MDI rings, timers.
- Recording on the phone does not slow the modem down. The main thread only encodes records into a 4 MB in-memory ring, without
  system calls. A separate thread writes the file in chunks of up to 64 KB, with `fdatasync()` once per second.
- Replay opens no devices and never sleeps. Each wrapper takes the next record, checks the
  kind, call site and request, and returns the recorded result. On the first mismatch the runtime prints a
  `DIVERGENCE` report and exits with code 3.

## 2. Recording on the phone

### Enable

Add the line to `E:\linux\cell\debug.env` (that is `/card/linux/cell/debug.env`):

```
E5RT_REC=1
```

Accepted values are `1`, `on`, `ON`. `0`, `off`, `OFF` or an empty value mean no recording. Any other value, a path
included, is logged as ignored. Like any `debug.env`, the line removes `E5RT_QUIET=1`
and raises the log to 4 MB. The recording should reproduce a normal boot, so it is better to also add
`E5RT_QUIET=1` for it (per-descriptor `mdi rx/tx` lines load the link to the DSP):

```
E5RT_REC=1
E5RT_QUIET=1
```

You need `e72rt` from a build with `0016`, `e72-mobile-boot.sh` with `cell-boot/0002` and
`e72-rec-stop.sh`: all three are copied from `../var/out/cell/` to `E:\linux\cell\`.

Recording will not start in this boot if:
- the card has less than **64 MB** free (checked once, at start; the size of the recording itself is not limited);
- uptime is already **70 s** or more (`MAXUP − 20`): copying the images could push the runtime start past 90 s;
- `rec/999` already exists.
The reason is written to the boot log (`/run/e72-mobile/boot.log`, also in `dmesg`), and the modem starts as usual.

`E5RT_REC` cannot be combined with `E5RT_DSP_DIRECT`: then the DSP would write to the window bypassing the recorder. With this
combination `e72rt` refuses to start (exit 2), and there is no modem in this boot.

### What appears on the card

`E:\linux\cell\rec\NNN\`. The number is 1 greater than the largest existing one: numbers follow time order, even
after deletions.

| File | What | When |
|---|---|---|
| `10480000.bin`, `17d50000.bin`, `17fe0000.bin`, `17b60000.bin`, `100db000.bin` | 5 ISASW images of this boot (≈ 7.8 MiB). Replay needs exactly these: the runtime checks the size and CRC of each | before e72rt starts |
| `meta.txt` | kernel, date, uptime, **`e72rt md5: <md5>`**, image sizes, `debug.env` keys (paths and unknown values are `<hidden>`), `/proc/cpu/alignment` counters before and after, `start:` and `end:` lines with the exit code | start and end |
| `rec.e72rr` | the recording itself | the whole run |
| `e72rt.log` | runtime log | at the end |

Size: ≈ 1.5 MB at the start (the 512 KB DSP window snapshot and 1008 KB of RAM drives), then as much as the network and SIM produce.
An offline run with emulated devices writes about 1.8 MB in 25 s, almost all of it the initial snapshot.
The data rate from the phone has not been measured.

### Stop

```
sh /card/linux/cell/e72-rec-stop.sh
```

The script sends SIGTERM to e72rt and waits up to 10 s. The runtime leaves its loop, flushes the ring and the `END` record
("main returned 0"). Then the boot script appends the exit code and counters to `meta.txt`, copies
`e72rt.log` and runs `sync`. `e72-rec-stop.sh` prints the directory and file sizes. **After this the modem is
off until reboot**: a second runtime start in the same boot is impossible. Script exit code 1 means
that there is no recording in this boot or e72rt is still running after 10 s.

How the recording ends for different kinds of stop:
- **SIGTERM**, and while recording also **SIGINT, SIGHUP and SIGQUIT**: clean stop, `END` is written. Without
  `E5RT_REC` these three signals act as usual.
- An end along the firmware's own path (assert 120, reset 121, SIM/timer/SBIF errors, etc.) or a fatal
  signal: the ring is flushed synchronously, `END` contains the reason and code.
- **SIGKILL or power loss**: no `END`. Whatever the writer thread did not manage to write is lost (it writes
  every 50 ms, `fdatasync` once per second). All complete records before the cut-off are usable.
- **Phone shutdown during recording**: `e72rt` receives SIGTERM and writes `END`. The boot script on
  SIGTERM/SIGHUP exits through its handler and appends the `end:` and `alignment end` lines to `meta.txt`
  (without this busybox ash does not run the EXIT trap).

### Full or slow card

- A write error (for example, the card filled up) stops **only the recording**, not the modem. The file ends
  at the last complete record, there is no `END`.
- Slow card: the 4 MB ring smooths out delays. If it fills up, the main thread waits for the writer,
  no records are lost. Such waits are counted in the "stalls" of the summary line and the `END` record. While the main thread
  waits, the firmware is stopped, so stalls spoil the timing. If the ring stays full for **1 s**, the recording
  is cut off at that point (without `END`), and the modem keeps running.
- At the end of the run the runtime waits for the writer thread no longer than 5 s. On a very slow card `END` may not
  get written: the line `writer thread is stuck, END not written`.

## 3. Transfer to the PC

A recording is **private data** (section 9). Copy the whole `rec/NNN/` directory to `../private/rec/NNN/`, **never
into this repository**:

```sh
mkdir -p ../private/rec && cp -r <card>/linux/cell/rec/007 ../private/rec/ && chmod -R go-rwx ../private/rec/007
```

The IMEI file is not in the recording, only the path to it, so replay needs the same IMEI. The file is created once.
The IMEISV itself is in the recording though: the phone sends it to the network on request (Identity Response and the like).

```sh
mkdir -p ../private/cell && (umask 077; printf '%s\n' <15 IMEI digits, *#06#> > ../private/cell/imei)
```

`e72-replay` checks the 15 digits and the check digit (Luhn) and never prints the value.

## 4. Replay: `tools/rec/e72-replay`

Python 3 (stdlib only), `qemu-arm` (tested with 10.2.2). Commands are run from the repository root.

```sh
tools/rec/e72-replay ../private/rec/007                          # one-line verdict
tools/rec/e72-replay ../private/rec/007 --log ../private/rec/007/replay.log
tools/rec/e72-replay ../private/rec/007 --dry-run                # only show the command and environment
```

Inside: `qemu-arm -cpu arm1176 <e72rt> <recdir> --replay <recdir>/rec.e72rr` in a clean environment: `PATH`,
`E5RT_IMEI_FILE` and the watcher variables. The recording directory also serves as the image directory.

### Which binary

**Only the same binary** that recorded can replay:
- the runtime checks the `.text` CRC against the recording header. The CRC is computed from the start of the ELF, so only
  the stripped version fits, not the unstripped one;
- `e72-replay` additionally checks the file's md5 against the `e72rt md5:` line in `meta.txt`. The `.text` CRC does not see changes
  only in `.rodata`/`.data`.

`./build.sh cell` puts each build into `../var/out/cell-debug/<md5>/`: `e72rt` (stripped, exactly what ran
on the phone) and `e72rt.unstripped` (symbols for gdb). `e72-replay` takes the binary from there by the md5 from `meta.txt`.
**Do not delete `cell-debug/`**: without the build with the right md5 the recording cannot be replayed. `--rt FILE` substitutes
another file (with a warning), but the runtime will still refuse if `.text` differs.

### Exit codes

| Code | Meaning |
|---|---|
| 0 | the same run: reached the recorded `END` along the same path, the end of the file (cut off, no `END`) or the recorded external stop (SIGTERM, signal, alarm on the phone). A firing of the replay's own watchdog is a divergence, code 3 |
| 2 | refused: wrong build or images, corrupted header, IMEI file missing or wrong, invalid watcher setting; or the replay itself gave up before the first firmware iteration ("replay failed during startup … see the message above") |
| 3 | divergence (`DIVERGENCE`) |

The last line is `e72-replay: verdict: ok | refused | DIVERGENCE …`. If qemu is killed by a signal, the verdict
names that signal.

### How to read a divergence report

```
e72rr: DIVERGENCE at record <N> (file offset 0x…), iteration <I>, virtual time <seconds>.<ms> s: <what>
  recording: <the recorded record>
  replay:    <what the replayed run did or requested>
  last records:
    #<N-16> it <I>: …                 (the last 16 records taken)
e72rr: replay FAILED: divergence; <records>, <iterations>, virtual time …, 1 divergence
```

- `<N>` is the record number (from 0, in file order). The same number is understood by `e72rec-info --timeline --from '#N'`
  and by the watchers (`--break '#N'`).
- `<what>` is the kind of divergence:
  - "the next record is not what the replay asks for" — the run went down another path and asks for a different input
    (a different record kind or call site);
  - output comparison: MDI payload, ISI frame, DSP_PUT block CRC, SIM bridge request — the firmware
    sent the wrong thing;
  - "checkpoint CRC (task queues, MDI rings, counters, HAL/OS timers)" — the firmware state has already diverged,
    although the outputs still match; the divergence happened within the last 128 iterations;
  - "the run ends otherwise than recorded", "the replay ends here, the recording goes on" — a different ending;
  - "the replay watchdog fired" — 60 s without a single record (slow PC: `--env E5RT_REPLAY_WATCHDOG=<s>`).
- The time in the report is the time of the last `CLK` record taken. If the divergence is on a `CLK` record itself, the time of the
  previous one is shown; the record number is always exact.
- Next: `--continue` (`E5RT_REPLAY_CONTINUE=1`) reports every divergence and tries to
  resynchronise; the exit is still 3. To find the cause, stop before `#N` under gdb, set
  watchers (sections 5, 6), compare the PC traces of two runs (`--exec-trace FILE`: only PCs in firmware
  code, one per line).

### Offline check without the phone

```sh
tools/rec/e72-replay --fake 25 /tmp/f25 --imei <file with a test IMEI>   # recording with emulated devices
tools/rec/e72-replay /tmp/f25 --imei <the same file>                     # → verdict: ok, 0 divergences
python3 tools/rec/test_rec.py                                            # self-test of the tools, no private data
```

`--fake` takes the images from `../private/isasw/img` (`--images DIR`), and the binary from `../var/out/cell/e72rt`.
Such a recording contains firmware data from the images, so it is private too.

## 5. gdb

```sh
tools/rec/e72-replay ../private/rec/007 --gdb 1234 --break '#16428'
# second terminal (e72-replay prints the command):
gdb -q -x ../private/rec/007/e72-replay.gdb
(gdb) continue
```

- `--gdb` disables the replay watchdog (`E5RT_REPLAY_WATCHDOG=0`). Otherwise a pause at a breakpoint longer than
  60 s would end in a false divergence.
- The `e72-replay.gdb` file does:
  - `file <cell-debug/<md5>/e72rt.unstripped>` with `set exec-file-mismatch off`;
  - `set arm fallback-mode thumb`;
  - `target remote`;
  - `handle SIGALRM nostop noprint nopass`;
  - `break e72rr_break`.
- When stopped in `e72rr_break`: `r0` is the record number, `r3:r2` is the virtual time in µs. `bt` shows the runtime
  path to this point.
- Breakpoints in the firmware's Thumb code go at an **even** address (`break *0x<address & ~1>`).
- Manually:
  1. `E5RT_REPLAY_WATCHDOG=0 E5RT_IMEI_FILE=… qemu-arm -cpu arm1176 -g 1234 <e72rt> <dir> --replay <dir>/rec.e72rr`;
  2. in gdb `target remote :1234`, then `symbol-file <e72rt.unstripped>`. Precisely after connecting: otherwise
     gdb will take the symbols of the stripped file from the target;
  3. `break e72rr_break`, `continue`.

## 6. Watchers (replay only)

| `e72-replay` option | Variable | What it does |
|---|---|---|
| `--watch A:L,…` | `E5RT_WATCH=<addr>:<len>[,…]` | address in hex (`0x` may be omitted), length decimal or `0x…`, 1…4096 bytes, no more than 16 ranges; prints changes |
| `--dump [DIR:]WHEN,…` | `E5RT_REPLAY_DUMP=<dir>:<when>[,…]` | memory dumps into `DIR` (default `<recdir>/dumps`; directory 0700, files 0600) |
| `--break WHEN,…` | `E5RT_REPLAY_BREAK=<when>[,…]` | calls `e72rr_break()` (for gdb) |

**`<when>`** is one of two:
- a time in seconds in the phone's `CLOCK_MONOTONIC` base (seconds since its boot): `1234.567`, up to 6 digits after
  the point. All e72rt log timestamps (`<ms>` in the `rxfull`/`txfull` lines, divided by 1000),
  `e72rec-info --timeline` and divergence reports are in the same base;
- `#<n>` — a record number.
No more than 64 values per option.

- Watchers change nothing for the firmware or for the verdict. They are not written into the recording, and the runtime
  lists them in the `observers differing` line. Without `--replay` the runtime prints a single line
  `… ignored outside --replay`, and nothing else happens. An invalid setting means refusal, exit 2.
- Check points: every record taken (after it is accounted for, before its result is applied) and every return from a
  firmware call.
- A time fires on the first `CLK` record at or after `<when>`; `#n` fires on record `n`. Before the first
  `CLK` record the virtual time is 0, so a time that is too early fires at the first check point
  (`e72-replay` warns about this); `#n` is always exact.
- Output lines (stdout):
  ```
  watch <vt> it <iter> #<record> <where> <addr>+<off>: <old hex> -> <new hex>[ (+n more bytes changed, …)]
  dump <when> at <vt> it <iter> #<record> <where>: <dir>/dump-<when>.txt
  break #<record> at <vt> it <iter> <where> (<when>)
  ```
  `<where>` is `<KIND> <site>/<name>` on a record or `fw <address>[/<name>]` after a firmware call.
- Dump: one file `dump-<when>-<start>.bin` per mapped region:
  - firmware data `c6800000` (0x280000);
  - DSP window with pool 2 `cb500000` (1 MB);
  - secure pool `c6b00000`;
  - SRAM with MDI rings `c6018000`;
  - SBIF RAM drives `cb600000`.

  Plus `dump-<when>.txt` with a description.
- A `--watch` range outside the runtime's memory is named on stderr and dropped. A `<when>` the run
  did not reach is named at the end.

```sh
tools/rec/e72-replay ../private/rec/007 --watch c6836e00:32 --break '#5000' --dump 1234.5,'#6000'
```

## 7. Inspector and Wireshark export

```sh
tools/rec/e72rec-info ../private/rec/007                 # header, images, settings, records, iterations, END
tools/rec/e72rec-info ../private/rec/007 --stats         # by kind and site: count, bytes, SAME share
tools/rec/e72rec-info ../private/rec/007 --timeline --from 1234.5 --to '#9000' --kinds mdi,isi [--offsets] [--hex]
```

- `--timeline` gives one line per event: time, iteration, `#number`, MDI message with name, channel, FN and TN,
  ISI frame, SIM events (without card bytes).
- `--hex` adds the payload bytes. Kc is always zeroed, but the output is as private as the recording.
- Exit 1 means a corrupted recording.
- The record and iteration counts match the runtime's summary lines. For a file cut off inside a
  payload, the summary says "the replay counts N+1".

```sh
tools/rec/e72rec-pcap ../private/rec/007                 # → ../private/rec/007/rec.e72rr.pcapng (0600)
tools/rec/e72rec-pcap ../private/logs/<e72rt log> -o ../private/<name>.pcapng   # old logs: rxfull/txfull, host rx/tx
```

The pcapng has three interfaces:

| Interface | Type | What | In Wireshark |
|---|---|---|---|
| `gsmtap` | Ethernet/IPv4/UDP, port **4729**, GSMTAP v2 | radio blocks in both directions: BCCH, CCCH, SDCCH, SACCH, PACCH/PDTCH, EGPRS MCS-1…9 (repacked per 3GPP 44.060), RACH | dissected natively: GSM A, RLC/MAC |
| `isi` | LINUX_SLL, protocol **0x00f5** | ISI frames between the firmware and Linux (as on `phonet0`) | dissected natively: Phonet/ISI |
| `dsp` | USER0 (147) | the remaining DSP messages (`--dsp-all` — all of them) | dissector `tools/rec/e72-dsp.lua` |

Lua dissector:

```sh
tshark -X lua_script:tools/rec/e72-dsp.lua -r <file>.pcapng -Y e72dsp
wireshark -X lua_script:tools/rec/e72-dsp.lua <file>.pcapng
# or permanently: cp tools/rec/e72-dsp.lua ~/.local/lib/wireshark/plugins/
```

- Packet time for a recording is the start `CLOCK_REALTIME` plus virtual time; for a log it is the log's `<ms>` as
  seconds since 1970. `--from`/`--to` accept the phone's monotonic time or `#n`.
- Each packet's comment holds `#number it iteration`: it can be plugged into `--break`/`--dump`.
- Kc (f0/14, bytes 12…19) is zeroed in all outputs.
- Known export limitations:
  - absolute TN = base TN of the channel's last f0/02 + DSP slot number. This agrees with all
    checked assignments, but is not proven for non-contiguous slot bitmaps;
  - complete MCS-1…6 blocks sometimes get a false comment "block cut in the input … zero-padded"; the bytes themselves are correct;
  - Wireshark marks some ISI GSS frames (`GSS_CS_SERVICE_REQ`) as malformed. This is a limitation of its
    dissector.

### SIM card exchange: `e72rec-sim`

```sh
tools/rec/e72rec-sim ../private/rec/003            # summary, without card bytes
tools/rec/e72rec-sim ../private/rec/003 --apdu     # byte stream to and from the card (PRIVATE)
```

- The summary checks every USIM response to AUTHENTICATE: it holds RES, CK, IK and Kc, and it must hold that
  Kc = c3(CK, IK) (3GPP TS 33.102). A mismatch means card bytes were lost on the way to the firmware:
  the SIM controller's receive FIFO (32 bytes) overflowed. Then the exit code is 1, and the line lists the positions where a byte
  equals the byte 32 further on (the same FIFO slot).
- An overflow trace in any card response longer than 32 bytes. On overflow a new byte overwrites a not yet
  read one in the FIFO, and the firmware reads it twice, 32 positions apart. A run of 4 or more consecutive positions where
  `b[i] == b[i+32]` (and the bytes are not all the same, as in padding) flags the response; exit code 1. This reveals
  corruption in any card file, not only in AUTHENTICATE: in old recordings every 74-byte STATUS response
  (every ~25 s) had bytes 34–41 overwritten.
- The recording's time is not suitable for this: it advances only with clock records, all reads within one iteration
  have the same `vt`, and portions legitimately read in succession merge into one "chunk".
- FIFO level from register 0x28 (consumer << 8 | producer): how many times it was almost full. The pointers
  are taken modulo 32, so the overflow itself is not visible from them.
- With the kernel's RX FIFO guard (`rapuyama_sim` `rx_guard=1`, e72-kernel 2026-12-09) the bridge drains the
  FIFO into a queue while the card talks, and the recorded 0x28 values and 0x24 bytes are what the firmware
  got: the hardware level plus the queue. The fill shown is that view; the guard's own counters are in
  `/sys/class/misc/rapuyama-sim/rx_guard`.
- The bytes are taken from the recorded firmware accesses to registers 0x20 (transmit) and 0x24 (receive).

## 8. File format (in brief)

In full — the header `sim/e72rr.h` (`FILE FORMAT`); `tools/rec/e72rr.py` reads it following the same scheme.

- Little-endian, CRC-32 (zlib).
- Header: `"E72RR1"`, version 1, header size, flags (bit 0 — emulated devices), CRC and size of
  `.text`, glibc stack guard, checkpoint interval, start `CLOCK_MONOTONIC` and `CLOCK_REALTIME`, ring
  size. Then lists: argv, all `E5RT_*` variables (except watchers), images (name, size, CRC),
  `/proc/cpu/alignment`, `uname`.
- Records follow one another: `u8 kind (|0x80 = SAME)`, `u8 call site`, LEB128 fields (signed ones — zigzag), then
  the payload, if its length is the last field. `SAME` repeats the fields of the last full record of the same
  site.
- 19 kinds:

  | Group | Kinds |
  |---|---|
  | time and loop | `CLK` (µs delta of `CLOCK_MONOTONIC`), `POLL`, `ITER`, `CKPT` |
  | MDI | `MDI_STATUS`, `MDI_READ`, `MDI_WRITE`, `MDI_DSP_GET`, `MDI_DSP_PUT`, `POOL2_PREAD`, `MDI_BUFFERS`, `RAMDRIVES` |
  | ISI | `ISI_READ`, `ISI_WRITE` |
  | SIM | `SIM_READ`, `SIM_IOCTL`, `SIM_MMIO` |
  | other | `OPEN`, `END` (reason, code, iterations, stalls, `/proc/cpu/alignment` at the end) |

  55 call sites.
- Kind and site numbers are part of the format: they may only be appended at the end.
- A file may end without `END`; all complete records up to the end are usable.

## 9. Privacy

**Never publish recordings, dumps, pcaps, or `--hex` and `--watch` output, and never put them in this repository.**
Their place is `../private/`.

- A recording contains the whole exchange with the SIM card, full radio and ISI payloads, **Kc** (the f0/14 message to the DSP),
  and firmware state derived from the IMEI.
- The **IMEISV** is in the recording too: the phone sends it to the network when asked (MM Identity Response, sometimes
  Ciphering Mode Complete / GMM Auth&Ciph Response). The IMEI file is not in the recording; it has to be supplied again.
- The images in `rec/NNN/` are the modem memory of this phone.
- Dumps (`--dump`) and `--watch` lines show firmware memory and are just as private.
- The pcap export zeroes Kc, but the pcap still contains TMSI/TLLI, network and cell identifiers (MCC/MNC, LAC, CI),
  ARFCN, **IMEISV** (Identity Response goes over the air as is), and ISI frames may contain IMSI and phone numbers.
- `meta.txt` and the boot script lines contain no values: paths and unknown `debug.env` keys
  are hidden as `<hidden>`.

## 10. Limitations and what is not tested

- **Inputs are fed, not checked.** Replay returns what was recorded. It will repeat a driver or DSP error
  rather than detect it. Only firmware outputs and checksums are compared.
- Build binding: `.text` CRC (checked by the runtime) plus md5 (checked by `e72-replay`). A recording from a build
  that is not in `../var/out/cell-debug/` cannot be replayed. The runtime itself can be told to go on with
  another build (`E72RR_FOREIGN_TEXT=1`, e.g. a fixed runtime on an old recording): it follows the recorded
  inputs until its behaviour changes and reports that divergence. `e72-replay --env` passes only `E5RT_*`,
  so this needs the runtime started by hand.
- **Unaligned accesses.** The phone's kernel fixes up unaligned LDM/STM/LDRD/STRD, while qemu-arm gives
  SIGBUS on them: in replay this is a fatal signal and a divergence from the recording. The `/proc/cpu/alignment` counters
  in `meta.txt` (before and after) and in `END` show whether such fixups happened during recording.
- **On the phone** the boot step and `e72-rec-stop.sh` are in use (recordings since 2026-12-05), and `SIM_MMIO`
  (older runtimes) and `SIM_IOCTL` records come from the real SIM controller. **Not seen yet:**
  - the `DSP_GET` and `POOL2_PREAD` kinds (in none of the phone recordings so far);
  - card speed and behaviour with a full card;
  - watcher check points from the SIM trap handler and from the DSP_GET stack.
- `--continue` after skipping records resynchronises by site. Watchers do not fire on skipped records,
  only on the next record taken.
