# Agent instructions: HakiOS port for the Redmi Note 11 Pro 5G (`veux`)

This branch (`veux`) ports HakiOS to the Xiaomi Redmi Note 11 Pro 5G / POCO X4 Pro 5G
(`veux`, Qualcomm SM6375 "blair", Adreno 619). It starts from the Moto G85 (`malmo`, same SoC)
iOS 16.5 port, branch `backup/pre-common-2026-11-24` of `pixelpixys/hakios-malmo`.
The plan and the hardware notes are in [docs/veux.md](docs/veux.md).

Rules for every change:

- Nothing of Apple's, Xiaomi's or a vendor's is committed: no IPSW, firmware, kernelcache, device
  tree dump, board data file or screenshot showing personal data. Pull firmware from the phone at
  build time.
- Nothing is written to the phone's storage without asking the user first. This phone's bootloader
  refuses `fastboot boot`, so the supported path is the HakiOS UEFI image on the inactive slot's boot
  partition (`boot_b`), with Android left on slot `a` (docs/veux.md, Order step 2). Never write slot
  `a` or the bootloader.
- Credit and keep the licence of every piece of code taken from another port.

## Languages and crates

Do not rewrite logic that already exists in popular Rust crates or in reference repos' crates.

1. Popular crates.io libraries first for standard formats and protocols (`uefi`, `android-sparse`,
   `lzfse_rust`, `lzma-rs`, `flate2`, `zip`, `plist`, `simple_asn1`, `object`, `goblin`, `gimli`,
   `addr2line`, `macos-unifiedlogs`, `ureq`, `clap`, ...).
2. Then akshaynexus/OneiOS library crates, imported as Cargo git dependencies pinned to a commit
   (MIT), e.g. `oneios-image = { git = "https://github.com/akshaynexus/OneiOS", rev = "<commit>" }`:
   host tooling under `tools/oneios-tool/crates/*` (oneios-image, oneios-imagebuild, oneios-tweaks,
   oneios-ios, oneios-sym, oneios-ksym, oneios-log, oneios-ioslog, oneios-a64, oneios-prelink,
   oneios-kernel, oneios-phone, ...) and on-device runtime crates under `runtime/*` (xh-core,
   xnuhost-abi, xnuloader, onebridges, oneencoder, ...).
3. Existing Rust CLIs, installed with Cargo rather than reimplemented (MIT; read their READMEs):
   `cargo install --git https://github.com/akshaynexus/iOSPlus10 op10tool` (sparse images,
   `uefi-unpack`, `uefi-portpatch`, `ipsw-get`, `im4p`, boot log capture) and
   `cargo install --git https://github.com/akshaynexus/OneiOS oneios-tool` (`sym`, `log`, `ioslog`,
   `image`, `a64`, `prelink`, ...).
4. Only when nothing above covers it: new code in Rust (boot tools, loaders, UEFI apps with the
   `uefi` crate, host and flashing tools, daemons, driver logic behind a thin C/C++ shim), added as
   subcommands in the same style. C or C++ only where Rust can't go: XNU itself, IOKit's C++
   interfaces, patches to existing C/C++ code, vendor ABIs. No Python in anything that ships or runs
   on the device; Python is fine for small dev scripts.

Keep licences and credit every imported or reused crate.

## iOSOnAnd tracker

This port's per-phone status is on the iOSOnAnd tracker
(https://hackios.appaiproxy.com/device/redmi-note-11-pro-5g), repo `Samplasion/hackios-veux`, phone
`redmi-note-11-pro-5g`.
Follow the `iosonand-tracker` skill (`.claude/skills/iosonand-tracker/SKILL.md`; latest at
https://hackios.appaiproxy.com/SKILL.md):

- keep `cli.mjs` outside the repo (`~/.local/share/iosonand/cli.mjs`) and read it and check its
  sha256 before running it;
- ask the user once how tracker updates and release posts should go (`auto`, `ask`, `off` in
  `~/.config/iosonand/agent-prefs.json`) and update after a phone boot or release as they chose;
- always ask and show the file and caption before uploading any image or video (`--photo`,
  `media-upload`, `update` with files), even when updates are set to `auto`;
- never include personal data, vendor files or keys, and only claim what a log, capture or pushed
  doc shows. Anything unproven stays `unknown`.
