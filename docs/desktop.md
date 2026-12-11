**English** | [Українська](desktop.uk.md)

# E72 desktop — design (draft for discussion)

Working name: **e72shell**.

**Decisions (2026-12-03):** the home screen is switchable: 4×3 grid / small list / large list ·
time: NTP + immediate hand-over from Symbian · started at boot (`gui` for a manual start) · interface in
English, but fonts with Cyrillic etc. (Terminus/Unifont) for the terminal, editor and viewer ·
cursor: research of the optical sensor (B) in the Symbian dump, along with an inventory of all drivers.
 A single process on LVGL 9/10 (fbdev `/dev/fb0` + evdev `/dev/input/event1`), 320×240 screen,
keyboard only. Measured: LVGL uses ~10 % CPU and 2.2 MB RAM (see `docs/gui-lvgl-options.md` in the research tree).

## What is known about the hardware (verified on the phone)

| What | Where from | What for |
|---|---|---|
| QWERTY keyboard + Navi (arrows, center = Enter) | `event1`, keymap in `e72.dts` (matrix row 7) | focus navigation |
| Left soft key = Esc, Call = Tab, End call = Delete, Menu = Alt, Fn+arrows = Home/End/PgUp/PgDn | `e72.kmap` | shell hotkeys |
| Battery: `capacity`, `status`, `voltage_now`, `current_now` | `/sys/class/power_supply/battery` | status bar |
| Backlight: `panel` (0…255), `gazoo-pwm0/1` (0…127) | `/sys/class/backlight` | brightness, blanking |
| Vibra | `event2` (force feedback) | key-press feedback (optional) |
| **No RTC** — after boot the year is 1970 | `/sys/class/rtc` is missing | see "Clock" |
| **Navi optical sensor not supported** — mechanical presses only | no separate input device | see "Cursor" |

## Screens

```
┌────────────────────────────────────┐  status bar 18 px, always visible
│ Terminal 2        ▂▄▆█  ▮92%  14:05 │  left: active application; right: Wi-Fi, battery, clock
├────────────────────────────────────┤
│  ▣        ▣        ▣        ▣      │  Home screen (view switched with Tab: 4×3 grid / small list / large): 4×3 grid of shortcuts (32 px icon + caption)
│ Terminal  Wi-Fi    Files    htop   │  arrows — focus, Enter — launch
│  ▣        ▣        ▣        ▣      │  typing letters = search by name (QWERTY!)
│ Python    nano     Sett.    …      │  more than 12 → pages (Fn+↑/↓)
├────────────────────────────────────┤
│ Menu: options Call: view Enter: run│  soft key hints 16 px
└────────────────────────────────────┘
```

```
┌────────────────────────────────────┐
│ Wi-Fi                ▂▄▆█ ▮92% 14:05│
├────────────────────────────────────┤
│ ● HomeNet        ★ 🔒  ▂▄▆█   conn.│  ● connected, ★ saved, 🔒 password-protected
│   Office         ★ 🔒  ▂▄▆_        │  Enter — connect / enter password
│   Cafe_Free           ▂▄__         │  Del (End call) — forget network
│   …                                │  Tab — details (IP, RSSI, MAC, channel)
├────────────────────────────────────┤
│ [Esc] back   [Enter] conn.   [r] scan│
└────────────────────────────────────┘
```

```
┌────────────────────────────────────┐
│ Term 1 │ Term 2 │ +    ▂▄▆█ ▮92% 14:05│  tabs instead of splits (320 px is too little for terminator-style splits;
├────────────────────────────────────┤   splits — via tmux, it is already there)
│ e72:~# dmesg | tail                │
│ ...                                │  53×18 characters with a 6×12 font (Terminus, has Cyrillic)
│                          [↑ 120]   │  or 40×13 with an 8×16 font; indicator when scrolled back
└────────────────────────────────────┘
```

## Architecture

- **e72shell** — a single process: status bar, home screen, built-in applications (terminal, Wi-Fi, later
  settings/files). Built-in ones switch instantly, terminal sessions live in the background.
