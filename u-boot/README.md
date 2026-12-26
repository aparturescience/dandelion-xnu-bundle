# HakiOS-Only U-Boot for Xiaomi Redmi 9A (`dandelion`)

Standalone **U-Boot** (chainloaded via `uniLoader` as Android `boot.img` v2) configured **exclusively for HakiOS** (no Android/Linux/UEFI multi-boot clutter).

## Boot Behavior

1. On power-on, stock MediaTek LK loads `boot-uboot-hakios.img` → `uniLoader` → `U-Boot` (`0x60000000`).
2. After a **3-second** countdown (or immediately on `Power`), `boot_hakios` loads:
   - `/hakios/shim.Image` → `0x50080000`
   - `/hakios/dandelion-xnu.dtb` → `0x58000000`
   - `/hakios/dandelion.payload` → `0x59000000`
   from eMMC `cache` partition first, falling back to microSD partition 1 (`mmc 1:1`), and executes `booti` with `fdt_high=0xffffffffffffffff` and `initrd_high=0xffffffffffffffff`.
3. `Vol+` / `Vol-` / `Power` can select `Hardware & Storage Info`, `Reboot to Recovery` (writes Android BCB `boot-recovery` to `para` without touching `recovery`), `Reboot`, or `Power Off`.

## Build From Source

```bash
./build_uboot.sh
```

Output: `prebuilt/boot-uboot-hakios.img` (~490 KB).

## Flash to `boot`

```bash
# Fastboot:
fastboot flash boot prebuilt/boot-uboot-hakios.img

# Or from Recovery (OrangeFox/TWRP):
adb push prebuilt/boot-uboot-hakios.img /tmp/boot-uboot-hakios.img
adb shell 'dd if=/tmp/boot-uboot-hakios.img of=/dev/block/by-name/boot bs=4096 && sync'
```

> Never flash anything to `recovery` — keep OrangeFox/TWRP intact for recovery & ADB log pulls.
