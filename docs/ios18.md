# iOS 18 on veux: a first step

Not a port: one experiment, and what it showed. The daily system is iOS 16.5.

**Result (2026-12-08, `logs/210303-run.log`)**: launchd of iOS 18.7.8 (22H352, the iPhone XR's image) runs as process 1 on this tree's
XNU 8796, finishes its early boot and starts two jobs: `/bin/expr 6 '*' 7` says 42, `/bin/cat` the `SystemVersion.plist`. It all runs
from memory, with no shared cache: the restore ramdisk has its libraries as files. iOS 16.5 runs on the same kernel as before
(`logs/210434-run.log`).

## How

The image is arm64e and these cores have no pointer authentication. The way is Bergamota's (ry-diffusion/bergamota, MIT, its XNU patches
APSL 2.0), which runs this iOS on a Poco F1:

- The instructions that would fault are rewritten in the files (`renegade-rs strip --sign`): `RETAA` becomes `RET`, `BLRAA` `BLR`,
  `LDRAA` `LDR`; `PAC*`, `AUT*` and `XPAC*` become `NOP`. The files are signed again, ad hoc.
- The kernel, with the boot-arg `arm64e_nopac=1` and for arm64e programs alone: takes the binaries, tells dyld `ptrauth_disabled=1`,
  leaves the pointers of chained fixups unsigned, answers `mach_ports_lookup` and `mach_ports_register` as iOS 18 asks them, and says there
  are no exclaves. From Bergamota's 0131, 0135, 0138, 0139 and 0156.

## Again

`tools/ios18-prep/mkimage.sh RAMDISK.apfs WORKDIR` makes the root; the ramdisk is the user's own, out of Apple's IPSW. No storage is named:

    DEVICE=veux ./xl ramdisk WORKDIR/ios18-root.apfs
    DEVICE=veux XL_RAMDISK=none XL_SECS=60 XL_CMDLINE="-v hv_wdt_pet=1 bootcpu=7 cpus=4 arm64e_nopac=1 launchd_unsecure_cache=1 launchd_disable_all_timeouts=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt=-1" ./xl run

## Next

The shared cache: its slide info is version 5, which XNU 8796 does not know, and it is larger than the 4 GB shared region. Bergamota's 0140 is
for both, and changes limits iOS 16.5 uses too. The A12's `FJCVTZS`, which these cores lack, needs 0141. Then `backboardd`, with the
IOSurface and framebuffer interfaces of iOS 18.
