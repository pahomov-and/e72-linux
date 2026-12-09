[English](build.md) | **Українська**

# Збирання Linux для Nokia E72 у Docker

Усе збирається всередині контейнера; з хоста його запускає `build.sh` із ціллю:

```sh
./build.sh            # усе: Image, e72.dtb, linuxe72/e72logs/e72dump.sis → ../var/out/
```

Команди:

| Команда | Що робить |
|---------|-----------|
| `./build.sh` / `./build.sh all` | `.sis` + initramfs + ядро + rootfs для SD-карти → `out/` |
| `./build.sh sis` | лише застосунки Symbian |
| `./build.sh kernel` | лише ядро + dtb (разом з initramfs) |
| `./build.sh cell` | ядро зі стеком модема (`e72_cell_defconfig`), e72rt, модулі, скрипти → `out/cell/` |
| `./build.sh gui` | робочий стіл e72shell і утиліти на C → `out/gui/` |
| `./build.sh sdl` | SDL2 на фреймбуфері, DOSBox, ScummVM → `out/gui/sdl`, `out/gui/games` |
| `./build.sh rootfs-sd` | ядро, робочий стіл, SDL і rootfs для SD-карти → `out/rootfs/e72-rootfs.tar.gz` |
| `./build.sh browser` | NetSurf (власний контейнер на Alpine) → `out/gui/browser/` |
| `./build.sh status` | що завантажено і що зібрано |
| `./build.sh shell` | bash усередині контейнера (налагодження) |
| `./build.sh gui-bench` | вимірювання LVGL → `out/gui/lvgl-bench-{16,32}` |
| `./build.sh clean` | видалити робоче дерево ядра (`dl/` і `out/` залишаються) |
| `./build.sh image` | перезібрати docker-образ |

## Файли

| Шлях (у репозиторії) | Що |
|------|-----|
| `docker/Dockerfile` | образ `e72-linux-build` (Debian bullseye): залежності GCCE, python2, `gcc-arm-linux-gnueabi` + armel libc, `gcc-arm-none-eabi`, dtc |
| `docker/compose.yaml` | сервіс `build` і монтування |
| `build.sh` | запуск із хоста (UID/GID хоста, шляхи `E72_VAR`/`E72_PRIVATE`/`E72_REPO`, клонування порту, якщо його немає) |
| `scripts/build-all.sh` | кроки збирання всередині контейнера (монтується, можна змінювати без перезбирання образу) |

## Змонтовані теки (усі поза репозиторієм)

| Хост (за замовчуванням) | Контейнер | Що |
|------|-----------|-----|
| `../var/dl/` | `/dl` | **кеш завантажень**: GCCE 4.6.3, BusyBox, пакети Alpine, git-клони `rapuyama-linux`, `lv_port_linux`. Завантажується один раз |
| `../var/out/` | `/out` | **результат**: `Image`, `e72.dtb`, `e72-level.dtb`, `*.sis`, `SHA256SUMS`, `BUILDINFO.txt`; `cell/` (ядро зі стеком модема), `gui/` (робочий стіл, утиліти, SDL, ігри, браузер), `rootfs/` (rootfs для SD-карти) |
| `../var/work/` | `/work` | робочі дерева (`rapuyama-linux` з форку + підмодулі, збирання ядра, `lvgl-bench`) |
| `../private/keys/` | `/keys` | сертифікат підпису `.sis` (RSA-1024/SHA-1). Порожньо → буде згенеровано. **Приватне** |
| `../private/fw/` | `/fw` (ro) | `ti-connectivity/wl1251-{fw,nvs}.bin` — необов'язково: якщо є, вбудовуються в ядро. Без них завантажувач бере їх з ROM телефона на карту під час першого завантаження. **Приватне** (MAC) |
| `../ext/nokia-e72-linux` | `/e72` (ro) | порт E72 (NathansLab): з нього ще використовується лише патч ensymble |
| `../e72-kernel` | `/kernel` (ro) | ядро (`E72_KERNEL`) |
| `../rapuyama-linux` | `/rapuyama` (ro) | завантажувач Symbian, initramfs, середовище модема (`E72_RAPUYAMA`) |
| `scripts/`, увесь репозиторій | `/scripts`, `/repo` (ro) | наші скрипти й вихідні коди |

Перевизначення: `E72_VAR=… E72_PRIVATE=… E72_REPO=… E72_KERNEL=… E72_RAPUYAMA=… ./build.sh`. Мітки `:z` потрібні для SELinux у Fedora.
Контейнер працює під UID/GID хоста.

## Що збирається

1. GCCE 4.6.3 з archive.org (перевірка SHA-256) → `dl/toolchains/gcce`.
2. `fluffleswaffles/rapuyama-linux` @ `2e30eb9` + 4 підмодулі → `dl/git/rapuyama-linux`: лише кеш підмодулів
   (ensymble, elf2e32_next, два дерева вихідних кодів Symbian).
3. `work/rapuyama-linux`: клон робочої копії форку `../rapuyama-linux` (github.com/pahomov-and/rapuyama-linux,
   гілка `e72`: upstream + порт E72 від NathansLab + наші зміни, як коміти) зі скопійованими підмодулями та патчем
   ensymble з порту. Кожне збирання бере її HEAD і накладає незакомічені зміни, так само як для ядра.
4. `elf2e32_next` з вихідних кодів, мости тулчейну, сертифікат у `driver/sis/`.
5. `.sis`: `tramp_boot.hdr`, `tramp_scatter.hdr`, `driver/stage-e5`, потім `build_app.sh` ×3 (ensymble через python2).
6. BusyBox + користувацький простір Alpine v3.22 armhf (`e72-rootfs.sh`).
7. Ядро 6.12 з **e72-kernel** (`../e72-kernel`, `E72_KERNEL`; github.com/pahomov-and/e72-kernel, гілка
   `e72`, монтується в контейнер як `/kernel` лише для читання): `make e72_defconfig` (крок `kernel`) або
   `e72_cell_defconfig` (крок `cell`) у `work/kbuild-e72` / `work/kbuild-e72-cell`, а також те, що залежить від машини:
   initramfs (список будує `gen_initramfs` у `build-all.sh`, стиснення xz) і прошивка wl1251 з `private/fw`, якщо вона там є
   → `Image` (≤16 МБ, інакше збирання завершується з помилкою), `nokia/e72.dtb`, `e72-level.dtb`; для cell — `e72-cell.dtb`,
   `e72-3g.dtb` (+ `e5.mobile=1`), модулі. Коміт ядра записується в `out/BUILDINFO.txt` (`describe --dirty`).

8. Окремі цілі: робочий стіл і утиліти на C (`gui`), SDL2 з DOSBox і ScummVM (`sdl`), rootfs для SD-карти
   (`rootfs-sd`, `rootfs/mkrootfs.sh`), NetSurf (`browser`, власний контейнер на Alpine, `browser/make.sh`).

Проблеми збирання завантажувача upstream на Fedora (SELinux, мости GCCE/elf2e32, платформа kbuild, `tramp_boot.hdr`,
SHA-1) враховано у скриптах — нічого вручну робити не потрібно.

⚠️ Файли `.sis` містять код upstream без ліцензії — не поширюйте їх. `Image` з вбудованим Wi-Fi містить
код Nokia/TI і ваш MAC — його також не публікуйте.
