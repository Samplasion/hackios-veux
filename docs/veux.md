# Redmi Note 11 Pro 5G / POCO X4 Pro 5G (`veux`): port notes

**Status (2026-12-08, branch `veux`, last commit before this update `ae496467`).** iOS 16.5 starts from the phone's storage
(`boot_b` and `darwin`) with no computer, and keeps `/private/var`. Each item's evidence is under "Order".

| Part | State |
| --- | --- |
| CPU, GPU, display | 7 cores with cpufreq, Adreno 619 at 650 MHz, the window server on OpenGL ES; on Metal (hakios-metal) it is slower and draws some things wrong, see step 6, zero-copy scanout, hardware brightness |
| Touch, buttons | work; contacts at the screen's edge not done (ios-sweet patch 0071) |
| Storage, shutdown | root and data volume on `darwin`, clean power-off |
| Wi-Fi | 2.4 and 5 GHz (VHT80), autoconnect, signal bars |
| Battery | level and charging state (`battery=3`); a wall charger not tried |
| Speakers | iOS sound plays, from `boot_b` too (`sound=4`, the user, 2026-12-08) |
| Haptics | taps and vibrations (`haptic=15`), from `boot_b` in normal use with sound on (the user, 2026-12-08) |
| Kernel panic with speakers and haptics | fixed (8 MB for register mappings, 8480 KB needed; now 64 MB); `boot_b` starts with both on |
| NanoUniverse (Astronomy wallpaper) | a test draw through the Metal plug-in passes; the Earth poster itself compiles its pipelines with `metal_nanouniverse=1`; its picture has not been seen yet |
| Bluetooth | on, with the Wi-Fi: pairing, typing and media keys with an Apple keyboard; AirPods play, then fall silent; mice not tried |
| Cellular, NFC, camera | not done (the modem boots and answers QMI) |

## Hardware

