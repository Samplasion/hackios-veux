#!/bin/sh
# The iOS 18 launchd test's root, from the iPhone XR's restore ramdisk (docs/ios18.md). Nothing of Apple's goes into the repository.
# usage: mkimage.sh RAMDISK.apfs WORKDIR     -> WORKDIR/ios18-root.apfs
# IOS18PREP and RENEGADE name the two programs (cargo build --release here; cargo install --git ... --rev ... for renegade-rs)
set -e
REPO=$(cd "$(dirname "$0")/../.." && pwd)
RAMDISK=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
IOS18PREP=${IOS18PREP:-$REPO/tools/ios18-prep/target/release/ios18prep}
RENEGADE=${RENEGADE:-renegade-rs}
mkdir -p "$2" && cd "$2"
rm -rf stage ios18-root.apfs
"$IOS18PREP" "$RAMDISK" "$PWD/stage" "$PWD/manifest.txt" > prep.log
: > strip.log
while read -r f; do
	chmod u+w "stage/$f"
	"$RENEGADE" strip --sign "stage/$f" >> strip.log
done < machos.txt
# two jobs that say what they did on the console
job() {
	p=System/Library/LaunchDaemons/$1.plist
	label=$1; shift
	{
		printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>\n'
		printf '<key>Label</key><string>%s</string>\n<key>ProgramArguments</key><array>' "$label"
		for a in "$@"; do printf '<string>%s</string>' "$a"; done
		printf '</array>\n<key>RunAtLoad</key><true/>\n'
		printf '<key>StandardOutPath</key><string>/dev/console</string>\n'
		printf '<key>StandardErrorPath</key><string>/dev/console</string>\n</dict></plist>\n'
	} > "stage/$p"
	echo "100644 0 0 $p" >> manifest.txt
}
job com.hakios.ios18.expr /bin/expr 6 '*' 7
job com.hakios.ios18.version /bin/cat /System/Library/CoreServices/SystemVersion.plist
PYTHONDONTWRITEBYTECODE=1 python3 "$REPO/tools/apfs/mkapfs.py" -o ios18-root.apfs "iOS18=stage,manifest=manifest.txt" | tail -1
