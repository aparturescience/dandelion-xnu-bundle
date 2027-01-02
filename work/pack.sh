#!/bin/bash
set -e
cd /home/aperturescience/abc/dandelion-xnu-bundle
export PATH="$PWD/work/toolbin:$PATH"
./scripts/build_payload.sh
K="$PWD/xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765"
CMD="debug=8 vm_compressor=2 xnu_fb_keep_ttbr0 xnu_panic_hold=1 cpus=8 launchdsuffix=release rd=md0 xnu_standalone_no_trust_cache=1 emmc_root=1 emmc_partition=userdata hakios_board=dandelion connsys_step=17 connsys_cal=1 wifi=1 xnu_allow_unverified_root=1 fbscale=2 fb_filter=0 fb_threads=4 fb_beat=1 mtk_cpufreq=3 fb_zero=1 emmc_log_clear=0 var_store=1 gl=0 mtk_gpu=3 mtk_audio=1 connsys_bt=2 aks_keys=1 systrace=1 mtkbatt=1 mtk_usb=1 metal=1 torch=3"
python3 tools/mkpayload.py "$K" out/dandelion-hakios.adt out/dandelion.payload --page-size 0x4000 --cmdline "$CMD"
ls -l out/
sha256sum out/shim.Image out/dandelion-xnu.dtb out/dandelion.payload