| Part | veux | Source |
| --- | --- | --- |
| SoC | Qualcomm SM6375 (Snapdragon 695), DT name `blair`: 2x Cortex-A78 + 6x Cortex-A55, ARMv8.2-A, no pointer authentication | Mu-Silicium `veux.dts` (`qcom,blair`), tracker |
| GPU | Adreno 619 (`qcom,adreno-gpu-a619-holi`), kgsl at `0x5900000` | Mu-Silicium `veux.dts` |
| Display | `mdss_dsi_k6s_38_0c_0a_fhdp_dsc_vid`: 1080x2400, DSC, video mode; splash framebuffer `0x85200000` (as malmo) | Mu-Silicium `veux.dts` |
| Interrupts | GIC at `0xf200000` | Mu-Silicium `veux.dts` |
| Storage | UFS host `0x4804000` | Mu-Silicium `veux.dts` |
| Touch | Goodix GT9896 (same chip as ios-sweet's `sweet`) | Mu-Silicium `veux.dts` |
| Wi-Fi / BT | `qcom,wcn3990` over icnss (malmo's WCN3990 path) | Mu-Silicium `veux.dts` |
| Audio | bolero + wcd937x/wcd938x codec; speaker amp `awinic,aw882xx_smartpa` or `foursemi,fs19xx` (unit-dependent); this phone: two AW88261 (chip ID `0x2113`) at `0x34`/`0x35` | Mu-Silicium `veux.dts`; `logs/122423-run.log` |
| Haptics | Awinic AW8624 | Mu-Silicium `veux.dts` |
| Other | IR blaster (`ir-spi-led`), Goodix fingerprint | Mu-Silicium `veux.dts` |
| UEFI | Mu-Silicium `Platforms/Xiaomi/veuxPkg`: FD at `0x9FC00000` size `0x300000`, Android boot image header v3, gzip kernel, appended DTB | Mu-Silicium `Resources/Configs/veux.toml` |

## Board check against malmo (from Mu-Silicium `veux.dts`, 2026-12-05)

Done with Mu-Silicium's `Resources/DTBs/veux.dts` compiled with `dtc` and fed to
`tools/new-device.py veux --fdt` (output kept outside the repo). Redo it with the phone's own tree
(`tools/new-device.py veux --adb`) once the phone is rooted. That tree came from another unit
(`board_id=S88006AA1`, `hwversion=16.19.0`), so it may differ from this phone.

Same as malmo, so the loader's `platform_malmo` fits without changes. `xnuloader/loader.c` picks it
from the splash framebuffer address:

| Item | veux | malmo (`xnuloader/loader.c`) |
| --- | --- | --- |
| Splash framebuffer | `0x85200000` | `0x85200000` (selects `platform_malmo`) |
| GIC distributor / redistributor | `0xf200000` / `0xf240000` | `0x0F200000` / `0x0F240000` |
| Cores | cpu@0..500 `capacity-dmips-mhz` `0x1a1` (A55), cpu@600..700 `0x400` (A78) | `small_cores = 0x3f`, `core_shift = 8` |
| UEFI FD | `0x9FC00000`, size `0x300000` | same (`mkxnuimg.py` `moto-g85`); boot header v3 on veux, v4 on malmo |

`soc.args` from the tree: `soc_ipa_base=0x5840000 soc_gsi_base=0x5804000 soc_ipcc=0x208000
soc_apps_smmu=0xc600000 modem_ipa_fw_at=0x8b610000 soc_smem=0x80900000 soc_imem=0xc000000
soc_ipa_stream=0x4a0 soc_ipa_stream_uc=0x4a2 soc_pas_mpss=0x4 soc_pas_ipa=0xf soc_ipa_fw=ipa_fws`.
`soc_aoss`, `soc_rsc` and `soc_cmd_db` are missing because SM6375 uses RPM-SMD (`qcom,rpm-smd`), not
RPMh. The modem region is called `mpss_wlan@8b800000`, not `mpss`, so `soc_mpss_mem` is missing
too. Only `drivers/modem/hakios.mpss.c` (cellular) reads these four.

Differences that need porting work:

| Part | veux | malmo / current driver |
| --- | --- | --- |
| Touch | `goodix,gt9896` at I2C `0x5d` on `i2c@4c88000`; reset GPIO 21, IRQ GPIO 22 | `drivers/input/hakios.goodix.c` is redwood's SPI GT9916/FT3680 driver |
| Haptics | `awinic,aw8624_haptic` at I2C `0x5a` on `i2c@4a80000`; reset GPIO 2, IRQ GPIO 3 | `hakios.haptic.c`: AW86927 at `0x5a` on `i2c@4c88000` (SE8). The SE8 I2C code can be reused for veux touch |
| Speaker amp | `aw882xx_smartpa` at `0x34`/`0x35` or `fs19xx` at `0x36`/`0x37`, on `i2c@4c90000` | `hakios.speaker.c`: FourSemi FS1815 |
| Wi-Fi board data | from the phone | `bdwlan_malmo_ipa.bin` hardcoded in `hakios.wifi.c`, `hakios.wlfw.c`, `userland/build.sh` |
| Identity | | `MALMOMOTOG85` serial in `xnuloader/loader.c` |

## Base and borrowed parts

- Base: `pixelpixys/hakios-malmo`, branch `backup/pre-common-2026-11-24` (Moto G85, SM6375, iOS 16.5,
  HakiOS; README reports Adreno 619 GPU, WCN3990 Wi-Fi, buttons and haptics working). MIT + APSL 2.0.
- Upstream: `oosexgang/hakios-xnu-kernel` (HakiOS). Later move to its `common` branch (xnu-12377).
- Touch reference: `dipa-studio/ios-sweet` GT9896 patches 0060, 0062, 0063, 0071 (MIT), next to
  `drivers/input/hakios.goodix.c` here.
- SoC addresses cross-check: `ilikewindows-lol/ios-moonstone` (POCO X5 5G, SM6375; not booted).
- UEFI: `Project-Silicium/Mu-Silicium` `veuxPkg`.

## Order

1. Board: `board.dts` from the phone's live tree (`adb shell su -c 'cat /sys/firmware/fdt'`), checked
   against Mu-Silicium's `veux.dts`.
2. Boot: HakiOS's Mu-Silicium veux UEFI (`python3 mkxnuimg.py --device veux`), then the HakiOS
   loader; first goal is the kernel log on the framebuffer. This phone's bootloader refuses
   `fastboot boot` (2026-12-05: `FAILED (remote: 'unknown command')`), so the image goes to the
   inactive slot's boot partition only, with the user's consent each time:
   `fastboot flash boot_b xnu-veux.img`, `fastboot set_active b`, `fastboot reboot`. Back to Android:
   power + volume-down for fastboot, then `fastboot set_active a`, `fastboot reboot`. Slot `a` and
   the bootloader (anti-rollback index 1: never downgrade it) are never written.
   Results on this phone (2026-12-05, firmware `BOOT.XF.4.2-00248-MANNARLAZ-1.459413.1`, MIUI 14
   `V816.0.13.0.TKCEUXM` vendor, `board_id=S88006AA1`):
   - Mu-Silicium `e51cd877` veuxPkg (FD `0x9FC00000`, size `0x300000`), with and without HakiOS's
     patch: black screen, then Qualcomm crash dump mode (USB `05c6:900e`, `QUSB_BULK`).
   - Mu-Silicium tag `v3.0.9` (`9211f8af`, FD `0x9FD00000`, size `0x200000`, `build_uefi.sh`, needs
     `setuptools<81`): Silicium logo, "Failed to find an operating system", then a reboot loop.
     Mu's UEFI works on veux at that tag; something between it and `e51cd877` breaks it.
   - `git bisect` between them (9 builds, each on `boot_b`): first bad commit is Mu-Silicium
     `8c321aab` "Update RamManagerDxe" (2026-05-21); its parent `96615491` boots. It drops QcomPkg's
     `RamManagerDxe` from veux's `APRIORI.inc` and adds `SiliciumPkg/Drivers/RamManagerDxe` (in
     `veux.fdf`), which maps every gap in the RAM partitions that the memory map does not list as
     `EfiConventionalMemory`. Likely cause: a reserved region missing from veux's `MemoryMapLib`
     becomes usable RAM, and the first allocation there faults.
   - Second break: Mu-Silicium `debde7c4` "Qcom: Remove useless Drivers" (2026-08-21) drops
     `QcomWDogDxe` and `FontDxe` from veux's `APRIORI.inc` and `QcomMpmTimerDxe` and `MinidumpTADxe`
     from `DXE.inc`. Built with them restored it boots (Silicium logo).
   - Third break, from a second `git bisect` (`96615491` good, `e51cd877` bad; every step built with
     the pre-`8c321aab` `RamManagerDxe` and the `debde7c4` drivers restored): first bad commit is
     `750c219e` "Update Binaries Submodule" (2026-08-21), Binaries `7fb4f50f` to `b36d6529`. For veux
     that is Binaries `c18770c2` "Remove useless Patches": `ClockDxe.patched.efi` loses its second
     patch (LPM callbacks removed), and `MinidumpTADxe.inf` switches from `MinidumpTADxe.patched.efi`
     to the unpatched `MinidumpTADxe.efi`. Black screen, then crash dump mode. Upstream had already
     dropped `MinidumpTADxe` in `debde7c4`; restoring it is what breaks. `e51cd877` built with the
     pre-`8c321aab` `RamManagerDxe` plus `QcomWDogDxe`, `FontDxe` and `QcomMpmTimerDxe` restored, and
     without `MinidumpTADxe`, boots to the Silicium logo (2026-12-05). In that build `QcomWDogDxe` and
     `FontDxe` sit only in `APRIORI.inc`, so their files are not in the FV (GUID count 1);
     `QcomMpmTimerDxe` and `RamManagerDxeLegacy` are (count 2). Which of the restored drivers are
     needed is not tested yet.
   - HakiOS UEFI (`hakios-uefi` `1c652289` patch on Mu `e51cd877`, same veux fixes, no payload,
     `logdump` write disabled), packed with `mkxnuimg.py --device veux`: HakiOS logo, then reset
     (XnuLoader's no-payload path), 2026-12-05.
   - Pitfall: an `INF` listed only in `APRIORI.inc` sets load order but is not put in the FV. A
     driver added there must also be listed in the FV body (`DXE.inc`). Check the built
     `FVMAIN.Fv` for the driver's GUID: it must appear twice (APRIORI list and the file itself).
   - Loader and kernel (2026-12-05): BootShim built with `PAYLOAD_BASE=0xF0000000`; payload from
     `xnuloader/mkpayload.py`: `loader.efi` (built from source, placeholder identity, no `logdump`
     write), `prebuilt/hakios-kernel`, ramdisk `prebuilt/userland/hello`, command line `-v` plus the
     `soc.args` above; `mkxnuimg.py --device veux -p`. On `boot_b`: kernel log text on the screen
     (seen by the user; no photo or log kept yet). Read from a photo of the screen (not kept): `hakios-kernel: version
     2.3.4-hakios-darwin22.5-g02e48a23-dirty` (Darwin 22.5.0, xnu-8796.121.2); boot args `debug=0x8
     cpus=1 rd=md0 hakios_kver=... -v` plus the `soc.args`; `MiniIOMobileFramebuffer: display 1125x2436 on
     a panel of 1080x2400 (4320 bytes per row)`, 60 Hz; `BSD root: md0`; `load_init_program: attempting
     to load /sbin/launchd`; `pid 1 exited -- no exit reason available -- (signal 0, exit 0)`; then
     `panic(cpu 0 ...): initproc failed to start -- no exit reason available -- (signal 0, exit status
     0)`. PID 1 is `hello`, which exits with status 0: the kernel ran it and panics because init
     returned. Its own output is not on the screen in the photo.
   - Same image with `prebuilt/userland/init` as PID 1 (2026-12-05, read from a photo, not kept):
     init lists `/dev` (`/dev/md0`, `/dev/rmd0`, `/dev/hakios-touch`, `/dev/hakios-audio` among them),
     then `[ ok ] devfs is mounted on /dev`, `/dev/zero`, `/dev/null`, `/dev/random`, `wall clock is
     running`; `== 22 checks, 10 failed ==`, `init: up to 32768 vnodes`, `== init: done ==`, then the
     kernel message buffer. The failed checks (read by the user): mount a memory filesystem on `/private/var`, create the
     directories of the data volume, walk our image, follow a symlink, creating a file gives EROFS,
     read a 300 KB file, seek and read, mmap the file, exec a second program from the image; the tenth
     was not seen. All need init's own image (`userland/build.sh`: `etc/motd`, `share/pattern.bin`,
     `/private/var`, `/tmp`), which this ramdisk (the `init` binary alone) does not have.
   - Same loader and kernel with a minimal APFS root as `md0` (`tools/apfs/mkapfs.py`, 4 MiB): prebuilt
     `init` as `/sbin/launchd`, `bin/child`, `etc/motd`, an empty `etc/rc`, `share/pattern.bin`,
     `private/var`, `private/tmp`, `tmp -> private/tmp`, `dev`; no `root_apfs=`, `var_hfs=` or
     `ufs_write=1` (2026-12-05, user's reading): one check failed, "create the directories of the data
     volume". It reads `etc/var.skel`, the data volume's template (`sysimage/mkvarskel.py`, from the
     Darwin image), which this root does not carry. So the memory filesystem, file reads, seek, mmap,
     fork, exec and the `/tmp` file tests pass on veux.
   - The same with the kernel built from source on macOS (`xnu/apply.sh`, `xnu-deps/setup.sh`,
     `tools/make-kernel.sh`; 25 drivers, 16.9 MB): same result, one check failed (2026-12-05).
   - Touch probe, `drivers/input/hakios.gt9896.c` with `veux_touch=1` (2026-12-05, read from a photo, not
     kept). Out of the bootloader: GPIO 19/20 (I2C) inputs reading 0, reset GPIO 21 input pulled down,
     GPIO 44 and 51 inputs reading 0; nothing answers at `0x5d`. After GPIO 51 (avdd) and 44 (dvdd)
     driven high and reset low 10 ms then high, 150 ms: SDA/SCL read 1, and the chip answers:
     ID at `0x4022` `39 38 39 36` (ASCII "9896"), event header at `0x4180`
     `00 01 00 00 00 00 00 01` (sum good). GPIO 22 (interrupt) reads 0.
   - `veux_touch=2` (reports read, acked with `{0x41,0x80,0x00}`, logged; 2026-12-05, photo not kept):
     one finger dragged, then two held, then lifted. Contacts like `bytes 02 00 06 f7 1d 74 09 45`:
     `[0]` id `>> 4`, type `& 15` (2 for a finger), x big-endian at 2 (`0x06f7` = 1783), y at 4
     (`0x1d74` = 7540); a second finger `12 01 11 1f 24 e3 ...` is id 1, x 4383, y 9443. `all up` when
     lifted; no bad sums seen. Values above 1080 and 2400 fit the device tree's 8640 x 19200 range,
     not yet checked at the screen's corners. Also on screen: `No
     _nvramController`, `initializeVariables failed, ret=0xe00002d8`; kernel buffer:
     `initialize_screen: b=85200000, w=00000438, h=00000960, r=000010E0`, `pe_arm_map_interrupt_controller:
     failed to find the interrupt-controller`, `pe_arm_init_debug: failed to find cpu-debug-interface`,
     `gic: v3`, `vm_page_bootstrap: 268919 free pages`. veux has a raw `logdump` partition (64 MiB).
   - `veux_touch=3` (contacts posted to `/dev/hakios-touch`, scaled to 0..65535; 2026-12-05, photo not
     kept): taps at the four corners and the center, raw then scaled: top-left 863, 363 (6545, 1239);
     top-right 8306, 343 (63001, 1170); bottom-right 7943, 18971 (60240, 64753); bottom-left 590,
     18816 (4475, 64224); center 4293, 9193 (32562, about 31370). The 8640 x 19200 range is right, x
     grows left to right and y top to bottom (no swap, no flip). Each down had its up, same id.
   - `buttons=1` (2026-12-05): no change to `hakios.buttons.c`, veux's device tree has malmo's layout:
     arbiter core `0x1c40000`, cnfg `0x1c0a000`, observer `0x3e00000`, ee 0; power and volume down on
     the PM6125's power-on block (slave 0, `0x800`; the PMK8350's at `0x1300` is disabled); volume up
     on PMR735A GPIO1 (slave 4, `0x8800`), pulled up, low when held. All three keys reported pressed
     and released (user report).
   - First Darwin boot (2026-12-05), RAM only: loader `--usb` image on `boot_b` (comes up as
     `product: xnuloader`, `version: 0.5`), `xl ramdisk` of `system.apfs` (2361 MB in 76 s, 31 MB/s),
     then `xl run` with `-v veux_touch=3 buttons=1` and the SoC args, `XL_SECS=180`. iOS reached the
     home screen: the clock right (in UTC), app icons drawn, widgets white, wallpaper black; touch
     worked; drawing slow (software, no GPU). Then it hung and the watchdog reset the phone. No log:
     without `bootcpu=` the loader does not answer during a run.
   - cpufreq: veux's device tree has the EPSS block (`qcom,cpufreq-hw-epss`) at `0xfd91000`, two groups:
     cores 0-5 (A55) in group 0, cores 6-7 (A78) in group 1. `hakios.cpufreq.c` takes it with
     `cpufreq_blair=1` (in `devices/veux/soc.args`); the SC7280 memory vote (`ddr=`) is skipped there.
     Built, not yet run. `bootcpu=N` is generic (PSCI `CPU_ON`); core 7 is MPIDR `0x700`.
   - GPU firmware: the device tree names the zap shader `a615_zap` (not malmo's `gen6_3_25_0_zap`),
     GPU `qcom,adreno-gpu-a619-holi`, chipid `0x06010901`; kgsl says `Adreno619v2`. Android's `shell`
     user cannot list or read `/vendor/firmware` or `/vendor/firmware_mnt`: the files need root to pull.
   - Mesa (`tools/mk-mesa.sh`, 25.0.7, softpipe + freedreno) built on macOS into
     `xnu-deps/build/mesa/out/libOSMesa.8.dylib` (14.8 MB). Needs Homebrew `bison` (3.8.2; macOS's
     2.3 fails on `%code` in `ir3_parser.y`), `flex`, `meson`, `ninja` and `llvm` (for `llvm-ar`) on
     PATH. theos and the iPhoneOS 16.5 SDK are `xnu-deps/theos-mac` (made by `xnu-deps/setup.sh`).
   - GPU firmware pulled with root (Magisk, `su` over adb) from `/vendor/firmware` into `fw-gpu/`
     (git-ignored): `a630_sqe.fw` 32456 bytes, `a615_zap.mdt` 6860, `.b00` 148, `.b01` 6712, `.b02`
     1984. `/vendor/firmware_mnt/image` has no copy. The zap reserved region is `gpu_micro_code`,
     `reg` `0x8b61a000` size `0x2000` (the node is named `@8aa1a000`); free up to `mpss_wlan` at
     `0x8b800000`. `hakios.adreno.c` takes `adreno_zap=a615_zap adreno_zap_memory=0x8b61a000`
     (`devices/veux/soc.args`). The metadata goes at region + `0x10000` (`0x8b62a000`), as on malmo:
     outside any reserved region; TrustZone takes it there (step 12 below).
   - `bootcpu=7` works: the kernel runs on core `0x700` (an A78), the loader answers during runs, logs
     come back live. After about six boots of `boot_b` without a good-boot mark the bootloader falls back
     to slot `a`; `XL_BOOT_SLOT=b` makes `xl` run `fastboot set_active b` and reboot into the loader.
   - Adreno bring-up, `adreno=1` to `adreno=21`, one RAM run each (2026-12-05, `-v bootcpu=7`, root
     `root.apfs` alone, so each run ends in the expected `Process 1 exec of /sbin/launchd failed`
     after the steps): every step done.
     1: gcc `ddrss_gpu_axi` `0x80000000`; RPMh has no `gfx.lvl`, `cx.lvl`, `mx.lvl` names.
     2: fuses speed bin `0xb1` (177), gaming bin `0xe0` (1): Adreno619v2, chipid `0x06010901`.
     4: CX on (`cx_gdscr` `0xf8222000`). 6: the GMU wrapper's counter at 19198909 Hz.
     8: SMMU `idr0` `0x48016603`, 3 stream match registers, 5 contexts.
     11: TrustZone answers; its "supported" list is empty for every image.
     12: TrustZone accepts the `a615_zap` signature (metadata at `0x8b62a000`).
     17: 3D core powered by SPTPRAC alone (`gx_gdscr` `0xf8222000`, gfx3d 300 MHz).
     18: `a630_sqe.fw` loaded, SMMU context 0 set up. 19: TrustZone authenticates and starts the zap
     shader (segment `b02` at the region's start). 20: the command processor runs: "THE 3D CORE TAKES
     COMMANDS". 21: out of secure mode (`rbbm_secvid_trust_cntl` 0); the core writes `0x600dc0de`
     into our memory on command.
   - iOS with `gpu=1` (2026-12-05, RAM: `system.apfs` uploaded, `-v bootcpu=7 gpu=1 veux_touch=3
     buttons=1`, `XL_SECS=240`, `root.apfs` built with `GL=1`): "THE GPU IS ON for the system to draw
     with"; CoreAnimation gets "OpenGL ES 3.2 Mesa 25.0.7; FD619" (freedreno on the Adreno 619) through
     `hakios-gl` (8 of 8 `EAGLContext` methods replaced). HakiosGPU submissions run, the GPU working
     about 3 to 9 ms on each. GPU sensors 32.4 to 33.6 degrees. The periodic line says "its clock is
     set to 0 MHz" (`core_khz`), though step 17 sets gfx3d to 300 MHz: not explained yet. The run
     returned cleanly after 240 s (`logs/174605-run.log`, not kept in the repo).
     User report: the lock screen drew, the wallpaper under and around the clock (depth effect); no
     swipe was possible. The log has no touch at all: after power-up the GT9896 sent a firmware request
     (header `5d`), which the driver neither served nor acknowledged, and the chip sent nothing more.
   - GT9896 requests acknowledged (`be126f56`; reset requests also get a reset pulse; configuration
     requests are not served). Next run (2026-12-05, `gpu=1`, 300 s, `logs/175615-run.log`): 116
     finger lines; a configuration request mid-run (`5d 48 01 00 00 00 00 c9`, kind `0x1`, flagged bad
     sum by the report-header rule) acknowledged, touches went on after it; one contact read with a bad
     sum. backboardd did not wait for a digitizer this time.
     User report: the swipe up worked (touch reaches iOS); the wallpaper did not render this time; the
     `-v` console keeps drawing over the system; faster than the first run, still slow. The About screen
     showed the loader's default serial `MALMOMOTOG85`: `devices/veux/soc.args` now passes
     `serial_number=VEUXRN11P5G`.
   - Run without `-v`, with `cpufreq=1` (2026-12-05, `bootcpu=7 cpufreq=1 gpu=1 veux_touch=3 buttons=1`,
     300 s, `logs/180500-run.log.live`): `cpufreq: group 1 (1 of our cores): row 0 -> 9 of the frequency
     table, 2208 MHz` (the A78 group, first run of `cpufreq_blair`). Frames through the GPU: 25 to 35 a
     second at best, 2 to 11 at worst, about 5 ms each in the framebuffer driver (25 to 40 ms with `-v`,
     whose console drew over every frame). 118 finger lines; a configuration request acknowledged. The
     driver still says the GPU clock is 0 MHz. The log stops near the end because the phone was unplugged from USB during the run (user report).
     User report: the wallpaper renders after a couple of minutes, quite a bit faster than before, not
     usable day to day; About shows `VEUXRN11P5G`.
   - `cpus=2` (2026-12-05, `bootcpu=7 cpus=2 cpufreq=1 gpu=1 ...`, 300 s, `logs/181632-run.log`): both
     cores are A78s (`cpufreq: group 1 (2 of our cores) ... 2208 MHz`); returned cleanly. User report:
     home screen, noticeably faster than one core.
   - `cpus=8` (2026-12-05, `logs/182328-run.log`): 7 cores run (core 0 stays the loader's): `cpufreq:
     group 0 (5 of our cores): row 6 -> 9 ..., 1804 MHz` (A55s), group 1 (2) at 2208 MHz; returned
     cleanly. Frames 4 to 51 a second, about 12 ms each in the framebuffer driver (5 ms on one core).
     User report: home screen; apps finish loading faster than on two cores; drawing is the limit.
   - GPU clock: blair votes rails through RPM (`qcom,rpm-smd`), not RPMh, hence no `gfx.lvl` in step 1.
     The GPU rail is `pm6125_s8_level` (resource `rwgx`). Table (speed bin 0): 266 MHz at level
     `0x40`, 390 `0x80`, 490 `0xc0`, 650 `0x100`, 770 `0x140`, 840 `0x180`, 900 `0x1a0`. Step 17 runs
     gfx3d at 300 MHz from GPLL0; the GPU PLL reads 0 (off) until `gpu_mhz` is given. `core_khz` is only set through a GMU, so
     the driver reports 0 MHz. Raising the clock needs an `rwgx` vote over RPM's `rpm_requests` channel
     (malmo's `hakios.mpss.c` opens it), then the GPU PLL.
   - `gpu_rail=LEVEL` (`hakios.adreno.c`): an RPM-SMD request on the channel the boot loader left open
     (`rpm_msg_ram` `0x45f0000`, doorbell IPCC `0x208000`). First try rang redwood's IPCC address
     `0x408000` and the phone hung with no log; fixed (`9ec749a7`). Then (2026-12-05, `adreno=1
     gpu_rail=0x100`, `logs/191643-run.log`): RPM answers `req` with only `msg#` = our id
     `0x47580001` and no `err` key: it takes level `0x100` on `rwgx` 0 with key `vlvl`. Run returned.
   - `gpu_mhz=N` (`hakios.adreno.c`, step 17): gpucc PLL0 (Lucid, Trion register layout, values from
     Linux `gpucc-sm6375.c`) at 2 x N, then `gx_gfx3d_clk_src` to PLL0's even output / 2 (cfg `0x103`).
     Refused unless `gpu_rail` got an RPM answer without `err` at the level the table needs for N.
     First run (2026-12-05, `bootcpu=7 adreno=21 gpu_rail=0x100 gpu_mhz=390`, `logs/192256-run.log`):
     PLL0 at 780 MHz (L `0x28`, alpha `0xa000`), lock bit set after 1 us (mode `0xd8800004`); gfx3d cfg
     reads `0x103`; step 21 still reads `0x600dc0de`; alive 4 s after, run returned. The clock itself is
     not measured: only the registers are read back.
   - `gpu_mhz=650` in iOS (2026-12-05, `bootcpu=7 cpus=8 cpufreq=1 gpu=1 veux_touch=3 buttons=1
     gpu_rail=0x100 gpu_mhz=650`, `logs/192650-run.log.live`): `THE 3D CORE RUNS AT 650 MHz`, both
     times the GPU is switched on; the driver reports 650 MHz. User report: home screen, about the same
     speed, widgets load faster, frame rate still drops, the screen tears about a third from the top.
     Log: the GPU takes about 1 ms of each frame at 300 and at 650 MHz (`hakios-gl`, about 1 ms
     "waiting for the picture to be drawn" of 14 to 19 ms a frame); the framebuffer driver takes 7 to
     15 ms a frame on the CPU. The GPU clock is not what limits frames.
   - Tearing: `MiniIOMobileFramebuffer` writes each frame into the buffer the panel scans; `fb_beam`
     writes behind the scan line, but needs the DSI interface's registers, known only for sc7280
     (without `fb_intf=` on another SoC it does nothing; the log has no `fb_beam` line). blair: INTF_1 at DPU `0x6a800`
     (Linux `dpu_6_9_sm6375.h`), DPU at MDSS `0x5e00000` + `0x1000`: `fb_intf=0x5e6b800` in
     `devices/veux/soc.args` (malmo's driver note gives `sde-intf-off 0x6b800` from MDSS: same address).
     Run (2026-12-05, same arguments plus `fb_intf`, `logs/193332-run.log`): `fb_beam` is on (its
     per-share lines `shares of the rows, us each/torn/close` appear; the run without `fb_intf` has none).
     Shares that missed the scan ("torn"): 41 to 85 of each 5 s at first, 2 to 25 later; a share takes 3
     to 9 ms. 19.8 frames a second over the run, 12.2 ms each in the driver. Returned cleanly.
   - Metal: `hakios-metal` built `CHIP=0x06010901 MESA=1` (A619 values from Mesa's `GPUId(619)` entry,
     `c32abdf4`); window server library from `tools/ca-metallib.py` (kept outside the repo);
     image `GL=1 REST=1 SYSTEM=1 METAL_PLUGIN=ca`. Apple's ld wanted the weak metal2vulkan symbols named
     (`-Wl,-U`, `userland/build.sh`).
   - Metal runs (2026-12-05, `bootcpu=7 cpus=8 cpufreq=1 gpu=1 veux_touch=3 buttons=1 gpu_rail=0x100 gpu_mhz=650
     metal=1 metal_fps=1 ca_metallib=...`):
     - `logs/194114-run.log`, this Mac's (macOS 27) QuartzCore library: it has no `luma_boost_lph`; the stand-in
       `inplace_copy_lph` stores an image from a draw, refused; backboardd aborted 19 times (boot logo, user).
     - `logs/195057-run.log`, the iOS 27.2 simulator's QuartzCore library (`luma_boost_lph` in it): the plug-in
       named `/redwood/share/ca-share/...` itself; `library not found` (fixed: `ca_metallib=`, `50a0625d`).
     - `logs/195805-run.log`: the simulator's library lacks `path_blit_vert_lph`; 22 `path_*` functions added from
       the Mac's (`CA_QC_FILL`, `07a43b4c`), 250 functions.
     - `logs/200531-run.log`: home screen drawn through Metal (user photo): black boxes behind icon labels and widget
       titles, widgets cut as octagons, black bands under them; then a respring: `PBGRAXm_TcimBvcmA2Xhf_Icir`, not
       precompiled, got the nearest fragment variant and its own label's vertex variant, which does not write VAR1
       (fixed: the substitute's vertex partner, `b2a6afed`).
     - `logs/201214-run.log`: no backboardd exit, no refused pipeline over 300 s; home screen reached
       (`didFinishFirstBoot`); 0 touch lines in the log. Drawing faults not yet looked at.
     - `logs/202319-run.log` (600 s): touch works, not smooth, the black boxes and octagon corners still there, tearing
       (user).
     - `logs/204013-run.log`, with `fb_threads=6 fb_hz=60 gpu_recover=1 anim_max=1 wallpaper_freeze=1 metal_defer=1
       fbscale=2`: worse (user): more tearing, a "VHS" look, no wallpaper (`wallpaper_freeze: no picture kept for this
       screen (375x812 at 2)`), corners flickering. Those arguments are not used together again.
     - `logs/204748-run.log` (240 s, `metal.args` alone): tearing slight, smoothness the best of the day (user); each of
       the 6 shares of the rows missed the scan 16 to 42 times in 5 s, 10 frames a second, 22 ms each in the driver.
     - The black boxes are the `TcimBdso` draws (the label shadow, "darken source over"): with the trace line carrying
       the pipeline's and the fragment function's labels, `metal_skip=TcimBdso` took them away (`logs/210447-run.log`,
       user): 59 kinds of `PBGRAXm_TcimBdsoA2Xhf_Ialp`, a variant default.pipelinelib has, and 1 of `_Icir`, which it
       lacks. Octagon corners, flicker on a page change and slight tearing stayed.
     - Missing variants from the general uber shaders (iOS 16.4 simulator runtime's QuartzCore library, out of Xcode
       14.3.1; `tools/ca-metallib.py CA_QC_GENERIC=1`, kept outside the repository): as the window server's library,
       `Failed to find specialized function in pipeline library` and backboardd aborted (`logs/211025-run.log`);
       compiled bare from a second library, refused (`reads its render targets through slots past the 16`, a respring,
       `logs/211738-run.log`); specialised with CoreAnimation's own constants (`ca_generic=`), never used: CoreAnimation
       asked for no `fixed_*` function with constants (`logs/212716-run.log`). The boxes and corners stayed (user).
     - `metal_gmem=1`: the label passes stayed in sysmem (`its like had 23 draws at most lately`, `logs/213330-run.log`);
       with `metal_gmem_draws=1` everything in GMEM: no error in the log, but the lock screen with the wallpaper cut and
       no clock (user photo, `logs/213908-run.log`). GMEM does not draw right on this chip.
     - `hakios-metal-probe` built for the A619 (`CHIP=0x06010901 MESA=1`, `RC_JOBS=rc.jobs.metalprobe`,
       `logs/214607-run.log`): copies, fills and 40 command buffers in flight pass; the first compute dispatch
       (`chain160_air`) is not finished in 5 s and the GPU does not answer again (`gpu_recover=1` did not bring it back),
       so the 227 checks after it fail with it.
     - `--no-compute` (stages 5 to 7 left out, `rc.jobs.metalprobe.draws`, `logs/215435-run.log`): 85 draw checks pass
       (triangles, vertex fetch, clears, every blend mode, 2D/3D/cube/ASTC textures, depth, MSAA, indexed, instanced,
       constant buffers); wrong: cube arrays, 1D arrays, bicubic over a step, and `a half constant in half arithmetic`
       (63 of 4032 pixels right); then `halfs from a constant buffer` hung the GPU and the rest failed with it, the
       framebuffer fetch checks (9u) among them. CoreAnimation's uber shaders are the half-precision (`lph`) ones.
     - Those half-precision failures were the probe's, not the driver's: its `*_air` fixtures are ir3's code for chip
       0x6030500 (a gen4 a6xx, the host Mesa's default `CHIP`), and the A619 is gen1. The probe now compiles every render
       stage it draws with on the phone (`onPhone()`, bitcode headers `tests/fixtures/*_bc.hpp`); Homebrew's LLVM 23
       `llvm-as` writes `MODULE_CODE_GUIDLIST` (20), which the AIR reader now skips. Both half checks then pass
       (4032 of 4032, 4096 of 4096; `logs/221959-run.log`), and with every stage phone-compiled 189 checks pass and
       8 fail, no GPU hang (`logs/222904-run.log`): framebuffer fetch in GMEM reads `0xff000000` (in sysmem it is
       right, 4096 of 4096) and the three GMEM checks built on it; bicubic over a step; `tri_tex39_fs` refused by the
       reader (`FLOAT constant of a non-float type`). The driver itself carries no prebuilt shader (only `null_fs`,
       compiled on the phone), so CoreAnimation never ran gen4 code: the label boxes and corners are not this.
     - The label boxes and widget corners: framebuffer fetch in GMEM. SpringBoard's heavy passes are drawn in GMEM by
       default (`metal_gmem_draws` defaults to 56; `0.3` to `1.5 passes in GMEM` in the fps lines), and `TcimBdso` (the
       label shadow) and the corners' `Isup` variants blend by reading `dest_0` through fetch. The fetch's descriptor
       put the bin at 0, but the A619's GMEM is at 0x100000 in the texture unit's addresses (UCHE_GMEM_RANGE_MIN,
       `hakios.adreno.c`; Linux puts it at 0 only for the A650 family), so every fetch in a tile read `00 00 00 00`.
       Found by Neon (the user's report, checked against the code and logs here); `a6xx::kGmemBase` now adds it. Probe
       (`logs/231808-run.log`): every fetch check right in GMEM and sysmem, float4 and half4; CoreAnimation's own
       `TcimBdsoA2Xhf_Ialp`, read off the phone's QuartzCore, leaves a Clear unchanged (4096 of 4096; before, 4096
       black); 207 ok, 4 fail. On the phone the label boxes and the black corners are gone (user). Also: a parallel
       render encoder's sub-buffers now get the boot-args' settings (`hm_cb_configure`; they had the core's GMEM
       default). The kernel's `GMEM_BASE` parameter still answers 0; nothing reads it.
     - Next (user photo, Control Center): the connectivity toggles' round backgrounds are missing, the brightness
       slider's icon is a square, and the media controls' previous and next buttons are rectangles.
       - CoreAnimation makes its functions with `-newFunctionWithDescriptor:error:` (hooked now, with
         `newFunctionWithName:constantValues:pipelineLibrary:error:`), so `ca_generic=` twins got made at last
         (`logs/233203-run.log`, `logs/234132-run.log`): the toggles' circles came back but flickered on a move, the
         previous and next buttons went away, part of the wallpaper turned red and a swipe took up to 5 s (user,
         photos). One `fixed_frag_lph_cph` object serves every pipeline default.pipelinelib lacks, so all 13 twins
         had the same 58 values: `fc_has_noise_scale` set, 284 draws refused (`no buffer bound at index 5`), and
         backboardd aborted once (`Metal failed to build render pipeline`, a twin vertex stage without VAR1). Each
         twin took 0.3 to 1.35 s to compile on the render thread. iOS 16.4's library has 58 constants, 16.5's
         pipelines.desc names 53 (`fc_base_color` added, the six `fc_has_image_*` gone). `ca_generic=` is left out.
       - Neon's report on `logs/231808-run.log`: `TvdkA2Xhf_Isrc` (vibrantDark; default.pipelinelib has no `Tvdk`)
         had no stand-in and got the window server's module, a pass-through of the vertex colour: a solid quad over
         the glyph's bounds (the square, the rectangles). `TcimBdsoA2Xhf_Icir` got `_Ialp`, which samples texture 3
         that CoreAnimation does not bind for an analytic circle: no circle. `hm_ca_nearest` now never swaps an
         analytic input (`Icir`, `Isqr`, `Isup`) for a sampled one, may leave the blend out (`TcimA2Xhf_Icir`), and
         lets `Tvdk`/`Tvlt` and `Timg`/`Tcim` stand in for each other (the tint lost, the shape kept).
        - Follow-up Metal & display runs (2026-12-06, `logs/084300-run.log` through `logs/100150-run.log`):
          - Control Center icons fixed (`084300`), but dropping `Bdso`/`Bvds`/`Bvcm` on unblended pipelines turned the
            lock screen camera button into a black square; enabling hardware premultiplied source-over blending when
            `hm_ca_nearest` drops a programmable blend fixed it (`090331`, user verified).
          - `backboardd` resprings on `PBGRABaddXm_TcimA2Xhf_Ialp` / `PBGRABsovXm_TcimA2S1Xhf_Ialp` (`VAR1` mismatch)
            came from `hm_bitcode_for` preferring stale `[function label]` over the pipeline lookup; checking
            `hm_ca_pipelines` first eliminated `backboardd` crashes across full 240 s runs (`092812`, `094942`, `100150`).
          - ~5 s freezes on unlock and Control Center pull-down came from ~60 transient `hakios_metal_program_specialize()`
            compiles starving foreground compiles on `gCompilerLock`; gating specialization on 4 hits per 52-byte buffer-0
            key on a background queue yielding to foreground compiles (`hm_fg_compiling`) cut worst commit stalls from
            5342 ms to 414 ms (`092812`, user verified).
          - `fb_measure=1` confirmed the panel refreshes at ~118 Hz (120 Hz, `084300`). `fb_dpu=1` confirmed `VIG0`
            (`0x5e05000`, `CTL_FLUSH` bit 0) fetches `0x85200000` (`090331`).
          - Ported DPU page flipping (`fb_flip=1`) and zero-copy QSEED3Lite scanout (`fb_scanout=1`) from upstream
            `oosexgang/hakios-xnu-kernel` `common` (`8aa0667c`), adapted for SM6375 / DPU 6.9 (`CTL_INTF_FLUSH` `0x110`
            bit 1 for `INTF_1`, underrun `MDP_TOP + 0x14` bit 26, carving below-4 GB flip and scanout buffers from the
            56 MB static gap `0xf8804000..0xfc000000` before resident `RAMDisk`). Verified 3 flip buffers (`0x85200000`,
            `0xf8804000`, `0xf9204000`), 3 scanout slots (`0xf9c04000`, `0xfa704000`, `0xfb204000`), 0 underruns, 0 late
            flushes, and VIG0 QSEED3Lite scaling `1125x2436 -> 1080x2400` (`092812`, `094942`). `defaultSurface()` now
            also claims a scanout slot and `scanoutOf()` falls back cleanly when software dimming (`gBrightness < 100`)
            is active, eliminating alternating brightness flicker (`100150`, user verified).
          - With `metal_gmem_draws=10`, blur corruption flickered in folders and Control Center (`092812`); adding
            `metal_gmem_off=4` (`fbReadOrdered=false`, full GMEM fetch barrier before every framebuffer-fetch draw)
            eliminated CC/folder blur corruption with no GPU time regression (`094942`, `100150`, user verified).
          - SM6375 big/little scheduler fix (`osfmk/arm64/machine_routines.c`, `osfmk/kern/processor.c`):
            `ml_choose_slow_core_partners()` previously paired at most one small core per big core, leaving 4 of SM6375's
            6 Cortex-A55 cores (`cpu4`–`cpu7`) in `primary_map` as fake big cores. Wrapping small cores across the 2
            Cortex-A78 cores under `sched_slow_secondaries` demoted all online A55s (`cpu2`–`cpu6`), raising
            `backboardd`'s A78 draw share from ~50% to 83–87% and dropping average draw encoding from 133 us to 79 us
            (`100150`). Added `fb_flip=1`, `fb_scanout=1`, `fb_dsi_bl=2`, `metal_gmem_draws=10`, and `metal_gmem_off=4`
            to `devices/veux/metal.args`.
          - MIPI-DSI hardware brightness (`fb_dsi_bl=2`, ported from upstream `oosexgang/hakios-xnu-kernel` `common`
            `drivers/board/backlight.c` & `backlight_core.h`): SM6375 DSI0 (`0x5e94000`, version 2.4 `0x20040001`,
            `ctrl 0x1f7` video mode) sends 2-byte MSB-first DCS `0x51` (`4..2047`, matching `Panel_k6s_38_0c_0a_fhdp_dsc_vid.xml`'s
            `39 51 07 FF`) through the TPG command DMA FIFO during video blanking. Verified (`logs/103201-run.log`, user):
            Control Center slider dims/brightens OLED panel cleanly in hardware with 0 errors (`int 0x10001`), keeping
            100% zero-copy `fb_scanout` active at all brightness levels (`229/229` and `236/236` scanned, 45–47 fps peak,
            20–65 us/frame in display driver, 0 underruns, 0 late flushes). Note: `metal_all=1` tested in `102513-run.log`
            still aborts `SpringBoard` and `mediaserverd` on AGX-only `.pipelinelib` archives. (That run's root was the RAM image, from
            which `select-system.py` leaves every `.metallib` out; on Apple's whole volume it works, see **Metal in every process**.)
   - The USB loader's screen is black (user). Restarting a loader that has run 7 cores (`fb reboot`)
     twice left the phone off USB with a black screen; power + volume down, then `set_active b`, works.
   - HakiOS's `BootShim.S` copies the payload only `#ifdef PAYLOAD_BASE`, and `BootShim/Makefile` does
     not define it: pass `PAYLOAD_BASE=0xF0000000` before testing the loader.
3. Display console and the APFS ramdisk from RAM.
4. Touch (GT9896) and buttons (PMIC PON).
5. GPU: malmo's `gpu=1` Adreno 619 freedreno path, CPU rendering as fallback; then Metal (references:
   Pixel 4a Adreno 618 HakiOS Metal plug-in, `oosexgang/hakios-metal`).
6. Wi-Fi (WCN3990, malmo's ath10k shim), haptics (AW8624), audio (amp chip first).

Steps 1 to 5 reached (2026-12-05): iOS boots from RAM to the home screen, touch and buttons work, the
GPU draws through freedreno. From here (the user's plan, 2026-12-05):

1. Rendering speed: more CPU cores (`cpus=N`), the GPU clock above the bring-up's 300 MHz.
2. Metal on the Adreno 619 (references above).
3. Touch: contacts at the screen's edge (ios-sweet patch 0071).
4. Booting from the phone's storage instead of a RAM upload (asks before anything is written).
   - `darwin` carved (2026-12-06, with the user's go-ahead): userdata's f2fs shrunk online to 81.66 GiB
     (`F2FS_IOC_RESIZE_FS`, after moving every file out of the last 20 GiB), then `tools/userdata-carve.py`'s table
     written from Android root, both copies read back. `darwin` is entry 22, `sda23`, LBA 24401920..29644794
     (5242875 blocks of 4096, 20.000 GiB, APFS type); Android's data kept, boot fsck clean.
   - Filled from Android root with `dd` to `/dev/block/by-name/darwin` only, each piece's sha256 checked on the
     phone before and read back after: the IPSW's root volume (`tools/apfs/dmg.py extract --apfs`) at block 0
     (1374208 blocks), the OS cryptex `096-04666-078.dmg` at 1374208 (665600), the App cryptex `096-03536-083.dmg`
     at 2039808 (2560); the data area starts at 2042368 (`UFS_WRITE_FIRST`). `tools/darwin-write.py` is the first
     phone's (sda34) and refuses this one.
   - Run (2026-12-06, `logs/122838-run.log`): `CRYPTEXES=flash FLASHBOOT=1 GL=1 REST=1 METAL_PLUGIN=ca`,
     `./xl ramdisk userland/flashboot.apfs`, `root_apfs=ufs_darwin ufs=2` with `metal.args`: the Darwin volume is
     the root, both cryptexes from `/dev/ufs_darwin,c=1` and `c=2`, GL and Metal up, 22-55 frames a second.
     The user: everything as with the RAM image; the App Library's folder backgrounds a little more opaque and
     the wallpaper previews in Settings wrong.
   - Fixed for it: the libraries over 4 MB (`libOSMesa.8.dylib`, `HakiosMetal`) linked to `/usr/local/redwood`,
     which Apple's volume does not have (CoreAnimation fell back to its software renderer); with `FLASHBOOT=1`
     `build.sh` now puts them in `flashboot.apfs` and links to `/private/preboot/big`.
   - The data volume (2026-12-06, user's go-ahead): `VEUX_DARWIN_WRITE=yes tools/veux-darwin.py datavol` makes a
     12 GB case-sensitive journaled HFS Plus volume (macOS `newfs_hfs` on an attached raw image, root's 0755
     root) for blocks 2042368 to the end and writes only its 3 used runs (9061 blocks), each read back. Run with
     `ufs_write=1 var_hfs=ufs_darwin_data ca_metallib=sim` (`logs/125522-run.log`, 579 characters):
     `[ ok ] mount the data volume on /private/var`, `ufs: 43243 writes into darwin, 1500119040 bytes, read back
     the same; 0 refused`; the user: as good as the run before.
   - Installed (2026-12-06, user's go-ahead): `tools/mk-veux-install.sh` builds `xnu-veux-install.img` (loader with
     `--usb --autorun 10`, the kernel, `root.apfs`, `flashboot.apfs` as the resident image, the flash-root command
     line without `loader_return_after` or `epoch=`); `fastboot flash boot_b`, `set_active b` (old `boot_b` in
     `backups/boot_b.img`). With no command from a computer in 10 s the loader runs the kernel it carries; a command
     in time and it is xl's as before. The user: lock screen with nobody at the cable, the GPU on, settings changed
     in the run before still set (the data volume kept them).
   - Pitfall: XNU keeps 607 characters of the command line. A tree with uncommitted changes adds `-dirty` to
     `hakios_kver`; once that cut `fb_intf=0x5e6b800` to `fb_intf=0x5e` and `beamProbe` panicked on the unaligned
     read. `ufs=2` is ours to pass (the loader does not add it); `metal_fps=1` was dropped to make room.
5. Wi-Fi (WCN3990 over SM6375 MPSS/ICNSS + `ath10k` SNOC) and clean hardware shutdown — **DONE & VERIFIED STANDALONE ON `boot_b` (2026-12-06):**
   - **MPSS modem firmware seeding:** Seeded all 378 modem firmware files (123 MB) into `/private/var/fw` on the persistent HFS+ data volume (`ufs_darwin_data`) via one-shot `seed_fw=1` in `userland/src/init.c` (`logs/181642-run.log`, 0 errors, cleanly unmounted). `devices/veux/modem.args` configures MPSS/IPA/SMEM/IPCC for SM6375.
   - **WCN3990 SNOC IRQs & power rails:** Wired real GIC SPIs (`32 + 0x166`..`0x171`, level-high) in `wifi/lx/src/lx_bus_ath10k.c` + `drivers/wifi/hakios.lx.c` so CE registers are only touched when WCN3990 is awake. Added `hakios_rpm_vote_ldo()` in `drivers/gpu/hakios.adreno.c` and voted all missing/undervolted WCN3990 rails from `veux`'s stock DTB in `drivers/wifi/hakios.wifi.c` (`vdd-cx-mx` `pmr735a_l2` 704 mV, `vdd-smps` `pm6125_s5` 952 mV, `vdd-1.3-rfa` `pm6125_l2` 1304 mV, `vdd-3.3-ch1` `pm6125_l21` 3312 mV).
   - **5 GHz 802.11ac VHT80 fix:** In `drivers/wifi/hakios.wlfw.c`, disabled `WLFW_WLAN_INI_REQ` (`enablefwlog`) on Blair (matching Linux `ath10k`, which leaves it off — turning it on made `wlanmdsp.mbn` crash in `htc.c` `HifLayerSendDoneCallback` at `PC=0xb01c902c` ~18 ms after 5 GHz `WMI_VDEV_START`) and set `msa_size = 0x200000` (2 MB, matching `veux` DTB `wlan@86500000`). Verified 80 MHz VHT80 join on channel 36 (5180 MHz / 5210 MHz center) in 247 ms (`logs/222922-run.log`, user verified standalone on `boot_b`).
   - **iOS `wifid` / `configd` integration:** Added `HakiosWLANHoldRegistry()` / `HakiosWLANReleaseRegistry()` (`adjustBusy(±1)`) in `drivers/wifi/hakios.wlan.cpp` + `hakios.wifi.c` so `configd` waits for `en0` before marking the registry quiet (fixes infinite Wi-Fi spinner and enables DHCP + autoconnect). Set `APPLE80211_UNIT_DBM` on `IOC_RSSI`, implemented `IOC_NOISE` (-95 dBm) and `IOC_RSSI_BOUNDS` (`min=-100, max=-30, threshold=-80`) in `drivers/wifi/hakios.apple80211.c` so filled 1–3 Wi-Fi signal bars appear in the status bar. Fixed join-scan dwell (120/150 ms) and duplicate Auth frames in `wifi/lx/src/lx_80211.c`.
   - **Clean kernel shutdown & hardware power-off:**
     - Skipped `MNT_RDONLY` mounts during `vfs_unmountall(nonsystem)` (`bsd/vfs/vfs_subr.c`) so `/private/var` (HFS+) flushes & unmounts cleanly without ripping `/private/preboot/Cryptexes/OS` out from under live `launchd` (`SIGBUS` panic).
     - Fixed `xnu/files/bsd/miscfs/apfs/apfs_vfsops.c` to hold a `usecount` (`vnode_ref`) instead of an `iocount` on `/dev/ufs_darwin`, eliminating the `vflush(/dev, FORCECLOSE)` deadlock during `vfs_unmountall(system)` (`logs/221744-run.log`).
     - Added PSCI `SYSTEM_OFF` / `SYSTEM_RESET` (`xnu/files/osfmk/arm64/psci_smp.c`) and Qualcomm SM6375 PM6125 PON (`0x5a/0x5b` via SPMI chnl 338) + SoC `PS_HOLD` (`0x0440b000`) hardware power-off (`hakios_pmic_poweroff()` in `drivers/input/hakios.buttons.c`), called from `halt_all_cpus()` (`osfmk/arm64/machine_routines.c`) after cleanly stopping Wi-Fi/modem/ADSP/GPU/UFS on standalone boots (`!loader_return_after`). Verified full hardware power-off standalone on `boot_b` (user report).
6. Next up (remaining hardware bring-up):
   - **Battery level & charging**: done (2026-12-06, `battery=3`, `drivers/power/hakios.battery.c`; the user, from `boot_b` with
     no computer: the level is right, the bolt comes and goes with the cable). Not the PMIC's QG: read only, bit-banged I2C to
     the gauge TI BQ27Z561 at `0x55` on gpio0/1 (`i2c@4a80000`) and the charger TI BQ25890 at `0x6a` on gpio4/5
     (`i2c@4c90000`, "qcom,shared").
     - The gauge needs a pause after each byte (100 us), or bytes arrive shifted by one bit (4343 mV read as 2270); a value is
       taken only from two reads alike and in range. Seen: 4046 of 4411 mAh, design 5000, 329 cycles.
     - Pitfall: the charger's bus gone to 3 s into the boot, its pins kept, hung the phone twice (`logs/230001-run.log`). 40 s
       in, with the pins put back after each use, it answers (`logs/230515-run.log`, `logs/230813-run.log`); which of the two
       matters is not known. For those 40 s the phone shows as unplugged. `battery=4` says each step and waits 8 s before it;
       `battery=2` is the gauge alone.
     - On a computer's port the charger is held to 500 mA (register `00=08`) and the battery still loses 200-370 mA with the
       bolt shown. Its charge current is set to 448 mA (`04=07`); nothing is written to it. A wall charger: not tried yet.
     - The hang is explained since (2026-12-07): UEFI, still running on core 0, reads the charger on the same bus some 1100
       times a second (`logs/121332-run.log`). The kernel now asks the loader to stay off it for each use (`bus_hold` in
       `xnuloader/loader.c`, `hakios_bus_take()` in `drivers/storage/hakios.ufs.c`), so loader and kernel must be of the same
       build. The 40 s wait stays: with 10 s a standalone boot hung (`9ca5b2f5`, before the loader's change; not retried).
   - **Speakers**: play in runs from the computer (2026-12-07, `drivers/audio/hakios.sound.c`, `hakios.speaker.c`, `adsp=1`):
     two AW88261 on `i2c@4c90000` through GENI SE10, sound over SEC_MI2S from the ADSP. Needs the phone's
     `/vendor/etc/aw882xx_acf.bin` in `fw-audio/` at build time (git-ignored).
     - `sound=3`: a 1 kHz test tone for 3 s (`logs/122423-run.log`). `sound=4`: what iOS plays, at most 15 dB under Android's
       level (`sound_below=120`, eighths of a dB, the default).
     - A gap about 0.8 s into a sound is gone with a cushion before it (the user; `logs/124518-run.log`: 0 gaps, 0 underflows).
   - **Haptics** (`haptic=15`, `drivers/haptic/hakios.haptic.c`): AW8624 at `0x5a`, bit-banged on gpio0/1, the gauge's bus
     (`hakios_i2c0_lock()`), reset gpio2.
     - It was given up on after two taps: the chip keeps a short under-voltage in its flags, with the battery at 4.2 V
       (`logs/123416-run.log`). One that is gone 2 ms later is now ignored, as Awinic's driver goes on; over-current,
       over-temperature and over-voltage still switch the motor off for the run.
     - After a failed transfer the chip is restarted a second later. `haptic_drop=3` forces one failure as a test
       (`logs/124815-run.log`): 4 restarts, 92 taps and 36 vibrations. Three of the restarts were real
       (`0x04 <- 0x08 NOT ACKNOWLEDGED`): the cause is not known, and the motor is silent for about a second each time.
   - **Kernel panic with speakers and haptics on: fixed** (2026-12-08; `boot_b` starts with both on, the user).
     The installed image with `haptic=15 sound=4` stopped about 80 s in with
     `kmem_alloc(..., 1048576, 0x100021): failed with 3 @vm_kern.c:178` (`KERN_NO_SPACE`), in `hakios_speaker_prepare()`
     mapping the pin controller (TLMM); a RAM run failed there on 512 KiB (`logs/120132-run.log.tmp`).
     - Cause: `ml_io_map()` takes from an area of 8 MB (8192 KB) and never gives back. With the installed image's drivers and
       `sound=4` the total is 8480 KB (`logs/103241-run.log`). Touch, battery, haptics and speakers each map the same 1 MiB of
       TLMM, and the GPU driver maps 2 MiB of GCC.
     - Fix: the area is 64 MB (`osfmk/arm/io_map.c`, in `xnu/hakios.patch`), and each mapping is logged with the total
       (`io_map:` lines).
     - Two runs of 130 s from a fresh restart with `modem=1 wifi=1 battery=3 adsp=1 haptic=15 sound=4` had no panic, and in
       both the two amplifiers ran (`logs/102929-run.log`, `logs/103241-run.log`).
     - Not explained: why some earlier runs with both on did not panic, and who asked for the 3 MiB that failed on 2026-12-06
       (`logs/160618-run.log.tmp`).
   - A second run without a restart hangs (`logs/102608-run.log.live`, `logs/103515-run.log.live`; the second left the phone in
     Qualcomm's EDL mode). This is the loader's known limit, not the fix above: `xl` restarts the loader before a second run when
     `/tmp/darwin-hakios-phone.ran` is there, and a run script that deletes that file must restart the phone itself.
   - The command line: 1023 characters since 2026-12-08 (loader 0.6 and a kernel with `boot_args` revision 3), 607 before, when
     `logs/102339-run.log` lost `haptic=15 sound=4` without an error. The long line is a field after Apple's structure, so either
     can be older than the other: both then use the short line. Tried in QEMU in the three combinations with 823 characters, and
     on the phone with 803 (`logs/140542-run.log`). `xl` refuses what does not fit (1000, or 607 with an older loader or kernel).
   - **NanoUniverse's shaders** (the Astronomy wallpaper's, out of the IPSW, never committed):
     - All 27 compile on the computer (`tools/air/corpus.py`).
     - `rc.jobs.nanouniverse` (`logs/211815-run.log`): 15 of the 17 fragment stages drew on the Adreno 619 with `air_run`'s
       made-up inputs. `globetrotter_globe_fsh` and `classic_luna_fsh` were refused (`air_run` binds no 3D textures). The
       pixels were not compared with a reference, and the 10 vertex stages were not run.
     - `userland/src/nanouniverse_metal_test.m` (`NANOUNIVERSE=1`, `rc.jobs.nanouniverse-metal`, `metal_nanouniverse=1`) draws
       the `classic_sprite` pair through the Metal plug-in: PASS, 256 of 256 pixels (`logs/105244-run.log`).
     - The Earth poster (`AegirPoster`) is shown the device too with `metal_nanouniverse=1`. `rc.jobs.earth-poster` opens the
       poster switcher with a scripted long press. It died of `CAMetalLayerInvalid`, `unsupported extended range format`
       (`logs/110557-run.log`): it draws in `BGR10_XR_sRGB` (555), which the Adreno has not got. hakios-metal now serves 554 and
       555 as BGRA8 and BGRA8_sRGB (standard range, 8 bits a colour). With that it lived, and linked its stars, Earth, Moon,
       Sun, planet and post-processing pipelines (`logs/110956-run.log`).
     - In that run its `'A008'` surface was refused as a texture. The FourCC is served since, but not exercised: in the next two
       runs (`logs/111301-run.log`, `logs/111551-run.log`) the poster started, did not crash, and made neither the surface nor
       a pipeline. Why is not known. hakios-metal's host tests were not run (no host build of Mesa here).
     - `PhotosPosterProvider` still aborts, in `-[NUDevice_iOS initWithName:]` (`logs/105244-run.log`); it is not shown the device.
   - **The window server was on OpenGL ES whenever the root was the phone's storage** (found and fixed 2026-12-08). Every log with
     `root_apfs=ufs_darwin` from 2026-12-06 13:19 to `logs/104903-run.log` that has the window server up says `hakios-gl: an
     OpenGL ES 3 context for CoreAnimation`, and none has a line of the Metal plug-in. The big system image has a link to the
     plug-in in `/System/Library/Extensions`; Apple's root on `darwin` has not. `init.c` now puts the bundle there at boot (a
     synthetic directory and bindfs; nothing is written to the volume). What was measured or judged by eye in those runs
     was OpenGL ES, whatever this file says of them. With Metal and `modem=1 wifi=1 battery=3 adsp=1 haptic=15 sound=4`: 130 s,
     no panic, no refused draw (`logs/111757-run.log`).
     - From `boot_b` with Metal (2026-12-08, the user): starts, and sound works; **haptics do not**. Everything is slower than
       on OpenGL ES; the dock flickers; opening an application flashes cyan, red, yellow and magenta for about 2 s; a
       screenshot opened in Photos turns grey; Safari's blurred wallpaper and the preview in Settings > Wallpaper are magenta,
       and that screen flickers; the poster switcher is still black.
     - Photographed since with a scripted tour (`fb_flip=0 fb_scanout=0`: the loader's screenshot reads the buffer the driver then
       copies to), so the faults below are the drawing's, not the display's. Wi-Fi and modem were off in these runs.
       - The colours at an application's first launch: its launch picture needs a colour conversion QuartzCore's library has no
         exact variant for (`IxrgN3Oc3c4nlXq`), and `hm_ca_nearest` gave it other conversions (`logs/121822-run.log`,
         `logs/122138-run.log`). It now gets the plain image. Safari, Maps and Settings opened right (`logs/123132-run.log`).
       - The dock as strips of itself, twice in one tour (`logs/121822-run.log`): not seen in three tours without GMEM
         (`metal_gmem_draws=9999`, now in `metal.args`). The fault in GMEM itself is not found.
       - Slow: single passes of 150 to 250 ms on the GPU, in GMEM and without. Full-screen draws with CoreAnimation's uber shader
         (32064 instruction words; compiled for one configuration, 64 to 320). The compiled ones were never met again: the key was
         all 52 bytes of the configuration, and the last word changes from draw to draw (`logs/125832-run.log`). The key is the
         first 44 now, a program is compiled at the first sight of a configuration, and one in the cache is taken at the
         first draw without waiting for the compiler. With the cache filled by one tour the worst pass was 30 ms, not
         249, and nothing was compiled (`logs/131328-run.log` against `logs/123132-run.log`). The first use of something new is still slow once.
         With flipping, scanout, Wi-Fi, modem, sound and haptics on: 110 s, no panic, no refused draw (`logs/131925-run.log`). Not
         compared with OpenGL ES by eye yet.
       - A screenshot opened in Photos was grey: its pixels are alpha first (`Isxr`), and the stand-in sampled the alpha alone. With
         `Isar`, the same order, the colours are right (`logs/134901-run.log`).
       - From `boot_b` (the user, the image before this fix): the dock no longer flashes, still less smooth than OpenGL ES, and now and
         then a black or white flicker with an edge from top left to bottom right. Two triangles make a rectangle with such an edge;
         the cause is not known.
       - 2026-12-08, afternoon: one scripted tour on both renderers, scanout on, the frames shown within 18 ms of the one before: OpenGL
         ES 84 to 87 % (`logs/143424-run.log`, `144742`, `151749`), Metal 62 to 64 % (`144019`, `144941`, `151937`), Metal with
         `anim_max=1` 76 to 78 % (`152206`, `153035`). Without it CoreAnimation ran light animations at 30 a second on Metal, the GPU
         busy under 1 ms for each. Left: heavy frames, 6 to 13 ms of recording and 12 to 14 of the GPU's, one after the other.
         No gain: the memory clock (`ddr_khz=1555000`, which RPM takes: `141041` against `141255`), GMEM (slower: 52 to 53 %, `143622`,
         `143821`), the draws handed to the GPU in parts (`152659`, `153236`; taken out again), `wallpaper_freeze=1` (`152501`).
         `metal_defer=1` is far worse (15 %, `144543`).
       - The dock's strips in GMEM: found. The visibility streams' bins count from the window's corner, and the tiles began at the
         redrawn area's. Broken in `142125`, whole in `142331` (no streams), `142537` (the whole window) and, with the streams for tiles
         from the corner alone, in `142844` and `143157`.
       - Metal drew into the surface the panel was reading, some 200 to 400 times in 1350 frames (`140542`): the window server has two
         and is told of no end of the showing. Likely the flicker with the diagonal edge; `gpu_scanout_gate=2` makes such a submission
         wait (never in vain in `140805`, and at no cost in late frames). Not judged by eye yet.
       - The stand-ins went through an audit of every label asked for so far (65): eight gave a wrong program. The flag `c` is another
         function, whose `buffer(4)` is `float4`, not `half4`: that was the launch pictures' flash.
       - PosterBoard died of SIGBUS reading back the ATX pictures it had written (8 times in 7 runs, `logs/110557-run.log`); it keeps PNG
         now (no crash in `153757`, one run). `PhotosPosterProvider` asserts because it is shown no Metal device.
       - Not solved: the magenta wallpaper in Safari and Settings (PaperBoardUI's own magenta under a picture that is not there), and
         the black poster switcher. In Maps the plus sign in
         "Add" was missing in one tour (`logs/123132-run.log`) and there in the last (`logs/131615-run.log`).
     - Haptics: the same installed image (OpenGL ES) started with `fastboot oem run` played 6 taps and a vibration by its log, with
       sound on. Started standalone, that image's haptics are felt
       and it is as smooth as before Metal (the user). In the Metal image they were not felt twice,
       but a run from the computer has them with either renderer (the user, `logs/133244-run.log`, `logs/133503-run.log`). In both the
       gauge held the data line low past the three quick tries, and the motor was given up on and started again. From the
       tenth such restart of a run on it was silent for 10 s each time, not 1: likely what was met in use. Now a read is tried
       for some 20 ms, and a motor that worked for a minute starts the count again: 7 of 7 taps with the line held 6 times
       (`logs/133846-run.log`).
     - So the install script leaves Metal out again (OpenGL ES); `METAL=1 tools/mk-veux-install.sh` puts it in.
     - Once a standalone start has begun, the loader did not answer `oem log` (2026-12-08). For a log of the installed kernel, start
       it with `fastboot oem run`.
   - **Poster switcher** (uncommitted, the user's experiment in `userland/src/inject_sb.c`): the hooks that kept the lock
     screen's poster switcher and the app switcher's wallpaper overlay away now let them through. The hook is called
     (`logs/135828-run.log`). Not committed: the bug described at `poster_switcher_allowed()` still shows (the user, 2026-12-08;
     seen on OpenGL ES, not judged on Metal yet).
   - Pitfalls of the installed image (2026-12-07):
     - After 6 restarts into HakiOS the phone started Android (the user, 2026-12-08). It is the bootloader's A/B counter:
       a slot nobody marks successful has 7 starts (`fastboot getvar slot-retry-count:b`), and HakiOS does not mark it. `fastboot set_active b` in the
       stock bootloader fills it again. Marking it from HakiOS would write to the partition table: the user decided against it for now (2026-12-08).
     - `mk-veux-install.sh` packs whatever `userland/root.apfs` is there. A RAM build (no `FLASHBOOT=1`) or a test build
       overwrites it: rebuild with the flash line in the script's header first.
     - Any fastboot command within the loader's 10 s cancels the automatic start, a `getvar` too. Start it with
       `fastboot oem run`, or leave the phone alone.
     - A standalone boot leaves no log on the computer. To see one fail, repeat its arguments with `./xl run`.
   - **Metal in every process** (`metal_all=1`, 2026-12-08; `METAL=1 tools/mk-veux-install.sh` sets it). On the flash root, where Apple's
     `.metallib` files with their AIR are, SpringBoard, `mediaserverd`, Safari, Photos, Music and the posters take the device and stay
     up (`190103`, `194804`). By the user's report it fixes the lock screen's player (`MediaRemoteUI` trapped without a device:
     `MediaCoreUI.MetalContext.shared`) and Safari's Add to Home Screen.
     - A `420f` photo's planes as textures (R8Unorm, RG8Unorm, R32Uint) go through a copy of the plane's rows; `1C0h` and `2C08`
       surfaces are read; a device buffer an AIR kernel leaves unbound reads as 0. The photo poster's editor then shows the picture
       (it was green). Its Two-tone and Watercolor styles work since a surface of a program's own memory is read through a
       copy and a colour target may be sampled (`201837`, by the user's report). Not yet: both previews after Done, and the saved
       wallpaper, are black, with nothing refused. Ruled out (`211200`, still black): copies that blits and
       views never wrote back, and one taken while another command buffer still wrote the surface, both mended. The host tests of
       `hakios-metal` were not run for this: they need a Mesa tree for the host that is not here.
     - `PosterBoard` got SIGBUS on the first page of a picture it mapped right after writing it; it reads the file now
       (`inject_app.c`). Why the mapping fails is not known. The poster switcher is still black, with no crash.
     - Screen recording fails in the capture (`replayd`: `didFailWithStatus -12070`), before any encoder.
     - Weather opens and shows the city and "--". It hung in `AMSMescalSession`, waiting for `fairplayd.H2`, which cannot stay here;
       with that job left out (`mkjobs.py`) the request fails at once (`201837`): the widget shows its error, the app is as before.
   - **Bluetooth**: pairs, and an Apple keyboard types (2026-12-08); no sound yet. `drivers/bluetooth/hakios.bt3990.c` and its companions are the OnePlus 6T's
     (kiwiiiii-eth/hakios-xnu-kernel, `fajita`, `0fc680f`; its README reports AirPods and keyboards on the same kind of chip), with
     veux's serial engine 1 (`0x4a84000`), clocks, GPIO61 to 64 and pm6125 supplies (the file's head has the sources).
     - `bt=1` looks, `bt=2` powers the chip and asks its version, `bt=3` loads the firmware, `bt=4` gives it to iOS's `bluetoothd`
       (userland built with `BT=1`). `bt_after=S` (30) is when. The supplies are shared with the Wi-Fi, never voted off.
     - Keyboards: `hakios.hidresource.cpp` stands in for IOHIDFamily's IOHIDResource, `hakios.hidres.c` queues the reports on
       `/dev/hakios-hid` (only `backboardd` may open it), `hid_thread()` in `inject.c` posts the keys. Run 175035, an Apple keyboard
       (0x4c/0x267, classic Bluetooth): it types. What a report says is read by `userland/hid` (Rust, the crate `hidreport`): any
       keyboard layout, media keys, mice; on Apple's keyboards the F-row is what is printed on it, and Fn gives the plain keys.
       By the user's report (181411, 182236): typing, shortcuts, volume, brightness, search, Fn with backspace, and the screen's own
       keyboard back when it disconnects. Play/pause did nothing in 182236, though it
       was posted, and works in the image installed after it (`b4610982`); why is not known. Next and previous did nothing with
       YouTube, which may have no track to go to: not tried with a list of songs. Fn with left or right posts Home and End:
       nothing seen. Mice: only the decoder's tests.
     - Control Center's button takes `BluetoothManager` once, when SpringBoard starts: the registry's `bluetooth` is there from the
       start now, without an address until the controller runs (by the user's report the button works).
     - AirPods Pro play, fall behind and go silent. `bt_stat=1` (`194804`): nothing is lost, the link keeps up, and at the silence
       the packets get small, as encoded silence is. `mediaserverd` reports 259 overloads in 80 s of sound ("the driver taking too
       long", "HAL client proc exceeding io cycle budget"): its audio thread is late. Why is not known, nor whether that is
       what silences it: the overloads are as many while it sounds. The HAL's clock is `mach_absolute_time`, not the controller's.
       In `211200` it fell silent after some 13 s, overloads from the start; the speakers played too shortly to compare.
     - AirDrop needs AWDL (`awdl0`, `wifip2pd`), which nothing here provides.
     - Sound: Apple's `BTAudioHALPlugin.driver`, out of the IPSW, is in the small image's `/hal` with `BT=1`, as in that port. It
       does no harm to the phone's speakers.
     - Another way in, should this one fail: `BT_HCI_TRANSPORT=VIRT:VIRT:PATH` makes `bluetoothd` speak H4 over `PATH-in` and `PATH-out`.
     - `hakios.mpss.c` sends its supplies' voltages under the key `uV`; `hakios_rpm_vote_ldo()` and Linux use `uv`. Likely ignored. Not changed.
     - Runs of 2026-12-08: the chip answers with ROM 0x201, SoC 0x40020150 (165022), which Android's Bluetooth service calls
       `APACHE_VER_1_2_1`: its files are `apbtfw11.tlv` and `apnv11.bin` (the partition's `crbtfw21.tlv` is the same patch, its
       `crnv21.bin` is not the same NVM). The driver looks for the `cr` names first, so only the `ap` pair goes to `../fw-bt`.
       The firmware loads in 1 s at 3.2 Mbaud and six of six HCI commands are answered (170913).
     - The supplies: voted with the modem and the Wi-Fi on, they hang the phone, which then sits in EDL (163306, 164007, 165442).
       Left alone (the default with `wifi=1`; `bt_rails=MASK`) both radios work (172017, 172404). Which vote does it is not known.
       `bt_pause=S` waits before each step, to find such a hang.
     - `bluetoothd` died of SIGABRT some 30 s after its start: it reads the radio's statistics (0xfce2, 0x0d) and asserts when
       "done" comes without them. Answered with an error, it stays (171710: 150 s; 172404, with the Wi-Fi: 170 s).
     - `BT=1 tools/mk-veux-install.sh` adds `bt=4 bt_after=40` and an address (`BT_MAC=`; a made-up local one by default).
   - **Cellular** (MPSS NAS/UIM/SIM/data path — modem already boots and responds to QMI).
   - **Touch edge calibration** (ios-sweet patch 0071), **NFC**, and **Camera**.

## Risks

- Unlocking the bootloader (Mi Unlock) wipes the phone and may need a waiting period.
- Firmware and board data files are pulled from the phone at build time and never committed.