- **External programs:**
  - `Terminal=true` (htop, mc, nano, python…) — open as a **new terminal tab**, the status bar stays.
  - Graphical (games, DOSBox, ScummVM, the browser) — the shell stops drawing, does `fork/exec` and waits;
    the program draws into `/dev/fb0` and reads the same keypad (no grab), the shell only watches for its
    own keys. After exit it restores everything (`src/task.c`).
  - **A call over a full-screen program:** the program is stopped (SIGSTOP to its process group), its
    picture is kept, the shell takes the keypad (`EVIOCGRAB`, so the program does not get the call's keys)
    and shows the call screen with the vibration. When the call screen goes (Esc in a call hides it, or
    2.5 s after the end) the picture comes back and the program goes on (SIGCONT). The Call key brings a
    hidden call screen back.
  - **A new SMS in a full-screen program:** a short vibration and the lights; the toast comes after it.
  - **Background:** a one-touch key puts the full-screen program into the background — stopped, its
    picture kept (300 KB). Starting the same shortcut again brings it back. At most
    3 at once (a fourth one-touch press only buzzes); a stopped program costs memory only, the swap can
    take it. Closing: bring it back and hold the red key.
  - **Switching (one-touch key on the shell's screens):** the places to go are the programs in the
    background, the terminal tabs (terminal games like Worm are tabs too; not the tab shown) and Home (not
    from Home). One place — straight there (home ↔ terminal, as before); more — a list: arrows + Enter, or
    the letter on the right.
- Start at boot: instead of getty on tty1 (via `inittab`); the `gui` command on the console for manual start.
  Emergency exit: Ctrl+Alt+Backspace → plain console.
- Build: in docker; static, with LVGL and libvterm built from source (`gui/e72shell/build.sh`).

## Folders and games

- `Categories=Game` in a shortcut → the application goes into the **Games** folder (▶ icon on the home screen, first).
  Enter — open, Esc/Backspace — back. Type-to-search looks through all applications, including folders.
  Custom folder name: `X-E72-Folder=Name`.
- Games in the image: `bsd-games` (adventure, robots, snake, worm, klondike, gomoku, hangman, drop4, atc,
  battlestar, wump …) and `frotz` + **Zork I–III** (MIT, Microsoft 2025, `/usr/share/games/if`). The "Text
  adventures" shortcut (`e72-if`) — game picker; put your own `.z5/.z8` into `~/games/if` or `E:\games\if`. frotz does not
  run as root — `e72-if` runs it as user `games`, saves go to `/var/games/if`.
- `X-E72-Font=4x6|5x8|6x10|6x12|8x14|8x16` — terminal tab font for this application (BSD games: 4x6 =
  80×37). Each tab has its own font; Menu → Font changes the font of the current tab and the default for new ones.

## SDL2 programs: the e72fb shim (`sdl/`)

- Our own `libSDL2-2.0.so.0` (SDL 2.32.10 = the Alpine version, same ABI) in `/usr/lib/e72-sdl/`; the `offscreen` driver
  is replaced with **e72fb** (`sdl/e72fb/`): the window is rendered in software and output to `/dev/fb0` — 320×240 and smaller
  centered (320×200 with borders), up to 640×480 — 2:1 with averaging, everything else — nearest-neighbour preserving
  aspect ratio. Input from evdev: E72 keyboard → US scan codes (Fn digits, symbols via Shift, sticky
  Shift/Ctrl/Alt, Fn+arrows = PgUp/PgDn/Home/End), mouse = "E72 optical navi" (uinput from e72shell),
  Navi center (scan 60) = left button, keyboard Enter (scan 42) = Enter; a one-shot Shift before Space
  stays Shift+Space (the layout switch); Sym tapped alone = the Menu key (held: Fn). Sound: dummy.
  e72shell tells the program its trackpad mode (`E72_TRACKPAD`, from `X-E72-Trackpad`): the navi centre clicks
  only in pointer mode, otherwise it is Enter; in arrows mode the slides come as arrow keys on the navi device
  (before, a full-screen SDL program in arrows mode got neither: the centre waited for a click).
  A key released within 30 ms of its press (a tap during a slow frame, `e72key`) is released at a later
  pump: sdl12-compat (1.2.76, its main branch too) holds a key without text back until the next event, and on
  that key's own release checks its key repeat before it lets the press out, so the press started a repeat that
  never stopped (Navit zoomed out to the whole world).
- Launch: `e72-sdl <program>` (LD_LIBRARY_PATH + SDL_VIDEODRIVER=offscreen). Alpine's stock SDL2 is left untouched.
- Build: `./build.sh sdl` — zig cc 0.13 (arm-linux-musleabihf, ARM1176), linked against musl from the rootfs
  (`-lmuslalpine`: zig 0.13's libc stub lacks the time64 symbols), patchelf strips extra NEEDED entries.
- ScummVM and DOSBox Staging — Alpine packages via `e72-sdl`; configs in `/root/.config/{scummvm,dosbox}`.
  DOSBox: drive C: = `E:\games\dos`. **Beneath a Steel Sky** (CD 1.2) and **Flight of the Amazon Queen**
  (talkie) — from Debian main (`beneath-a-steel-sky`, `flight-of-the-amazon-queen`, sha256 from the trixie index),
  data + readme/copyright in `/usr/share/games/scummvm/{sky,queen}`. The licenses allow redistribution as
  part of a Linux distribution with the readme. (downloads.scummvm.org is blocked for the user by the ISP's filter.)

## Shortcuts (programs on the desktop)

Format — **a subset of freedesktop `.desktop`**: standard, easy to understand, some of the files already exist in Alpine packages.

```ini
# /usr/share/e72/apps/htop.desktop            — system ones (in the rootfs, in git)
# ~/.local/share/applications/*.desktop       — user ones (override system ones by file name)
[Desktop Entry]
Name=htop
Name[uk]=Процеси
Exec=htop -d 20                  ; arguments as in sh, no %-codes
Icon=chart                       ; name of a built-in icon (an unknown name gets the file icon)
Terminal=true                    ; true → terminal tab, false → full screen
Categories=System;
X-E72-Builtin=wifi               ; built-in e72shell application instead of Exec (optional)
X-E72-Trackpad=pointer           ; trackpad: pointer (mouse), arrows (arrow keys), off; without the key — off
X-E72-CPU=high                   ; CPU frequency while the program runs: low|mid|high|auto|keep; without the key — same as the desktop
X-E72-Screen=on                  ; the screen does not dim while the program is in front (e72shell wakes e72-lights every 4 s)
X-E72-Cwd=/root                  ; working directory (Path= works too)
X-E72-Folder=Games               ; the folder on the home screen (Categories=Game; also puts it into Games)
X-E72-Font=4x6                   ; terminal font of the tab: 4x6, 5x8, 6x10, 6x12, 8x14, 8x16
```

- Order and favourites on the home screen: `~/.config/e72shell/home.conf` (list of file names), the rest —
  alphabetically after them.
- Creating a shortcut: write a `.desktop` file into `~/.local/share/applications/` (no editor in the GUI yet).
- Menu → Reload shortcuts re-reads the directories (no automatic re-read yet).

## Status bar

- **Battery** (updated once a second): level icon and %. Green lightning bolt — charging, green — charged (Full),
  **orange plug — cable plugged in, but no charging** (a fault: e.g. the charger is in high impedance),
  **green plug — charging is held at the limit** (Settings → Charge limit), orange % — 10 % or less.

- **Unread messages** (`src/status.c`): a blue envelope with the count, hidden at 0. The count comes from
  `/run/e72-phoned.state` (`unread N`, written by `utils/e72-phoned.c`), read every second. When it grows: the
  toast "New message (N unread)" and the screen lights up.

- **Calls** (`src/status.c`): a green handset during a call; an orange one with the count of missed calls not seen
  yet (the toast "Missed call (N)" when it grows); hidden otherwise.

- **Mobile network** (`src/cell.c`): bars 0–4 + `2G`/`3G`.
  - The icon is visible only while the modem runtime is running (`/run/e72-mobile/state` exists, 3G boot).
  - Orange `x` — no network or the runtime is stopped.
  - Data comes straight from the modem over Phonet every 5 s, without forks: NET 0x0a `e0` registration status,
    `0b 00 02` signal %, `36` RAT.
  - Mobile data (`/run/e72-gprsd.state`): `2G`/`3G` **green** — internet connected, **blue** —
    connecting or waiting to retry.
- **Wi-Fi:** a "fan" (dot + 3 arcs), level from `wpa_supplicant` (`SIGNAL_POLL` → 0–3 arcs).
  - Orange — connected, but no IP; `x` — Wi-Fi is off.
  - The shape deliberately differs from the mobile network bars.
- **Battery:** `capacity` %, lightning bolt when `status=Charging`; polled every second (a plugged cable shows at once).
- **Clock:** `HH:MM`; while the time is not set (year < 2025) — `--:--`.
- **Volume** (`src/volume.c`): speaker icon. Grey — no sound card: E72 sound goes through the modem DSP,
  see `../../docs/audio.md`. Crossed out — sound muted.

### Volume: side keys

- Volume +/− change in 5 % steps, with auto-repeat. The voice key mutes and unmutes.
- A bar appears at the bottom for 1.5 s. In full-screen programs there is no bar, but the volume changes.
- The level is stored in `/etc/e72-volume` (`LEVEL=0..100`, `MUTE=0|1`).
- If `/dev/snd/controlC0` exists, the level is written straight to the mixer via ALSA ioctl (without alsa-lib and amixer).
  The mixer is chosen like this: `Master`, otherwise `PCM`, `Speaker`, `Headphone`, otherwise the first `… Playback Volume`.
  `… Playback Switch` mutes the sound.
- Keys in the matrix: vol+ (4,3), vol− (5,6), voice (7,6). Scan codes 35/46/62.
- The dts (e72-kernel `arch/arm/boot/dts/nokia/e72.dts`, formerly patch `e72/0006`) gives them the codes `KEY_VOLUMEUP` / `KEY_VOLUMEDOWN` / `KEY_VOICECOMMAND`. With an old dtb
  they arrive as F1/F3/F8 and are recognized by scan code. Previously the shell took them for one-touch.
- Hands-free test: `e72key {volup} {voldn} {voice}`.
- During a call the side keys change the call volume (0–9, through e72-phoned), the bar shows `N/9`.

### Clock without RTC

1. **Time from Symbian at boot, always** (done): right before the handoff the LinuxE72 loader writes Symbian's
   clock and UTC offset to `E:\linux\e72-time`; `e72-boot.sh` sets the clock from it (plus the uptime) and deletes
   the file. The clock is about right after boot, without a network, but only as right as Symbian's (once 8.5 min
   behind, 2026-12-11). Unless the user set a time zone, `/etc/TZ` is made from the offset (marked by
   `/etc/TZ.e72auto`).
2. **Then the time source** (2026-12-11, `src/timesrc.c`; Settings -> Date and time -> Time source),
   `/etc/e72-time.conf` `SOURCE=`:
   - `auto` (the default): NTP whenever there is a data network, GPS when GPS is on and has a position, the
     cell network's time (NITZ) after a registration; each only when no better one (NTP > GPS > network) set
     the clock within the last hour (`utils/e72-clock.h`);
   - `gps`: GPS only (it needs GPS on, Settings -> GPS);
   - `ntp`: NTP only;
   - `network`: the cell network's time only;
   - `symbian`: nothing after the boot.
   A clock that is not set at all (before 2025: no time from Symbian) takes any of them.
   - **NTP** (`busybox ntpd -q`, pool.ntp.org): once there is a default route (Wi-Fi or mobile data), then every
     6 hours; a failure is retried after 5 minutes. "Sync time now (NTP)" runs it at once in any mode.
   - **GPS** (the service `e72-gps -d`): the first report with a position logs "GPS time - system clock" to
     `/run/e72-gps.log`; a difference over 2 s sets the clock. Not by more than a week when the clock is already
     set (a GPS week roll-over). Whether the firmware's time is UTC or GPS time (18 s ahead) is to be checked on
     the first real position: that log line shows it next to an NTP-set clock.
   - **Network (NITZ)** (`e72-phoned`): the daemon subscribes to the network server's indications and takes
     `NET_TIME_IND` (0x27), which the operator sends after a registration (UTC to the second, the zone and DST);
     logged to `/run/e72-phoned.log` with its difference from the clock (-0.3 s against an NTP-set clock,
     2026-12-11).
   - The last set (or confirmation) is `/run/e72-time.last` (`ntp|gps|network|manual <unix time>`), shown next
     to the setting ("NTP 10:41").
3. Time zone: `/etc/TZ` (musl understands a POSIX string, e.g. `EET-2EEST,M3.5.0/3,M10.5.0/4`).

## Wi-Fi manager (done, `src/wifi.c`)

- wpa_supplicant control socket (`/run/wpa_supplicant/wlan0`, wpa_cli protocol). The event socket is attached
  while the shell runs: DHCP and "wrong password" are handled even from the terminal.
- Config `/etc/wpa_supplicant/wpa_supplicant.conf` (on the card). The shell prepends
  `ctrl_interface` + `update_config=1` (the `wifi` script writes a bare single-network config). Any number of networks,
  saved via `SAVE_CONFIG`.
- List: current network, then by signal strength; saved networks out of range — grey at the end.

| Key | Action |
|---|---|
| Enter | turn Wi-Fi on / connect (saved — immediately, new — password window) |
| r | rescan |
| Call | details: IP, dBm, frequency, access point, own MAC |
| red (short press) | forget network |
| Menu | Connect / Rescan / Forget / Details / Wi-Fi on-off / Home |
| Esc | home |

- Password window: Call — show/hide, Esc — cancel. A new network is saved only after a successful
  connection; on `WRONG_KEY` it is removed.
- After connecting: `udhcpc` (or `SIGUSR1` to an already running one — renew the address). If the clock is still 1970 —
  `ntpd -q` once.
- WPA3-only networks: `key_mgmt SAE` (not tested on wl1251). WEP is not supported.

## Text input (done, `src/input.c`)

One input method for every text field of the shell: the terminal (so the shell, nano, mc and every
console program), the Messages editor, the Wi-Fi password, the APN. Full-screen programs (games, DOSBox,
ScummVM) read the keypad themselves and do not get it.

- **Layout:** Shift+Space switches Latin ↔ Ukrainian as printed on the keys: `q w e r t y u i o p` →
  `й ц у к е н г ш щ з`, `a s d f g h j k l` → `ф і в а п р о л д`, `z x c v b n m` → `я ч с м и т ь`,
  `, . ; '` → `ж є ю х`, the key with no Latin letter (reported as `KEY_F7`, scan 0x35) → `б`. The status bar
  shows an orange **UK** while it is on. A password and the APN stay Latin.
- **Hold a key** (half a second): a strip of related characters pops up, its first one already chosen —
  Left/Right: another, Enter or just the next key: keep, Esc: back to the typed letter.
  Cyrillic: `і` → ї ы, `г` → ґ ѓ, `з` → ъ ѕ, `е` → ё э є, `у` → ў, `и` → ы ѝ, `ь` → ъ, `л` → љ, `н` → њ,
  `д` → ђ џ, `к` → ќ, `ч` → ћ, `й` → ј; the keys `ж є ю х` → `, « »`, `. э …`, `; :`, `' ’ "`.
  Latin: accented letters (`a` → á à â ä ã å ą ā æ, `c` ç ć č, `e` é è ê ë ę ě ē, `n` ñ ń ň, `o` ó ò ô ö õ ő ø œ,
  `s` ś š ş ß, `u` ú ù û ü ů ű, `z` ź ż ž, and `d g i l r t y`), `,` → « » „, `.` → …. Shift = capitals
  (Shift, then hold `s` = `Ї`).
- **Sym** (the key `KEY_RIGHTALT`, tapped alone): a table of 70 symbols — `. , ? ! ' " ; : - _ ( ) [ ] { } < > / \
  @ # $ % & * + = | ~ ^ \` « » „ “ ” ‘ ’ … – — • ° № € £ ¥ ₴ § © ® ™ ± × ÷ ¿ ¡ ² ³ ½ ¼ ¾ µ ¶ → ← ↑ ↓ ¢`;
  arrows (or the trackpad) move, Enter types, Sym/Esc closes. Held together with a key, Sym is Fn as before
  (the Fn key itself is `KEY_RIGHTCTRL`). In a password or the APN only the ASCII part.
- The terminal starts **bash** when it is installed (Alpine package `bash`): its line editor shows UTF-8;
  the boot busybox's ash prints `?` for it. Its fonts 6x12 / 8x14 / 8x16 are the full **Terminus** (SIL OFL
  1.1, built from the BDF source, 1356 glyphs: Cyrillic, « » „ “ … № €; no ₴); Alpine's console Terminus has
  256 glyphs.

## Messages (done, `src/sms.c`, `utils/e72-phoned.c`)

SMS through the modem firmware's SMS server. The daemon **e72-phoned** (started by the modem boot script) takes the
incoming route, decodes messages (GSM 7-bit, UCS-2, concatenated) and stores one text file per message in
`/var/lib/e72-phone/sms/` (`inbox/<n>.new` unread, `inbox/<n>.sms` read, `sent/`); it sends through its socket
`/run/e72-phoned.sock` (`e72-phoned send <number> <text>` from a terminal).

A new message: a toast, the screen lights up and a short vibration (not during a call); while it stays unread,
the trackpad light flashes with the screen dimmed or off (`e72-lights`).

| Screen | Keys |
|---|---|
| Conversations (newest first, envelope = unread) | Up/Down, Enter: open, Call: reply, Menu: new message / delete, `n`: new, Esc: back |
| Conversation (bubbles, the newest at the bottom; opening marks it read) | Up/Down, Fn+Up/Down: scroll, Call or Enter: reply, Menu: reply / delete |
| Editor (number + text) | Call: send, Shift+Space: EN/UK layout, Up/Down: between the fields, Menu: send / layout / clear / discard, Esc: back (the draft stays) |

- The hint line shows the layout and the length: `EN 23/160`, `UK 30/70`, `(2)` = parts (GSM 160/153, UCS-2 70/67).
- Number field: the letter keys give their Fn character (`r t y f g h v b n m` = 1…0, `i` = `+`).
- Typing in the text: see "Text input" above (layout, holding a key, Sym).
- A sender given as a name (an operator's or a service's) cannot be answered.
- Sending replies "Message sent" / "Not sent: …" in a toast without freezing the screen.

## Phone (done, `src/phone.c`, `utils/e72-phoned.c`)

Voice calls through the modem firmware's call server; **e72-phoned** places and answers calls, sets up the speech
path (audio server control `14` with the values Symbian uses in a call) and writes the state for the shell:
`/run/e72-phoned.call` (calls) and `/run/e72-phoned.audio` (`speaker n mute n volume n`). From a terminal:
`e72-phoned dial <number>`, `answer`, `hangup`, `volume <0..9|+|->`, `speaker on|off|toggle`, `mute on|off|toggle`.

- **Call screen** on top of every shell screen (`lv_layer_top`), the phone vibrates on an incoming call:

| Call | Keys |
|---|---|
| Incoming | Call or Enter: answer, End: reject, voice key: silence |
| Outgoing | End or Esc: hang up |
| Talking | End: hang up, `s`: loudspeaker, `m` or voice key: microphone off/on, side keys: volume 0–9, Menu or Enter: options, Esc: hide (Call brings it back) |

- **Phone app**, three tabs (Left/Right): **Dial** (typing a number suggests contacts), **Log** (incoming, outgoing,
  missed; Call/Enter calls back, Menu: save as a contact, send a message, clear the log), **Contacts** (typing
  searches; Menu: new contact; Enter: call, message, edit, delete).
- Files: `/var/lib/e72-phone/contacts` (`name<Tab>number`), `calls.log` (`<start> in|out|missed <seconds> <number>`),
  `missed` (missed calls not seen yet; opening the log clears it).
- Call volume: levels 0–9 (firmware gain −44 … −4 dB), stored in `/etc/e72-call.conf` (`VOLUME=`, default 7).
- Outgoing calls: the SIM card checks every call (SIM toolkit call control), e72-phoned answers "allowed";
  a number with `+` is sent as international.
- Limits: no ringtone yet (vibration only), no DTMF during a call, no USSD.

## Browser (done, `browser/`)

- **NetSurf 3.11** (framebuffer frontend), the Alpine release rebuilt: **FreeType** fonts (Alpine's package has
  only the built-in Latin bitmap font), **no JavaScript**, our patches. Output through `e72-sdl` (`-f sdl` →
  sdl12-compat → e72fb). About 15 MB of memory. HTML4/CSS2, images, HTTPS; no JavaScript, so web apps
  (YouTube, Gmail, most shops) do not work, while Wikipedia, news, forums and DuckDuckGo do.
- Launch: the **Browser** shortcut (`e72-browser [url]`); the trackpad is the mouse pointer (Navi centre = click).
  Hold the red key to close.
- Keys (`browser/patches/`):
  - **Call key** — a new address or search in the URL bar (in a form: next field). Text that is not
    an address (one word without a dot, or several words) is searched with DuckDuckGo (`SearchEngines`).
  - Text input **as in the shell's fields** (Messages; `fbtk/e72ime.c`): **Shift+Space** — Latin /
    Ukrainian layout as printed on the keys (the status bar shows it); **holding a key** — a strip of
    related characters (і→ї ы, г→ґ, е→ё э є, a→á à â…), Left/Right, Enter or the next key keeps it, Esc
    (left softkey) undoes; **Sym** — the table of 70 symbols. Shortcut: menu key + letter = its first
    related character.
  - **Tabs** (up to 6): the **left softkey** on a page — the tab list (+ New tab, the open tabs: Up/Down,
    Enter opens, Backspace closes, Esc back); **Ctrl+T** — a new tab with the URL bar ready, **Ctrl+W** —
    close this one; links that open a new window become tabs. After Enter in the URL bar the keys go
    back to the page.
  - **Backspace** outside a field — back, **Shift+Backspace** — forward; arrows scroll, Fn+↑/↓ — page;
    Ctrl+= / Ctrl+- / Ctrl+0 — zoom.
- Settings: `/usr/share/netsurf/Choices` (DejaVu fonts, font size, home page = DuckDuckGo HTML,
  `search_url_bar`), your own in `~/.netsurf/Choices` (read first); cookies in `~/.netsurf/Cookies`.
- Build: `./build.sh browser` — on the host, its own Alpine 3.24 x86_64 container, clang cross build for
  armhf against an Alpine armhf sysroot (`var/work/netsurf/sysroot`) → `var/out/gui/browser/root/`, which
  `rootfs/mkrootfs.sh` copies in. Libraries: the Alpine packages in `rootfs/packages.txt`.
- **Text browser**: `elinks` in the terminal (shortcut *Text browser*).
- Known: Wikipedia answers NetSurf with "Too many requests" (its rules for unknown browsers);
  search results from DuckDuckGo lead there fine through elinks.

## Gallery (done, `src/gallery/`)

`e72shell --gallery`, the shortcut **Gallery** (`apps/gallery.desktop`): the camera's photos (`Images/`, `.jpg`)
and videos (`Videos/`, `.avi`; on `/data` when the card has the data partition, else on `/card`; the camera saves
there too, `fsapp_media_dir`) in one list, newest first, by days (the date and time in the file name, else the
file's time, local time). A full-screen program like the camera (both use `src/fsapp.c`: their own LVGL display
straight into the framebuffer, the keypad read directly, the screen light, the signals); the trackpad gives arrows
(`X-E72-Trackpad=arrows`).

The list has four views. **V** (or Menu → *View: …*) goes to the next one and a short message in place of the bottom line
names it; the last one is kept in `~/.config/e72shell/gallery.conf` (`view=0`…`3`).

| View | What it shows | Arrows |
|---|---|---|
| **Details** (the first start) | the chosen file large (192×144, black bands for another shape) and beside it its time, picture size, file size, exposure, ISO and ⚡ when the flash fired (a video: ▶ length and frame rate); under it a strip of 5 thumbnails, the chosen one framed in the middle, a line between two days; the top line: the day | Left/Right: previous / next; Up/Down: the first file of the day before / after |
| **Grid** | 3 thumbnails across (100×75), a video with ▶ and its length; the bottom line: the chosen file's time · picture size · file size · ISO | Left/Right: previous / next; Up/Down: the row above / below |
| **Small grid** | 5 across (60×45); the top line: the chosen file's time · picture size · file size | as the grid |
| **List** | a small thumbnail (48×36), the name and "time · picture size (a video: ▶ length) · size", 5 rows | Up/Down (Left/Right): previous / next |

- Grid, small grid and list have a header before each day: "Today, 10 December", "Yesterday, 9 December", within the
  last week "Mon, 8 December", older "8 December", another year "8 December 2025" (Ukrainian: "Сьогодні, 10 грудня"
  …), the day's file count at the right and a thin line between. Each day starts a new row. Left/Right go through the
  files across the days; Up/Down go to the row above or below, the nearest column (a short row: its last file). The
  list scrolls as little as it can and keeps the chosen file on the screen, with its day's header when there is room.
- In each view: centre/Enter: open; Menu: delete / info / view; D, C or Backspace: delete; Esc or End: close.

| Screen | Keys |
|---|---|
| Photo, fitted to the screen | Left/Right: previous / next, Up or Z: zoom ×2, ×4, X: back towards ×1 (zoomed, the arrows move the picture), centre: info (name, date, file and pixel size, exposure and ISO from Exif), Esc: back to the list (zoomed: to ×1) |
| Video, the first frame | centre: play / pause, Left/Right: 5 s back / on, Esc: back to the list |

- Esc in a photo or a video comes back to the same view and file. Deleting asks "Delete this photo?" (or video): only
  **Y** deletes; the thumbnail goes with the file, the day's count goes down, its header goes with its last file, the
  next file is chosen.
- What the list shows about a file (picture size, exposure, ISO, flash, a video's length and frame rate) comes from the
  worker thread with the thumbnail (the chosen file's first) and is kept in the thumbnail's cache file: the list never
  waits for a file. Until then it shows the time and size.
- The details view's picture: the thumbnail scaled up at once, then the worker decodes the file at the scale the
  picture needs (5 Mpix: 1/8 = 320×240, made 192×144; a video: its first frame) before anything else (a thumbnail
  being made for further ahead gives way; one on the screen is let finish). When the thumbnail has to be made too,
  one decoding gives both. The last 3 pictures are kept, so going back and forth is quick; while the keys repeat,
  or when the next file still waits for its thumbnail, the decoding of the one passed is given up.
- Decoding: **TJpgDec**, LVGL's copy (`src/libs/tjpgd`), built by `gui/e72shell/build.sh` from a copy with its own
  configuration: Huffman lookup tables (about 1.5 times faster) and the 1/2…1/8 scale (at 1/8 the IDCT is skipped).
  LVGL's copy has no descaling of its own, so `jdec.c` takes the decoder's YCbCr blocks one MCU at a time and
  averages them into XRGB8888. A photo is decoded at the largest 1/2ⁿ that still covers the screen (5 Mpix: 1/8 =
  320×240), a zoom at the scale it needs: never the full 5 Mpix. Baseline JPEG only: a progressive or broken file
  shows a sign and a short reason (a damaged one: the part that is there).
- Thumbnails (100×75, the middle 4:3 part) are made by a worker thread at a lower priority: the photo or the details
  picture on the screen first, then the chosen file's thumbnail and the ones in view, those around them, the next
  photo ahead, then the rest. They are kept in memory for 40 files before and after the view; the smaller ones of the
  other views are made from them once per file and kept for 15 files around the view. On the card they are in
  `~/.cache/e72shell/thumbs/` (one file per photo or video with what is shown about it, checked against the file's
  size and time; the ones of deleted files go at the start; a cache of an older version is made again), so the next
  start is quick. A video's thumbnail is its first frame.
- Drawing: each view's cells and day headers are made once, when the view is first shown, as many as one screen can
  show, and are moved while the list scrolls; a thumbnail is shown from the file's own pixels (no copy); a text or
  colour is set only when it changes (LVGL draws again on every set). `layout.c` lays out the rows (days, headers,
  the moves, the scrolling), apart from LVGL.
- Videos (`avir.c`): Motion-JPEG AVI as the camera writes them; a recording cut short (no index) is read by walking its
  chunks; another codec says "not a Motion JPEG video". They play in the main thread at the file's frame rate,
  frames are skipped when decoding falls behind, the worker waits meanwhile, and the screen light stays on. A call
  (the shell stops the program) pauses a video; coming back also reads the folders again (the camera may have added
  some; "today" is counted again, as it is once a minute while the gallery is open).

## Sound test (done, `src/sound.c`)

Built-in application (`X-E72-Builtin=sound`, shortcut `apps/sound.desktop`, on the home screen after Settings):
a sine wave through the modem DSP PCM stream. **The sound is audible from the loudspeaker** (2026-12-06). Requires the modem runtime
to be running: 3G boot, `/run/e72-mobile/e72rt.pid` exists, `state` ≠ `stopped`.

- Rows:
  - **Play tone / Stop**;
  - **Frequency** `< 250 … 4000 Hz >`;
  - **Volume** `< 10/25/50/75/100 % >`;
  - **Duration** `< 1/2/3/5/10 s | until Enter >`.
  Changing the frequency or volume while playing restarts the tone. Esc or leaving the screen stops it.
- The player is a separate program `/card/linux/cell/e72pcm` (`audio/e72pcm.c` + `audio/dsppcm.c`, GPL,
  based on `audio.c` of the E6 port). The application runs `e72pcm -q -f <Hz> -v <%> -t <s>`, watches it
  (`waitpid`, the `PLAYING` line in `/tmp/e72pcm.log`) and stops it with SIGTERM: e72pcm closes the stream
  properly.
- e72pcm loads the ACodec clock module (`rapuyama-acodec-clock.ko`) by itself. The kernel needs a user counter for
  the CGC gates (e72-kernel `clk-rapuyama.c`), otherwise the display DMA turns off the codec clock.
- Protocol and findings — `docs/audio.md` of the research tree, "Stage 5". The first version of the application (DSP tone
  generator through the audio server, type `04`) produced no sound.

## GPS and location (done, `src/gps.c`, `utils/e72-gps.c`, `utils/e72-loc.h`, `utils/e72-cellpos.c`, 2026-12-11)

Built-in application (`X-E72-Builtin=gps`, shortcut `apps/gps.desktop`, on the home screen after Wi-Fi) and the
"GPS and location" section of Settings. The aim: a position with some accuracy in any case, with or without the
GPS, online or offline.

- **The location service** `e72-gps -d` runs while Location is on and publishes the best position it has:
  1. the GPS receiver's fix (TI GPS5350, driven by the modem firmware under e72rt; Linux asks for positions on
     ISI resource 0x54);
  2. that fix carried on by its speed and course for 30 s when it is lost ("estimated", the error grows);
  3. the Wi-Fi access points in view, from what the phone has learned (a weighted centroid; stronger and surer
     ones count more);
  4. the serving cell, from what the phone has learned, then from the OpenCellID database;
  5. with Online lookup on, BeaconDB (`api.beacondb.net`, the Mozilla Location Service protocol, through `curl`):
     the cell and the Wi-Fi in view (networks named `..._nomap` are left out), never the IP's location; only
     when the phone knows nothing there (at most every 2 minutes; every 10 minutes to learn the place).
  Each source's error grows with its age; the smallest wins. The network is read every 10 s without a GPS fix,
  every 30 s with one; a new Wi-Fi scan every 25 s.
- **Learning:** every cell and access point met is kept in `/var/lib/e72-location/learned.txt` (0600, on the
  rootfs; never sent anywhere). A GPS fix within 50 m (every 10 s) and each online answer locate the cell and the
  access points in view: their positions are the weighted mean of where the phone was when it saw them. So Wi-Fi
  and cells keep working offline next time, and cells met but not located yet are asked online when allowed.
  Tested 2026-12-11: one online answer (±63 m), then ±80 m offline from 18 learned access points, with the GPS
  receiver off.
- **Output:** `/run/e72-gps.state` every second (0600: it holds the position): the receiver's state and fix,
  `pos <gps|dr|wifi|cell|online> <lat> <lon> <accuracy>`, what was learned; NMEA on `/dev/gps0` for other programs
  (`gpsd -n /dev/gps0`): the receiver's own sentences with a fix, otherwise the published position as estimated
  (GGA quality 6, RMC mode E, GST with the error).
- **The screen:** the source and accuracy in large letters (green GPS, blue Wi-Fi or online, orange cell or
  estimated), latitude and longitude ("≈" when not from the GPS), accuracy with the source, altitude, speed and
  course, GPS time and a bar per satellite (height by signal, green = used) while the receiver is on; with it off,
  the Wi-Fi in view, the cell and how much the phone knows. Enter turns the GPS receiver on or off; Esc goes back
  (to Settings when opened from there).
- **Status bar:** an arrow while Location is on, coloured by the source as on the screen; dim = no position yet.
- **Settings -> GPS and location** (`/etc/e72-location.conf`, 0600: `LOCATION`, `GPS`, `INTERVAL`, `WIFI`, `CELL`,
  `ONLINE`, `TOKEN`; the service re-reads it on SIGHUP): Location (with the source and accuracy), GPS receiver
  (turns Location on too), Wi-Fi positioning, Cell positioning (with the cells in the database), Online lookup
  (BeaconDB, off by default), Report interval, Position and satellites..., OpenCellID token (a text field),
  OpenCellID token from a file... (the token is long to type: put it into a `.txt` file in `/card`,
  `/card/Documents`, `/card/Download(s)` or `/root`; the newest files first; the first run starting with `pk.`,
  else of 16 or more letters, digits `. - _`, is taken), opencellid.org (browser)... (log in there, copy the API
  token), Update the cell database, Learned by the phone.
- **OpenCellID:** with a token the service downloads the serving cell's country into
  `/var/lib/e72-location/cells.bin` and brings it up to date every 30 days (`e72-cellpos fetch`); by hand:
  `e72-cellpos fetch [token] [mcc]` or `e72-cellpos import <file.csv.gz>`. `e72-cellpos stats` shows what is
  known, `e72-cellpos` one position, `e72-cellpos resolve` asks online for cells met but not located,
  `e72-cellpos country` prints the network's country (ISO code from the serving cell's MCC; for Navit).
- 3G cells: their layout is not known yet (cells are read on 2G only; Wi-Fi works either way).
- **Battery:** the receiver uses power while GPS is on; Location without it costs a Wi-Fi scan and a cell
  query now and then.
- Without the desktop: `e72-gps` in a terminal (NMEA on stdout, `-p <link>` for a pseudo-terminal, `-k`
  stops sessions left by a killed client, never the service's).

## Mail (done, `utils/e72-mail.c`, `utils/e72-open.c`, 2026-12-11)

The Mail shortcut (`apps/mail.desktop`, after Messages; Mail accounts next to it) runs `e72-mail` in a terminal tab: Alpine's **neomutt**
(IMAP and SMTP over TLS) with the E72's defaults.

- **Accounts** (one or more, up to nine): the first start asks for one; the **Mail accounts** shortcut
  (`e72-mail --accounts`) lists them: a number opens that account, `a` adds one, `e<n>` edits one (a wrong entry:
  Enter keeps each old value, the password too), `d<n>` deletes one. Each account asks for the address, the
  IMAP and SMTP servers (guessed: `imap.<domain>`, `smtp.<domain>`; TLS ports 993 and 465), the login and the
  password (not echoed; many providers want an app password: Gmail's is under Google account -> Security ->
  App passwords; Gmail's drafts folder and sent mail are handled). They are
  `~/.config/neomutt/accounts/<n>.rc` (0600). `~/.config/neomutt/neomuttrc` is made from them every time: the
  first account by default, every account's INBOX in the mailbox list, each account's file hooked to its URL
  (moving to a mailbox brings its login, sender and SMTP along). In neomutt `c`, then `?` and Tab, lists the
  accounts' mailboxes. `e72-mail --setup` edits the first account. A file from the first version (one account)
  becomes account 1.
- **Defaults** (`/usr/share/e72/neomuttrc`, sourced by the user's file): a short index for the 53-column screen,
  newest first, no sidebar; HTML mail as text through elinks (`/usr/share/e72/mailcap`), the plain part first
  when there is one; nano for writing.
- **Links:** Ctrl-B in the index or a message lists the message's links with numbers; a number opens that link
  in the browser. E.g. the login link OpenCellID sends.
- **Opening a link from a terminal program:** `e72-open <http(s) url>` hands the link to e72shell, an
  `open <url>` line on the FIFO `/run/e72shell.open` (root only, made by the shell at start). The shell runs the
  browser full-screen as a shortcut would and comes back to the tab when it ends. `e72-open -p` is the picker:
  the links of a message on stdin. Without the desktop the link is printed.

## Navigation (done, `navit/`, `rootfs/overlay/usr/bin/e72-navit`, 2026-12-11)

The Navigation shortcut (`apps/navit.desktop`, after GPS; the trackpad off: no slides, its centre is Enter; high
CPU; the screen stays on) runs `e72-navit`:
**Navit 0.5.6** full-screen through e72-sdl (SDL 1.2 graphics on sdl12-compat), offline OpenStreetMap maps,
routes by car (fastest, shortest), bicycle or on foot. Silent: spoken turns only with `~/.navit/voice`
(`touch ~/.navit/voice`).

- **Build:** `./build.sh navit` → `navit/make.sh`: the GitHub release (sha256 checked), `navit/patches/`, then
  `navit/build.sh` in an x86_64 Alpine 3.24 container: clang cross-compiles for armhf against an Alpine armhf
  sysroot (SDL graphics, internal GUI, FreeType, binfile maps, NMEA from a file, speech through a command; no
  GTK/Qt/OpenGL/D-Bus), and maptool is built for the PC. `CMAKE_ENABLE_EXPORTS`: with the 3.5 policies CMake
  no longer exports the program's symbols and the plugins would not load. `-fno-delete-null-pointer-checks
  -fno-strict-aliasing -fwrapv`: the code leans on what C leaves undefined (`&p->field` with `p` NULL in
  `search.c`); with clang's `-Os` the town search found nothing (any print added to `search.c` made it work). The
  result (13 MB) goes into the
  rootfs by `mkrootfs.sh`; the phone needs `sdl_image` and `espeak-ng` (`rootfs/packages.txt`).
- **Patches:** `0001` Navit opens its NMEA source again every 5 s while it is missing (the location service makes
  `/dev/gps0` anew when it restarts); `0002` coordinates are read with strtod: musl's sscanf, as C asks, takes
  the E of `9.5090E` for an exponent and fails, the longitude stayed unset and Navit stopped on an assertion
  when it was set as the destination; `0003` the E72 keyboard: Shift+Space switches between the Latin and the
  Ukrainian layout (the letters printed on the keys, as e72shell and NetSurf; Alt gives ї, ґ, ...; a "UA" badge
  in the flag's colours in the top right corner while it is on, a grey "EN" for 1.5 s after switching back), and any
  Unicode character is passed on (the stock code dropped everything above ASCII); `0004` the map is drawn again
  for a new position only when the vehicle moved 6 px on the screen or turned 10° (the map following the course):
  a whole map takes ~0.8 s here, and a vehicle standing still kept the processor 80 % busy (now ~1.5 %); `0005`
  the speech command through fork (musl does not define `_POSIX_C_SOURCE`: it ran through a blocking `system()`);
  `0006` a search starts 1 s after the last key, not with every key (a street search first reads the town's part
  of the map, ~1 s in which no key gets through: the letters lagged); `0007` an arrow moves the map by a quarter of
  the screen (it was half); `0008` the results are drawn once per 150 ms of searching, not after each one (Navit
  drew the whole menu per result, slower as the list grew: 105 house numbers took 9.9 s, 8.3 s of it drawing;
  now ~2 s).
- **For the small screen:** `autozoom_min="24"` (standing or walking a few blocks; Navit's 7 drew a street 100 px
  wide); the route is a blue line on top of the streets, narrower than they are (3–20 px, 40 and 64 at the two
  closest orders; Navit drew it under the streets as a band up to 530 px wide, and narrowed to a street's width
  it hid under motorways); on the map: the next turn's street across the top, the turn and its distance on the left,
  what is left and the arrival time at the bottom, the speed; no zoom buttons (no pointer).
- **Speed** (one zoom / pan series on the phone, CPU ticks): Car with five maps 749; without antialiasing 727;
  Car-simple 631; Car with the Estonia map only 547; Car without the POI layers, one map 176 in practice (most
  steps 0.7 s). So: the POI icons and labels are off in Car and Car-dark (Settings → Display → Layers turns them
  on), and `e72-navit` turns on only the maps whose frame (`<name>.bbox` of `navit/maps.sh`, from Geofabrik's
  `.poly`) holds the location service's position (none or outside all frames: all on; Settings → Maps turns the
  others on for a route abroad). In Car-dark the route was `#15121c`, nearly black on the night map: blue.
- **Configuration** (`navit/navit.xml` → `/usr/share/navit/navit.xml`; Navit's own as `navit.xml.dist`; a
  `~/.navit/navit.xml` replaces it): SDL 320×240 32 bpp, the internal GUI's small profile without the on-screen
  keyboard, on the map the next turn and the distance to it, the street, what is left and the arrival time
  (while a route is set), the speed, zoom buttons for the pointer; the vehicle is NMEA from `/dev/gps0` (the
  location service: GPS, else the Wi-Fi / cell estimate as GGA quality 6), profiles car, car_shortest, bike,
  pedestrian (Settings → Vehicle). The SDL graphics do not scale images: the plain `<name>.png` icons over
  64 px (a 200×200 government building covered half the screen) are replaced by their 32×32 version, the SVGs
  (SDL_image 1.2 cannot read them) are dropped.
- **`e72-navit`** writes `~/.navit/e72/`: one `map-N.xml` per `*.bin` in `/data/maps`, `/card/maps` and `/var/lib/navit/maps`
  (Navit's binfile map takes only the first file of a wildcard), `speech.xml` (espeak-ng in the desktop's
  language; Navit passes the text as one argument, no shell; `active="0"` — Navit runs nothing — unless
  `~/.navit/voice` exists). `LANG` = the desktop's language with the country of
  the network: `e72-cellpos country` (the serving cell's MCC → ISO code) — Navit searches towns in that country
  first (its tracking gives no country); without a cell en_US / uk_UA.
- **Keys:** arrows move the map or the highlight in a menu, Enter (or the trackpad's centre) opens the menu /
  chooses, Esc goes back, Fn+Up / Fn+Down zoom out / in; in a text field Shift+Space switches
  the layout.
- **An address:** Enter → Actions → Town; type the start of the name, the list comes in 1–3 s; Enter highlights
  the first result (↓ / ↑ another), Enter opens it → Streets → the same → House numbers (digits with Fn, as
  printed on the keys) → the same → Set as destination. In a menu the first ↓ highlights its first item.
- **Maps:** `navit/maps.sh <Geofabrik path> [name]` on the PC: the extract (`.md5` checked) into
  `$E72_VAR/dl/maps/`, maptool in the Alpine container → `$E72_VAR/out/navit-maps/<name>.bin`; copy it to
  `/data/maps/` (the card's exFAT data partition: from any computer, `rootfs/sd-data.sh` copies them) or
  `/card/maps/`. Liechtenstein: 3.4 MB extract → 2.7 MB map in 4 s.
- **Checked on the phone (Liechtenstein, a demo vehicle):** the map draws, zoom, menus, town search ("V" →
  Vaduz, Valüna-Säss, ...; Latin input matches only Latin names: Navit has no Cyrillic transliteration),
  coordinates as the destination, a route by car with guidance (next turn, 2.8 km, arrival time, 40 km/h);
  the real configuration reads `/dev/gps0`. **Estonia (98 MB map), a demo vehicle in Tartu:** 12–17 MB RSS;
  standing ~1.5 % CPU, driving at 40 km/h with a route ~58 % (a redraw every second). Maps made on 2026-12-11:
  Estonia 103 MB, Latvia 114, Lithuania 211, Ukraine 803, Poland 1.77 GB (41 min on the PC). Not yet: a drive
  or walk with a GPS fix.

## Battery charge limit (2026-12-06)

- Settings → **Charge limit** `< off (100 %) | 90 | 85 | 80 | 70 | 60 % >`: charge only up to the limit, so that the lithium cell
  ages less. Charging resumes from a level 5 % lower. Saved in `/etc/e72-battery.conf` (`LIMIT=…`) and
  applied when e72shell starts.
- Kernel (e72-kernel, not committed): `rapuyama-battery` — properties `charge_control_end_threshold` (50–100,
  100 = no limit) and `charge_control_start_threshold`; `bq2415x_battery_allows_charge` stops charging at
  `capacity >= end` and allows it again at `capacity <= start` (checked on events and every 10 s).
- From the console: `echo 80 > /sys/class/power_supply/battery/charge_control_end_threshold` (until e72shell
  restarts; permanently — via Settings).

## CPU frequency (2026-12-06, `src/cpu.c`, `utils/e72-cpu.c`)

- Kernel: the `rapuyama-cpufreq` driver (e72-kernel `drivers/cpufreq/rapuyama-cpufreq.c`, node
  `nokia,rapuyama-cpufreq` in `e72.dts`) — 192 / 450 / 597 MHz, the Symbian sequence (`power_resources`).
  At boot the frequency is not changed (the default governor is `userspace`), Symbian's choice stays.
- Modes: **keep** (leave the frequency alone; after a program with its own mode, what was there just before
  it), **auto** (`ondemand`), **low** 192, **mid** 450, **high** 597.
- Settings → **CPU speed** `< Symbian's | auto | low | mid | high >` — the mode for the desktop and for programs without their own
  key; saved in `/etc/e72-cpu.conf` (`MODE=…`), shared with the utility.
- Shortcut: `X-E72-CPU=low|mid|high|auto|keep` — while the program runs (full-screen) or while its
  terminal tab is shown; afterwards the desktop mode again.
- Console: `e72-cpu` (state), `e72-cpu low|mid|high|auto|keep`, `e72-cpu default MODE`, `e72-cpu apply`.
- **Caution:** changing the frequency while the modem is running is not tested yet. At boot, switching 450 → 597
  broke the network (`docs/mobile.md` of the research tree).

## Settings (done, `src/settings.c`)

### Sections (2026-12-06)

The first screen is a list of sections, each with a short summary on the right:

| Section | Hotkey | Summary | Rows |
|---|---|---|---|
| Network | n | Wi-Fi on/off, data on/off or flight mode | Wi-Fi, Wi-Fi networks..., Mobile network, Mobile data, APN |
| GPS and location | g | off, or the position's source and accuracy | Location, GPS receiver, Wi-Fi positioning, Cell positioning, Online lookup (BeaconDB), Report interval, Position and satellites..., OpenCellID token, OpenCellID token from a file..., opencellid.org (browser)..., Update the cell database, Learned by the phone (below, "GPS and location") |
| Display and lights | d | brightness | Brightness, Dim screen after, Then off after, Keyboard light |
| Power | p | MHz, battery %, limit | CPU speed, Charge limit, Battery (read-only: %, V, °C, status) |
| Input | i | trackpad mode | Trackpad (desktop), Trackpad speed |
| Sound | s | volume | Volume (same steps as the side keys), Sound test... |
| Date and time | t | time and zone | Time zone, Date and time, Time source `< auto \| NTP \| GPS \| network \| Symbian >` with the last set, Sync time now (NTP) |
| Language | l | the language name | Interface language `< English \| Українська >` |
| About | a | — | Kernel, Modem (state from `/run/e72-mobile/state`), Memory, Card, Uptime, Desktop build; sensors (below) |

- Enter or → opens a section, Esc (or ← on a row without a value) — back; the first letter of the name —
  jumps straight to the section. `< value >` rows are changed with ←/→ or Enter and **apply immediately**.
- About does not show IMEI/IMSI or other identifiers.
- Wi-Fi networks..., Sound test... and Position and satellites... open their own screens; Esc from there returns to the same Settings section
  (`shell_back()` in `src/main.c`), and from the home screen — to the home screen.
- Rows are `srow_t {icon, label, value(), change(dir), enter()}` tables per section, sections are `ssec_t`.
  A new setting = one row in the table + value/change functions. Config formats did not change.
- Summaries and values are redrawn every 2 s (the same timer as before).

### Sensors in About (2026-12-06)

While About is open, the rows are updated every 0.5 s, in the other sections — every 2 s. IIO devices
are looked up by name in `/sys/bus/iio/devices/*/name`.

| Row | Source | Looks like |
|---|---|---|
| Light | `tsl2563`, `in_illuminance0_input` | `120 lux` |
| Accelerometer | `lis302dl`, `in_accel_{x,y,z}_raw × in_accel_scale` (m/s²) / 9.80665 | `+0.02 -0.98 +0.10 g` |
| Compass | `ak8974`, `in_magn_*_raw × scale` (gauss) × 100 | `x y z  \|B\| uT`, without calibration |
| Battery | power_supply `battery`: temp, voltage_now, current_now | `27.2 C  3.70 V  -120 mA` |
| Charger | `bq24151-0/status`, `usb/online`, `usb/current_max` | `Charging  USB 500 mA` |
| CPU | cpufreq: frequency and governor | `597 MHz  userspace` |
| Wi-Fi signal | `wifi_signal()` (wpa_supplicant) | `-55 dBm` |
| Mobile signal | `cell_peek()`: the latest values from the status bar poll, without its own requests to the modem | `64 %  2G` |

There is no CPU temperature: Linux has no thermal zone or hwmon, and Symbian's `thermalsensor.dll` reads
only the battery sensor (`DThermalSensorHWBTemp`, Gazoo ADC; docs/symbian-drivers.md).

### Interface language (2026-12-06)

Languages: English (default, built in) and Ukrainian. Settings → Language → Interface language
`< English | Українська >` switches at once and writes `/etc/e72-lang.conf` (`LANG=en` / `LANG=uk`).
Screens take the new language on their next draw; the home screen reloads the shortcuts.

- **Strings** are written in English. `_("English text")` → `tr()` (`src/i18n.c`, marked `format_arg`,
  so GCC checks the formats). Hints (`shell_hint`), toasts (`shell_toast`, the format string is
  translated), titles (`status_set_title`) and menu items (`menu_open`) are translated in one place;
  a leading `LV_SYMBOL_*` stays (`tr_label()`; LVGL symbols are U+F000..F8FF, UTF-8 `EF ..`), and
  `Head: value` is translated in parts ("View: grid" → "Вигляд: сітка").
- **Catalog** `gui/e72shell/lang/uk.lang` → `/usr/share/e72/lang/uk.lang`, lines
  `"English text" = "переклад"` with `\n`, `\t`, `\"`, `\\`; `#` comments. Loaded into a hash table
  (FNV-1a, 2048 slots); not found = English. Format strings keep their conversions in order. An old
  catalog is not freed on a switch (LVGL objects may still point at its strings). The entry
  `"@language"` is the language's name in itself, shown in Settings: the code has no Ukrainian text.
- **Checking a catalog:** `gui/e72shell/lang/extract.py lang/uk.lang` (host) lists the strings the
  catalog lacks, and entries not seen in the code (these include strings that reach `tr()` from
  variables: mobile data and modem states, battery status, trackpad and CPU modes, menu values).
- **Menu hotkeys** stay the English letter (the keyboard is Latin), shown dimmed on the right of each
  item.
- **Shortcut names** go through the catalog too (`Name=` stays English, the `.desktop` files have no
  Ukrainian); titles of games and programs are kept. A user shortcut may also carry `Name[uk]=`
  (freedesktop style). Folder names (`Games`) through the catalog.
- **Font:** LVGL's built-in Montserrat has no Cyrillic. `src/fonts.c` renders Montserrat Medium (the TTF
  from the LVGL tree, `scripts/generators/built_in_font`, SIL OFL 1.1, with Cyrillic and Ґ Є І Ї) at
  run time with LVGL's tiny_ttf (`LV_USE_TINY_TTF`), sizes 12/14/20/24, glyph cache 256 each. build.sh
  links the TTF in with `.incbin` (`e72_ttf`, +240 KB). The LVGL symbols are not in the TTF: tiny_ttf
  reports a missing glyph and LVGL takes it from the `fallback`, the built-in `lv_font_montserrat_*`.
  The terminal font (PSF) is separate and has its own Cyrillic.

### Row details

- **Time zone:** a list from tzdata (`/usr/share/zoneinfo`, the `tzdata` package in the rootfs), filtered by typing letters
  ("new york" finds America/New_York), with the current offset next to it. Selecting writes `/etc/TZ` (zone name, musl
  finds the file itself) and `/etc/localtime`, deletes `/etc/TZ.e72auto` — boot no longer replaces the zone with
  the offset from Symbian. Terminal tabs that are already open keep the old TZ.
- **Date and time:** fields year-month-day hours:minutes, ←/→ field, ↑/↓ ±1, Fn ↑/↓ ±10, Enter to set.
  No RTC: manually set time lasts until reboot (then — from Symbian or NTP).
- **Sync time now (NTP):** `ntpd -q`, up to 20 s.

### Wi-Fi, mobile network, mobile data

Network section (←/→ or Enter switches immediately):
- **Wi-Fi** `< on / off >`: the same as Menu → Wi-Fi off/on in the Wi-Fi application (`wifi_power()` in `src/wifi.c`:
  `TERMINATE` wpa_supplicant, udhcpc, `wlan0` down). Not remembered: boot always turns Wi-Fi on (it is
  the SSH access). Turning it off drops SSH over Wi-Fi.
- **Mobile network** `< on / off >` — flight mode (`RADIO=` in `/etc/e72-mobile.conf`). It is carried out by
  `e72-gprsd`: `MTC_STATE_REQ` (resource 0x15, `01 0a 00` = RF_INACTIVE, `01 01 00` = NORMAL, reply `64 00`) —
  the same request boot uses to turn the radio on; not persisted in the modem, the network mode (GSS) is not touched.
  Applied after the boot step (`registered`/`not-registered`), remembered. In the status bar a grey `off`
  replaces 2G. After turning on, the first data attempt is after 20 s (registration); on the phone the internet came back
  after ~24 s.
- **Mobile data** and **APN** — below.

### Mobile data (`utils/e72-gprsd.c`)

- Settings → **Mobile data** `< on / off >` (state next to it: connected, connecting..., no data, retrying, no
  network, modem off) and **APN** (Enter — editor: letters, digits, `. - _`; Enter to save, Esc to cancel).
  Writes `/etc/e72-mobile.conf` (`DATA=on|off`, `APN=...`; defaults on and `internet`), SIGHUP to the daemon.
- `/usr/bin/e72-gprsd` — a daemon in C. It is started by the modem boot script (`cell-boot/0003`) right after
  `e72rt`; if it is not running, Settings starts it.
  - Waits for `registered` (or `not-registered`: attach will settle registration) in `/run/e72-mobile/state`, runs
    `e5gprs <APN>` (a copy in `/run/e72-mobile/`) and parses its output (`IFNAME`, `IP`, `DNS1/2`,
    `CONTEXT ACTIVE`).
  - Configures the interface via netlink: /32 address, up, default route **metric 600**. Wi-Fi (udhcpc,
    metric 0) takes precedence while it is up; without it traffic goes through `gprs0`.
  - The operator's DNS is written to `/etc/resolv.conf` only while nobody else has a default route.
    The previous file is restored when data drops (unless Wi-Fi dhcp wrote its own).
  - Connection loss: `e5gprs` exits with code 3 (`cell/0019`: context deactivation by the network, detach, the Phonet
    channel disappeared). Retry after 10 s, then twice as long, up to 5 min; after 5 s if the connection had held for
    a minute or longer before that. No context within 180 s — restart.
  - APN change or off — `e5gprs` tears down the context (SIGTERM → deactivate).
  - Files: `/run/e72-gprsd.state` (`off | no-modem | no-network | connecting | on <if> | retry <s> | sim-lost | radio-off`;
    `sim-lost`: the firmware lost the SIM until a reboot (e72rt's `sim-stalled`: an RX FIFO overflow, or a card that
    stopped answering), no new attempts — the 2G/3G mark turns orange, Settings says "SIM lost: reboot", and the desktop
    asks once with a buzz: "SIM lost: restart now" (back in Linux in about a minute) or later),
    `/run/e72-gprsd.log` (`e5gprs` output, private: it contains the address from the network), `/run/e72-gprsd.pid`.
  - The policy is the same as the upstream E5 `mobile` script (metric 600, DNS only without Wi-Fi), but in C.
- Testing on a PC: build with `-DETC=... -DVAR_RUN=... -DE5GPRS_CARD=...` and a fake `e5gprs` in
  `unshare -rn` (dummy `gprs0`/`wlan0`). Passing: connect, loss and retry, Wi-Fi appearing and disappearing,
  APN change, off, network rejection, modem stop.

### Screen and keyboard backlight

- `/bin/e72-lights` — a daemon in C (`utils/e72-lights.c`, replaces the upstream shell loop on the SD rootfs; one
  process, poll on the keyboard, no forks; re-reads the config on SIGHUP, pid in `/run/e72-lights.pid`): on a key press — light, after
  DIM s — the screen dims and the keyboard light goes off, after another OFF s — the screen light is off (`gazoo-pwm0` = 0).
- **Lights on the E72** (found with the `bltest` test on the phone): **screen = `gazoo-pwm0`** (0–127; on the E5 this was the
  keyboard), **keyboard = LP5523** on "HS I2C port 3" (0x33, PWM channels 0–3, registers 0x16–0x19; Symbian
  leaves it on), **trackpad (Navi) = LP5523 D7 and D8** (PWM registers 0x1c–0x1d, current 10 mA as Symbian sets it; checked on the phone). The panel's DCS brightness
  (`backlight/panel`) has almost no effect on the light — we keep it at 255. Panel sleep (`fb0/blank`) is not used:
  after it the backlight did not come back. busybox `i2cset` — register in hex only!
- Settings → Brightness (auto from the light sensor / 20…255), Dim screen after, Then off after
  (including never), Keyboard light (auto = off in bright light / on / off), Notification light (on / off). ←/→ — applied immediately:
  `/etc/e72-lights.conf` is written and the daemon re-reads it (SIGHUP; started if it is not running).

## Rule: C/C++ on the phone

Everything system-level that runs on the phone is in C/C++ (static, docker build toolchain): `gui/e72shell`,
`utils/*.c` (`e72-lights`, `e72key`). Python on the phone is only a package for the user. Hot paths without
shell loops with forks. One-off shell commands (`wifi`, `bat`, `vib`) are acceptable. Python tools in
`tools/` run on the host (e72sh, e72put, e72shot) or at build time (bdf2psf).

## Unified application control

| Key | Everywhere |
|---|---|
| **red, hold 0.7 s** | **close the current application** (terminal tab — SIGHUP to the group; full-screen program — SIGTERM, after 2 s SIGKILL; built-in — back home). Short press — Delete, as before |
| one-touch | in a full-screen program — to the background; on the shell's screens — to the only other place (home ↔ terminal) or the list of terminal tabs, programs in the background and Home |
| Menu | menu of the current application |
| Esc (left soft key) | back / cancel in shell windows (in the terminal it goes to the program) |

## Terminal (done, `src/term.c`)

- **libvterm 0.3.3** (MIT) parses escape sequences, `forkpty` — a shell or the shortcut's program,
  cells are drawn into an LVGL canvas with a PSF font from `/usr/share/e72/fonts` (Terminus built from source: Latin,
  Cyrillic, box drawing, « » „ “ … № €, 1356 glyphs; without it Alpine's 256-glyph console cut from
  `/usr/share/consolefonts`). `TERM=xterm-256color`, 256 colours, alternate screen (mc, htop, less).
- Fonts (Menu → Font, cycling, remembered in `~/.config/e72shell/termfont`): 4×6 → 80×37 (games), **5×8 → 64×27**, 6×10 → 53×22
  (X11 misc-fixed, public domain, BDF → PSF2 `fonts/bdf2psf.py`, installed into `/usr/share/e72/fonts`),
  6×12 → 53×18 (Terminus, default), 8×14 → 40×15, 8×16 → 40×13.
- Colours: `/etc/profile.d/e72-colors.sh` — coloured prompt (host green, path blue, `#` red),
  `ls`/`grep --color=auto`.
- Up to 8 tabs, each with its own 1000-line history.

| Keys | Action |
|---|---|
| Shift, ↑ / ↓ | scroll history by a line |
| Shift, Fn, ↑ / ↓ | by a page |
| any other key | return to the bottom and pass the key to the program |
| Shift, ← / → | previous / next tab |
| Menu | menu: New tab (n), Close tab (c), Next tab (x), Font (f), Home (h) |
| one-touch key | home screen ↔ terminal |
| Ctrl, letter | control character (Ctrl, C = interrupt) |

- A shortcut with `Terminal=true` opens a new tab with the program. Exit code 0 — the tab closes;
  otherwise `[exit N]` is shown, any key closes it. `exit` in the shell closes the tab. The last
  closed tab → home screen.
- Copy/paste — later.

## Trackpad (optical Navi) — done, `src/ofn.c`

- Avago ADBS-A320 sensor on i2c0 (0x20032200) address 0x33; Symbian leaves it in shutdown — the shell
  wakes it up (SHUTDOWN gpio13=0, RESET pulse on gpio14), ID 0x83, init from ofn.dll. Motion: 3 bytes from 0x82.
  The sensor's Y axis points up (`invy=1`). Counts are small (|Δ|≈1–3 per read, ±18 maximum).
- Modes: **arrows** (sliding = arrow keys, `step` counts per arrow), **pointer** (cursor, Navi center =
  click; 1:1, acceleration ×2/×3 on fast movements), **off**.
- **Desktop** (home screen, Wi-Fi, Settings): mode from Settings → Trackpad (desktop), off by default.
- **An application** sets its own mode in the shortcut: `X-E72-Trackpad=pointer|arrows|off|desktop`. **Without the key — off**
  (since 2026-12-06; previously it was the desktop mode, and the touchpad got in the way in programs that don't need it). mc and htop use arrows. To a full-screen program
  the shell hands the trackpad over as a **virtual mouse via uinput** ("E72 optical navi": REL_X/REL_Y, BTN_LEFT
  = Navi center, arrow keys in arrows mode) — requires a kernel with `INPUT_UINPUT` (present in `e72_defconfig`). Terminal tabs:
  arrows/off (mouse in the terminal — later, via libvterm mouse reporting).
- Example: the **Sketch** shortcut (`e72shell --sketch`, `X-E72-Trackpad=pointer`) — drawing: Navi center —
  pen up/down, r g b w — colour, c — clear, Esc — exit.
- Settings → **Trackpad speed** 1–5 (default 3): pointer ×0.5/0.75/1/1.5/2 (the remainder accumulates in
  1/4 px), arrows — 40/32/24/18/12 counts per arrow.
- File `~/.config/e72shell/ofn`: mode, swap, invx, invy, speed. Raw Δ: `/tmp/ofn.log`.
- Trackpad backlight (LP5523 D7, D8) — the notification light: `e72-lights` flashes it once every 3 s while the screen is
  dimmed or off and there is an unread SMS or a missed call not seen yet (Settings → Notification light).

## Stages

Done: stage 1 (skeleton: status bar, home screen with 3 views + search, shortcuts, menu, launching full-screen
programs), time from Symbian (patch `0002`) — tested on the phone 2026-12-03, except the loader (requires
reinstalling `linuxe72.sis`).


1. e72shell skeleton: status bar (clock, battery, Wi-Fi), home screen from `.desktop`, launching external programs.
2. Terminal (libvterm, history, tabs); `Terminal=true` shortcuts open in it.
3. Wi-Fi manager + wpa_supplicant autostart + DHCP.
4. Time: NTP; then passing the time from Symbian via the loader.
5. Cursor: mode A; in parallel — research of the optical sensor (B).
6. ~~GUI autostart at boot~~ (done 2026-12-07, `e72_gui` in init.sh; see sdcard.md, automatic boot), settings (brightness, time zone, screen blanking).
