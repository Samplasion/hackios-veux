# veux UEFI changes

`uefi/apply.sh veux` copies `files/` over Mu-Silicium (at `uefi/BASE`, `e51cd877`) after HakiOS's own
changes. Why each file is here is in [docs/veux.md](../../../docs/veux.md), Order step 2.

- `Silicon/Qualcomm/QcomPkg/Drivers/RamManagerDxeLegacy/`: Mu-Silicium's QcomPkg `RamManagerDxe` as it was
  at `96615491`, before `8c321aab` replaced it, unchanged but for its `BASE_NAME` and `FILE_GUID`.
  Copyright The Linux Foundation and Sunflower2333; BSD-3-Clause, licence text in `RamManager.c`.
- `Platforms/Xiaomi/veuxPkg/`: Mu-Silicium's veux platform files (Project Silicium,
  BSD-2-Clause-Patent) with the legacy RAM driver in `APRIORI.inc`, `DXE.inc` and `veux.dsc` in place of
  `SiliciumPkg/Drivers/RamManagerDxe` (`veux.fdf`), and `QcomWDogDxe`, `FontDxe` (`APRIORI.inc`) and
  `QcomMpmTimerDxe` (`DXE.inc`) put back after `debde7c4`. `MinidumpTADxe` stays out: since Binaries
  `c18770c2` it is unpatched and crashes veux.
- `Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/XnuLoader.c`: HakiOS's loader with the write of its
  log to the `logdump` partition only when the build defines `XNU_LOG_TO_DISK`: nothing is written to
  this phone's storage without asking first (AGENTS.md).

The vendor drivers under `Binaries/veux` come from Mu-Silicium's Binaries submodule and are not kept here.
