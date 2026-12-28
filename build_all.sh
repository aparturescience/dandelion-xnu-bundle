#!/usr/bin/env bash
set -euo pipefail

ROOT="/home/userxd/redmi-main/HakiOS"
ANGEL="$ROOT/ios-angelican"
SHIM="$ANGEL/shim"
BUNDLE="$ROOT/dandelion-xnu-bundle"
OUT="$ROOT/out"
XNU_DTB_SRC="/home/userxd/redmi-main/out/kernel-dandelion-android/arch/arm64/boot/dts/mediatek/mt6762g-xiaomi-dandelion.dtb"
KERNEL="$BUNDLE/xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765"
ADT_SRC="$BUNDLE/extras/dandelion-kernel.adt"

mkdir -p "$OUT" "$SHIM/out/obj_clang"

echo "=== [1/4] Building bare-metal shim.Image with clang + ld.lld ==="
cd "$SHIM"
FLAGS=(
    -O2
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fno-pic
    -fno-pie
    -nostdlib
    -mgeneral-regs-only
    -mstrict-align
    -Wall
    -Wextra
)

OBJS=()
C_OBJS=()
for f in *.S *.c; do
    o="out/obj_clang/${f%.*}.o"
    clang --target=aarch64-linux-gnu "${FLAGS[@]}" -c "$f" -o "$o"
    OBJS+=("$o")
    [[ "$f" == *.c ]] && C_OBJS+=("$o")
done

ABS_RELOCS=0
for o in "${C_OBJS[@]}"; do
    c=$(llvm-readelf -r "$o" | grep -c 'R_AARCH64_ABS64' || true)
    ABS_RELOCS=$((ABS_RELOCS + c))
done
if (( ABS_RELOCS != 0 )); then
    echo "ERROR: $ABS_RELOCS R_AARCH64_ABS64 relocations found!" >&2
    exit 1
fi

clang --target=aarch64-linux-gnu -fuse-ld=lld "${FLAGS[@]}" \
    -static -Wl,--build-id=none -Wl,-T,start.ld -Wl,-N -Wl,-Map,out/shim-clang.map \
    "${OBJS[@]}" -o out/shim-clang.elf

