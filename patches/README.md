**English** | [Українська](README.uk.md)

# e72-linux patches

The kernel is no longer patched here: it is built from a separate repository
[e72-kernel](https://github.com/pahomov-and/e72-kernel) (branch `e72`, directory `../e72-kernel`, `E72_KERNEL`).
All kernel changes, dts and config are commits there.

What remains here are changes to the `fluffleswaffles/rapuyama-linux` tree (the wrapper: Symbian loader, initramfs,
modem runtime), which `scripts/build-all.sh` applies on top of the NathansLab port:

| Group | Applies to | When it is applied |
|---|---|---|
| `e72/` | Symbian loader (`linux/stage0`), initramfs (`linux/initramfs`) | `step_patches`, once (marker in `.e72-linux-patches/`) |
| `cell/` | modem runtime `linux/e5-cell` (e72rt, e5gprs, e72mem) | `step_cell`, once; part of `e72mem` — every time |
| `cell-boot/` | modem boot script `e72-mobile-boot.sh` | `step_cell`, every time, onto a fresh copy |

Moved to e72-kernel (2026-12-06) and removed from here: `e72/0001`, `0003`, `0006` (dts: rootfs on SD,
optical navigator, side keys), `e72/0005` (uinput in the config), `e72/0007` (CPU frequency 597 MHz),
`cell/0002` (SIM bridge: PMIC 2.04, `pmic_learn`), `cell/0020` (cell kernel: PREEMPT and HZ=1000).
