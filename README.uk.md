[English](README.md) | **Українська**

# e72-linux

Linux 6.12 на **Nokia E72** (RM-530, SoC RapuYama, ARM1176), що завантажується з робочої
Symbian як застосунок — у флеш-пам'ять телефона нічого не записується. Побудовано на основі
[NathansLab/nokia-e72-linux](https://github.com/NathansLab/nokia-e72-linux) і
[fluffleswaffles/rapuyama-linux](https://github.com/fluffleswaffles/rapuyama-linux).

Цей репозиторій додає:
- **збирання всього однією командою в Docker** (ядро + initramfs, завантажувач Symbian `.sis`);
- **видобування прошивки Wi-Fi, що працює на fw 091.003** (`tools/e72-wlan-extract.py`);
- (у роботі) **rootfs Alpine armhf на SD-карті** і **графічний інтерфейс на основі LVGL**.

## Структура

| Шлях | Що |
|---|---|
| `build.sh` | точка входу на хості |
| `docker/` | образ для збирання (Debian bullseye: GCCE, python2, крос-компілятори ARM) + compose |
| `scripts/` | кроки збирання, що виконуються в контейнері |
| `patches/` | наші зміни поверх upstream |
| `rootfs/` | rootfs для SD-карти (Alpine armhf) |
| `gui/` | бенчмарк LVGL і лаунчер |
| `tools/` | інструменти для хоста (оболонка через USB serial, видобування Wi-Fi) |
| `device/` | невеликі статичні утиліти, що працюють на телефоні |
| `docs/` | документація |

У цьому репозиторії немає нічого, що належить виробникам. Завантаження, дерева збирання й результати потрапляють у
`../var/`; ваш ключ підпису, прошивка Wi-Fi (містить ваш MAC) і дампи RAM — у
`../private/` (перевизначаються через `E72_VAR`, `E72_PRIVATE`).

## Швидкий старт

```sh
./build.sh            # → ../var/out/: Image, e72.dtb, linuxe72.sis, e72logs.sis, e72dump.sis
```

Далі див. `docs/build.md`. Не поширюйте зібрані `.sis` (код upstream без ліцензії)
або `Image` з вбудованою прошивкою Wi-Fi.

## Стан (fw 091.003)

Завантажується; працюють дисплей, клавіатура, оболонка через USB serial, батарея/заряджання, датчик освітленості, SD-карта і secure
watchdog. Прошивку Wi-Fi видобуто й вбудовано, ще не перевірено. Немає модема, звуку, Bluetooth, камери.

Ліцензія: MIT (наші скрипти), див. `LICENSE`.
