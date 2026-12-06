[English](README.md) | **Українська**

# Патчі e72-linux

Ядро тут більше не патчиться: воно збирається з окремого репозиторію
[e72-kernel](https://github.com/pahomov-and/e72-kernel) (гілка `e72`, каталог `../e72-kernel`, `E72_KERNEL`).
Усі зміни ядра, dts і конфігурація — це коміти там.

Тут залишилися зміни до дерева `fluffleswaffles/rapuyama-linux` (обв'язка: завантажувач Symbian, initramfs,
runtime модема), які `scripts/build-all.sh` накладає поверх порту NathansLab:

| Група | До чого | Коли накладається |
|---|---|---|
| `e72/` | завантажувач Symbian (`linux/stage0`), initramfs (`linux/initramfs`) | `step_patches`, один раз (маркер у `.e72-linux-patches/`) |
| `cell/` | runtime модема `linux/e5-cell` (e72rt, e5gprs, e72mem) | `step_cell`, один раз; частина `e72mem` — щоразу |
| `cell-boot/` | завантажувальний скрипт модема `e72-mobile-boot.sh` | `step_cell`, щоразу на свіжу копію |

Перенесено в e72-kernel (2026-12-06) і звідси видалено: `e72/0001`, `0003`, `0006` (dts: rootfs на SD,
оптичний навігатор, бічні клавіші), `e72/0005` (uinput у конфігурації), `e72/0007` (частота CPU 597 МГц),
`cell/0002` (міст SIM: PMIC 2.04, `pmic_learn`), `cell/0020` (ядро cell: PREEMPT і HZ=1000).
