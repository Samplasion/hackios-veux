#!/bin/bash
# The image for veux's boot_b that starts Darwin with nobody at the cable, and still serves xl from a computer:
# the loader with --usb --autorun=N (xnuloader/loader.c, usb_command_loop): a command from the computer within N
# seconds and the loader is the computer's, as before; none, and it runs the kernel it carries, with the Darwin
# volume on darwin as the root (root_apfs=ufs_darwin), /private/var on the data volume and the GPU.
#
# Needs: hakios-kernel, xnuloader/loader.efi, userland/root.apfs and userland/flashboot.apfs built with
#   CRYPTEXES=flash FLASHBOOT=1 GL=1 REST=1 METAL_PLUGIN=ca EXTRA_SHARE=.../ca-share-sim userland/build.sh
# and darwin filled (tools/veux-darwin.py; docs/veux.md, Order step 4).
#
# usage: tools/mk-veux-install.sh [OUT.img]     (default xnu-veux-install.img; not in the repository)
# then, in the phone's bootloader, with the user's go-ahead:
#   fastboot flash boot_b xnu-veux-install.img && fastboot set_active b && fastboot reboot
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${1:-xnu-veux-install.img}
AUTORUN=${AUTORUN:-10}
for f in hakios-kernel xnuloader/loader.efi userland/root.apfs userland/flashboot.apfs; do
	[ -f $f ] || { echo "mk-veux-install.sh: $f is missing" >&2; exit 1; }
done
# The window server: OpenGL ES, or with METAL=1 hakios-metal, which on veux is slower and draws some things wrong (docs/veux.md,
# Order step 6). Without metal=1 the plug-in is there and nothing names it.
metal=; [ "${METAL:-0}" = 1 ] && metal="metal=1 metal_all=1 ca_metallib=sim gpu_scanout_gate=2 anim_max=1"
# Bluetooth, BT=1 (userland/build.sh with BT=1 too, and the firmware in fw-bt): after the Wi-Fi's start, whose supplies it uses
bt=; [ "${BT:-0}" = 1 ] && bt="bt=4 bt_after=40 bt_mac=${BT_MAC:-02:11:22:33:44:55}"
# no loader_return_after: the kernel keeps the phone; no epoch=: the clock is what the phone's RTC says
args="sb_delay=8 root_apfs=ufs_darwin ufs=2 $(grep -v '^#' devices/veux/metal.args | tr '\n' ' ')"
args="$args gpu=1 $metal ufs_write=1 var_hfs=ufs_darwin_data $(tr '\n' ' ' < devices/veux/soc.args) modem=1 wifi=1 battery=3 adsp=1 haptic=15 sound=4 $bt"
args=$(echo $args)
echo "mk-veux-install.sh: ${#args} characters of arguments (with the loader's, 1000 fit: both here know the long line)"
grep -aq "hakios_boot_line=1024" hakios-kernel || { echo "mk-veux-install.sh: hakios-kernel is from before the long command line: make kernel" >&2; exit 1; }
# (the loader puts up to 135 before them and rtc=, 16, after: the clock of a boot with no computer, dropped if it does not fit)
[ ${#args} -le 849 ] || { echo "mk-veux-install.sh: too long" >&2; exit 1; }
xnuloader/mkpayload.py -o install-payload.bin loader.efi=xnuloader/loader.efi kernel=hakios-kernel \
	ramdisk=userland/root.apfs resident=userland/flashboot.apfs --usb --autorun "$AUTORUN" --cmdline "$args"
./mkxnuimg.py --device veux -p install-payload.bin -o "$OUT"
rm -f install-payload.bin
ls -l "$OUT"
