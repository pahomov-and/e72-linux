[English](sdcard.md) | **Українська**

# Linux на SD-карті (rootfs на ext4)

Карта одна, на ній два розділи:

| Розділ | ФС | Мітка | Що | Хто бачить |
|---|---|---|---|---|
| p1 (перший!) | FAT32 | `E72CARD` | `Image`, `e72.dtb`, `*.sis` + звичайні файли Symbian | Symbian (`E:`), Linux (`/card`) |
| p2 | ext4 | `e72root` | rootfs Alpine armhf + `/swapfile` (1 ГіБ) | лише Linux (`/`) |

- **p1 обов'язково FAT32 і перший, таблиця розділів MBR.** Якщо Symbian не змонтує карту, він вимикає їй живлення,
  і Linux її не побачить. Завантажувач LinuxE72 читає `E:\Image` і `E:\e72.dtb` саме з p1.
- Ядро завантажується з параметром `e6.root=/dev/mmcblk0p2` (dts у e72-kernel, `arch/arm/boot/dts/nokia/e72.dts`).
  `init.sh` монтує p2 і виконує `switch_root`. **Немає p2 або на ньому немає `/init` → залишається initramfs**:
  стара карта без p2 працює, як і раніше.
- Своп: спочатку zram (швидкий), потім `/swapfile` на карті (`init.sh`).

## Збирання

```sh
./build.sh            # ядро, dtb, .sis
./build.sh rootfs-sd  # → ../var/out/rootfs/e72-rootfs.tar.gz
```

Пакети: `rootfs/packages.txt` (Alpine v3.24 armhf). Поверх них: `/init`, `init.sh`, BusyBox і скрипти E72 з initramfs
(але не його урізані бібліотеки Alpine), а також `wifi`, `font`, `ssh-server`, `tailnet` і `rootfs/overlay/`.
`/etc/passwd` береться з Alpine, рядок root — з E72.

## Запис карти (на хості, потрібен sudo, **стирає карту**)

```sh
lsblk -o NAME,SIZE,MODEL,TRAN,RM        # знайти карту: RM=1, правильний розмір
rootfs/mksd.sh /dev/sdX                 # p1 FAT32 4 ГіБ + p2 ext4 решта
rootfs/mksd.sh /dev/sdX 8GiB            # інший розмір FAT
SWAP_SIZE=0 rootfs/mksd.sh /dev/sdX     # без swapfile
```

Захист у скрипті: лише цілий знімний диск, не розділ, не диск із коренем системи. Перед стиранням потрібно ввести ім'я
пристрою. Розділи карти, змонтовані на хості, скрипт відмонтовує сам.

## Перше завантаження з карти

> ⚠️ **RomPatcher+ і LinuxE72 мають бути встановлені в пам'ять телефона (C:), а не на карту.** Застосунки,
> встановлені на E:, зникають з меню після заміни карти. Якщо RomPatcher+ був на старій карті, його патчі
> (Install Server RP+, Open4All RP+) перестають застосовуватися під час запуску, і встановлення `linuxe72.sis` завершується
> помилкою «Оновлення не вдалося». Як виправити: встановити RomPatcher+ на C:, увімкнути обидва патчі через «Add to Auto»,
> видалити старий запис LinuxE72 у менеджері застосунків і знову встановити `linuxe72.sis` на C:.

1. Вставте карту в телефон, Symbian бачить її як `E:`.
2. Встановіть `E:\linuxe72.sis` (якщо LinuxE72 уже встановлено з тим самим сертифікатом, перевстановлювати не обов'язково).
3. Запустіть LinuxE72. У `dmesg` має бути `switching to the rootfs on /dev/mmcblk0p2`, а `mount` показує `/` на mmcblk0p2.
4. Мережа: `wifi scan` → `wifi '<SSID>' '<пароль>'`, потім `apk update && apk add <пакет>`.

Пароль root на rootfs не задано (в Alpine: заблоковано). Щоб входити через ssh: `passwd`, потім `ssh-server on`.
