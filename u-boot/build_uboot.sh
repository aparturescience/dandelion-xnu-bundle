#!/usr/bin/env bash
set -euo pipefail

# Build a clean HakiOS-only U-Boot + uniLoader Android boot.img (v2) for Xiaomi Redmi 9A (dandelion).
# Requirements: git, clang, ld.lld, llvm-{ar,nm,objcopy,objdump,strip}, mkbootimg, cpio, gzip, make

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK_DIR="${WORK_DIR:-$SCRIPT_DIR/work}"
UBOOT_SRC="${UBOOT_SRC:-$WORK_DIR/u-boot-src}"
UBOOT_OUT="${UBOOT_OUT:-$WORK_DIR/u-boot-out}"
UNILOADER_SRC="${UNILOADER_SRC:-$WORK_DIR/uniLoader-src}"
OUT_IMG="${OUT_IMG:-$SCRIPT_DIR/prebuilt/boot-uboot-hakios.img}"

mkdir -p "$WORK_DIR" "$(dirname "$OUT_IMG")"

if [[ ! -d "$UBOOT_SRC/.git" ]]; then
    echo "=== [1/4] Cloning U-Boot (2b2a68fd) and applying dandelion + HakiOS-only files ==="
    git clone --depth=1 https://github.com/u-boot/u-boot.git "$UBOOT_SRC"
    git -C "$UBOOT_SRC" fetch --depth=1 origin 2b2a68fd || true
    git -C "$UBOOT_SRC" checkout -f 2b2a68fd || true
    git -C "$UBOOT_SRC" apply "$SCRIPT_DIR/patches/0001-mt6765-dandelion-upstream.patch"
fi

# Always sync HakiOS-only board files (dandelion.env, DTS, defconfig, drivers)
cp -a "$SCRIPT_DIR/files/"* "$UBOOT_SRC/"

echo "=== [2/4] Building U-Boot (xiaomi_dandelion_defconfig) ==="
make -C "$UBOOT_SRC" O="$UBOOT_OUT" ARCH=arm LLVM_IAS=1 \
    CC="clang --target=aarch64-linux-gnu" \
    LD=ld.lld AR=llvm-ar NM=llvm-nm \
    OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip \
    xiaomi_dandelion_defconfig

make -C "$UBOOT_SRC" O="$UBOOT_OUT" ARCH=arm LLVM_IAS=1 \
    CC="clang --target=aarch64-linux-gnu" \
    LD=ld.lld AR=llvm-ar NM=llvm-nm \
    OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip \
    -j"$(nproc)"

if [[ ! -f "$UNILOADER_SRC/Makefile" ]]; then
    echo "=== [3/4] Cloning uniLoader (dbd56af6e) and applying patch ==="
    git clone https://github.com/evilMyQueen/uniLoader.git "$UNILOADER_SRC"
    git -C "$UNILOADER_SRC" checkout -f dbd56af6e
    git -C "$UNILOADER_SRC" apply "$SCRIPT_DIR/uniloader/uniLoader.patch"
fi

printf "" | cpio -H newc -o --quiet | gzip -9 > "$WORK_DIR/empty.ramdisk"
mkdir -p "$UNILOADER_SRC/blob"
cp "$UBOOT_OUT/u-boot.bin" "$UNILOADER_SRC/blob/Image"
cp "$UBOOT_OUT/arch/arm/dts/mt6765-xiaomi-dandelion.dtb" "$UNILOADER_SRC/blob/dtb"
cp "$WORK_DIR/empty.ramdisk" "$UNILOADER_SRC/blob/ramdisk"

make -C "$UNILOADER_SRC" ARCH=aarch64 LLVM=1 CROSS_COMPILE=aarch64-linux-gnu- clean >/dev/null
cp "$SCRIPT_DIR/uniloader/uniLoader.config" "$UNILOADER_SRC/.config"
make -C "$UNILOADER_SRC" ARCH=aarch64 LLVM=1 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)"

echo "=== [4/4] Packing Android boot image v2 -> $OUT_IMG ==="
mkbootimg \
    --header_version 2 \
    --pagesize 2048 \
    --base 0x40000000 \
    --kernel_offset 0x00080000 \
    --ramdisk_offset 0x11b00000 \
    --tags_offset 0x07880000 \
    --dtb_offset 0x07880000 \
    --kernel "$UNILOADER_SRC/uniLoader.gz" \
    --ramdisk "$WORK_DIR/empty.ramdisk" \
    --dtb "$SCRIPT_DIR/uniloader/stock_recovery_real_dtb.img" \
    --cmdline "bootopt=64S3,32N2,64N2" \
    -o "$OUT_IMG"

ls -lh "$OUT_IMG"
sha256sum "$OUT_IMG"