llvm-objcopy -O binary out/shim-clang.elf out/shim-clang.Image
END_HEX=$(llvm-nm -n out/shim-clang.elf | awk '$3 == "_end" { print $1; exit }')
truncate -s $((16#$END_HEX)) out/shim-clang.Image
cp out/shim-clang.Image "$OUT/shim.Image"
ls -lh "$OUT/shim.Image"

echo "=== [2/4] Copying dandelion-xnu.dtb (cluster 1 marked small-core) ==="
cp "$XNU_DTB_SRC" "$OUT/dandelion-xnu.dtb"
# Cluster 1 (cpu4-7) runs at 1500 MHz vs cluster 0's 2000 MHz: mark it as a slower core
# so XNU's scheduler pairs each slow core with a fast one (prefers cluster 0, uses
# cluster 1 only when the fast cores are busy).
if command -v fdtput >/dev/null 2>&1; then
    for c in 100 101 102 103; do
        fdtput -t u "$OUT/dandelion-xnu.dtb" "/cpus/cpu@$c" small-core 1
    done
fi
ls -lh "$OUT/dandelion-xnu.dtb"

echo "=== [3/4] Preparing dandelion-hakios.adt (2 GiB DRAM + iPhone10,3/D22AP identity + Home bar) ==="
python3 - "$ANGEL/tools" "$ADT_SRC" "$BUNDLE/xnu-kernel-mtk-helio/loader/identity.h" "$OUT/dandelion-hakios.adt" <<'EOF'
import re, sys, struct
from pathlib import Path

sys.path.insert(0, sys.argv[1])
import adt

src = Path(sys.argv[2]).read_bytes()
id_hdr = Path(sys.argv[3]).read_text()
root, _ = adt.parse(src)

def parse_identity_table(text, name):
    m_tbl = re.search(rf'identity_prop\s+{name}\[\]\s*=\s*\{{(.*?)\}};', text, re.S)
    m_dat = re.search(rf'unsigned char\s+{name}_data\[\]\s*=\s*\{{(.*?)\}};', text, re.S)
    entries = [(n, int(off), int(ln)) for n, off, ln in re.findall(r'\{\s*"([^"]+)",\s*(\d+),\s*(\d+)\s*\}', m_tbl.group(1))]
    data = bytes(int(h, 16) for h in re.findall(r'0x([0-9a-fA-F]{2})', m_dat.group(1)))
    return [(n, data[off:off + ln]) for n, off, ln in entries]

def set_prop(node, name, data):
    for i, (k, fl, _v) in enumerate(node.props):
        if k == name:
            node.props[i] = (k, fl, data)
            return
    node.props.append((name, 0, data))

def get_or_add_child(parent, name):
    for c in parent.children:
        if c.name == name:
            return c
    node = adt.Node()
    node.props = [("name", 0, name.encode("ascii") + b"\x00")]
    node.children = []
    parent.children.append(node)
    return node

def cstr(s):
    return s.encode("ascii") + b"\x00"

def padded(s, size=32):
    b = s.encode("ascii")[:size - 1]
    return b + b"\x00" * (size - len(b))

# 1. Root iPhone10,3 / D22AP identity (so MobileGestalt & CoreFoundation pick iPhone X UI, not iPod!)
for k, v in parse_identity_table(id_hdr, "identity_root"):
    set_prop(root, k, v)
set_prop(root, "platform-name", cstr("t8015"))
set_prop(root, "serial-number", padded("HAKIOSDANDELION", 32))
set_prop(root, "mlb-serial-number", padded("HAKIOSDANDELIONMLB", 32))
set_prop(root, "model-number", padded("MQAC2", 32))
set_prop(root, "region-info", padded("LL/A", 32))
set_prop(root, "regulatory-model-number", padded("A1865", 32))

# 2. /chosen: true 2 GiB physical DRAM + iPhone10,3 / dandelion chosen metadata
chosen = get_or_add_child(root, "chosen")
set_prop(chosen, "darwin-board", cstr("dandelion"))
set_prop(chosen, "dram-base", struct.pack("<Q", 0x40000000))
set_prop(chosen, "dram-size", struct.pack("<Q", 0x80000000))
set_prop(chosen, "debug-enabled", struct.pack("<I", 1))
set_prop(chosen, "display-scale", struct.pack("<I", 2))
set_prop(chosen, "display-rotation", struct.pack("<I", 0))
set_prop(chosen, "unique-chip-id", struct.pack("<Q", 0x000052445730001))
set_prop(chosen, "chip-id", struct.pack("<I", 0x8015))
set_prop(chosen, "board-id", struct.pack("<I", 0x06))
set_prop(chosen, "firmware-version", cstr("iBoot-8422.100.650"))
set_prop(chosen, "certificate-production-status", struct.pack("<I", 1))
set_prop(chosen, "certificate-security-mode", struct.pack("<I", 1))
set_prop(chosen, "effective-production-status-ap", struct.pack("<I", 1))
set_prop(chosen, "effective-security-mode-ap", struct.pack("<I", 1))
set_prop(chosen, "secure-boot", struct.pack("<I", 1))
set_prop(chosen, "production-cert", struct.pack("<I", 1))
set_prop(chosen, "development-cert", struct.pack("<I", 0))

# 3. /product + /product/haptics (artwork-device-subtype=2436 -> notch/Home-bar iPhone X layout!)
product = get_or_add_child(root, "product")
for k, v in parse_identity_table(id_hdr, "identity_product"):
    if k == "artwork-display-gamut":
        v = cstr("sRGB")
    elif k == "artwork-device-subtype":
        v = struct.pack("<I", 2436)
    set_prop(product, k, v)
haptics = get_or_add_child(product, "haptics")
for k, v in parse_identity_table(id_hdr, "identity_haptics"):
    set_prop(haptics, k, v)

# 4. /buttons: HomeButtonType = 2 (kIOHIDHomeButtonTypeNone -> on-screen white Home Indicator bar)
buttons = get_or_add_child(root, "buttons")
set_prop(buttons, "button-names", cstr("volup") + cstr("voldown") + cstr("hold"))
set_prop(buttons, "home-button-type", struct.pack("<I", 2))
set_prop(buttons, "opposed-power-vol-buttons", struct.pack("<I", 1))

out = adt.serialize(root)
Path(sys.argv[4]).write_bytes(out)
print(f"wrote {sys.argv[4]} ({len(out)} bytes, product={len(product.props)} props)")
EOF

echo "=== [4/4] Packing dandelion.payload (XNU 8796 MT6765 + 1.66 GiB RAM + BOE Dijing + eMMC var_store, 16K pages) ==="
CMDLINE='debug=8 vm_compressor=2 xnu_fb_keep_ttbr0 xnu_panic_hold=1 cpus=8 launchdsuffix=release rd=md0 xnu_standalone_no_trust_cache=1 emmc_root=1 emmc_partition=xnusys hakios_board=dandelion xnu_allow_unverified_root=1 fbscale=2 fb_filter=0 fb_threads=4 fb_beat=0 mtk_cpufreq=3 fb_zero=1 emmc_log_clear=1 var_store=1 mtk_gpu=3 glblit=0 fb_stats=1'
python3 "$ANGEL/tools/mkpayload.py" \
    "$KERNEL" \
    "$OUT/dandelion-hakios.adt" \
    "$OUT/dandelion.payload" \
    --page-size 0x4000 \
    --cmdline "$CMDLINE"

ls -lh "$OUT/shim.Image" "$OUT/dandelion-xnu.dtb" "$OUT/dandelion-hakios.adt" "$OUT/dandelion.payload"
echo "Done!"
