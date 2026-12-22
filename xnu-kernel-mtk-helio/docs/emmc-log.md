# eMMC kernel log (XNULOG)

XNU keeps a copy of its console log (`printf` and `kprintf`) in a dedicated GPT partition on the
phone's eMMC, so the log survives a reboot and can be read from recovery or Android.

## Partition and format

- GPT partition name: `xnulog` (boot arg `emmc_log_partition=<name>` changes it), about 10 MiB.
  With `emmc_log=0` the kernel does not touch it. When the partition is absent the log is off.
- Sectors 0 and 1: two alternating headers (magic `XLOG0001`, version 1, sequence number,
  data start, data sector count, write sector, total written sectors, CRC32 over bytes 0..47).
  Each flush writes the next sequence number to the other slot, so one valid header always remains.
- Sectors 2 to the end: a byte ring. The kernel resumes at the newest valid header after a reboot,
  unless boot arg `emmc_log_clear=1` is set: then it starts at sector 0 and only this boot is shown.
- A 1-second timer flushes up to 128 blocks (64 KiB) per tick. Panic (`mtk_emmc_log_panic`) and the
  loader return (`loader_return.c`) flush everything and pad the last block.

The log stream comes from the framebuffer console output hook (`arm_framebuffer_log_putc`) plus
`loader_log_line`, into a 256 KiB RAM ring in `osfmk/arm64/loader_return.c`.

## Reading it from a phone

In recovery (root shell) or Android with root:

```sh
tools/xnulog-pull.sh xnulog.txt
```

or manually:

```sh
adb exec-out 'dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null' > xnulog.bin
adb exec-out 'su -c "dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null"' > xnulog.bin
tools/xnulog.py xnulog.bin xnulog.txt
```

`xnulog.py` picks the newest valid header, unwraps the byte ring from the write sector and prints
the text. Boots are separated by `===== XNU boot: eMMC log =====`. Without the partition, the phone
boots normally and prints `emmc: no xnulog partition; eMMC log off`.

## Creating the partition

`./setup.sh` and `tools/dandelion-partition.sh` add `xnulog` to the phone automatically when it is
missing. To edit GPT dumps by hand, the host tool never writes to the phone:

```sh
tools/gpt-add-part.py gpt-primary.bin gpt-secondary.bin TOTAL_SECTORS \
    --name xnulog --mib 10 --shrink userdata
```

Read the primary GPT (start of the disk) and backup GPT (end of the disk) from the phone, run the
tool, check the printed ranges and the `.new` files, then write only those GPT sectors back with
`dd` from recovery. A reboot is needed for the kernel to see the partition. If there is already a
large free aligned gap, use `--free` instead of `--shrink`. Check with `sgdisk -v` or
`gdisk -l` on the full disk image if available.

Boot args: `emmc_log=1` (default), `emmc_log=0`, `emmc_log_partition=xnulog`, `emmc_log_clear=1`.
