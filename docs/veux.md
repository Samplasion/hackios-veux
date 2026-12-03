# Redmi Note 11 Pro 5G / POCO X4 Pro 5G (`veux`): port notes

**Status: nothing built or booted on a veux yet.** Every value below comes from a source
listed beside it. Check each one against your own phone's live device tree before using it.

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
| Audio | bolero + wcd937x/wcd938x codec; speaker amp `awinic,aw882xx_smartpa` or `foursemi,fs19xx` (unit-dependent) | Mu-Silicium `veux.dts` |
| Haptics | Awinic AW8624 | Mu-Silicium `veux.dts` |
| Other | IR blaster (`ir-spi-led`), Goodix fingerprint | Mu-Silicium `veux.dts` |
| UEFI | Mu-Silicium `Platforms/Xiaomi/veuxPkg`: FD at `0x9FC00000` size `0x300000`, Android boot image header v3, gzip kernel, appended DTB | Mu-Silicium `Resources/Configs/veux.toml` |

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
2. Boot: Mu-Silicium veux UEFI with `fastboot boot`, then the HakiOS loader; first goal is the kernel
   log on the framebuffer. Nothing is flashed. Check first that this bootloader accepts `fastboot boot`.
3. Display console and the APFS ramdisk from RAM.
4. Touch (GT9896) and buttons (PMIC PON).
5. GPU: malmo's `gpu=1` Adreno 619 freedreno path, CPU rendering as fallback; then Metal (references:
   Pixel 4a Adreno 618 HakiOS Metal plug-in, `oosexgang/hakios-metal`).
6. Wi-Fi (WCN3990, malmo's ath10k shim), haptics (AW8624), audio (amp chip first).

## Risks

- Unlocking the bootloader (Mi Unlock) wipes the phone and may need a waiting period.
- Firmware and board data files are pulled from the phone at build time and never committed.
