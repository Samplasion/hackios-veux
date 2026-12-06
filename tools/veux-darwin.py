#!/usr/bin/env python3
"""veux's darwin partition, written from Android (adb, root): the Redmi Note 11 Pro 5G's own counterpart of
darwin-write.py (which is the first phone's, sda34, and refuses this one).

usage:
  veux-darwin.py check                      darwin's identity, read from the phone now          (writes nothing)
  veux-darwin.py sum BLOCK COUNT            sha256 of COUNT blocks of darwin from BLOCK         (writes nothing)
  veux-darwin.py write IMAGE BLOCK          with VEUX_DARWIN_WRITE=yes: IMAGE at BLOCK, read back and compared
  veux-darwin.py datavol                    with VEUX_DARWIN_WRITE=yes: a new, empty HFS Plus data volume from
                                            DATA_FIRST to the end (empties the one there); only its used blocks
                                            are written

Blocks are darwin's own, 4096 bytes, from the partition's start. The layout (docs/veux.md, Order step 4):
  0..1374207        the Darwin root volume (IPSW 096-04088-077.dmg, its APFS partition)
  1374208..2039807  the OS cryptex  (096-04666-078.dmg as it is)
  2039808..2042367  the App cryptex (096-03536-083.dmg as it is)
  2042368..         the data volume, /private/var (var_hfs=ufs_darwin_data)

Before every write, in the same root shell as dd: /dev/block/by-name/darwin is /dev/block/sda23, whose sysfs
PARTNAME is darwin, partition 23, start 195215360 and size 41943000 sectors of 512 (as tools/userdata-carve.py
made it, 2026-12-06). Anything else: no write. dd only ever writes /dev/block/by-name/darwin, inside it, from a
copy on the phone whose sha256 is checked first; afterwards the blocks are read back and compared.

Every attempt goes into logs/veux-darwin.log. Python is fine here: a dev tool on the computer, nothing on the phone.
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import time

BS = 4096
NODE = '/dev/block/sda23'
DEV = '/dev/block/by-name/darwin'
PARTN = 23
START = 195215360                       # sectors of 512
SECTORS = 41943000
BLOCKS = SECTORS * 512 // BS            # 5242875
DATA_FIRST = 2042368                    # drivers/storage/hakios.ufs.c UFS_WRITE_FIRST
TMP = '/data/local/tmp/veux-darwin.img'

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(ROOT, 'logs', 'veux-darwin.log')


def log(line):
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, 'a') as f:
        f.write('%s %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), line))
    print('veux-darwin: ' + line)


def phone(script):
    r = subprocess.run(['adb', 'shell', 'su -c sh'], input=script.encode(), capture_output=True, timeout=7200)
    out = (r.stdout + r.stderr).decode(errors='replace')
    if r.returncode != 0:
        sys.exit('veux-darwin: the phone said %d: %s' % (r.returncode, out[-600:]))
    return out


# the identity check, as shell, run in the same shell right before anything is written
GUARD = '''
set -e
[ "$(readlink %(dev)s)" = %(node)s ] || { echo "darwin is not %(node)s"; exit 3; }
u=/sys/class/block/sda%(n)d
grep -qx PARTNAME=darwin $u/uevent || { echo "sda%(n)d is not named darwin"; exit 3; }
[ "$(cat $u/partition)" = %(n)d ] || { echo "partition number wrong"; exit 3; }
[ "$(cat $u/start)" = %(start)d ] || { echo "start wrong: $(cat $u/start)"; exit 3; }
[ "$(cat $u/size)" = %(size)d ] || { echo "size wrong: $(cat $u/size)"; exit 3; }
''' % dict(dev=DEV, node=NODE, n=PARTN, start=START, size=SECTORS)


def check():
    print(phone(GUARD + 'echo "darwin: %s, partition %d, sectors %d from %d: as expected"\n'
                % (NODE, PARTN, SECTORS, START)).strip())


def phone_sum(block, count):
    out = phone(GUARD + 'dd if=%s bs=%d skip=%d count=%d 2>/dev/null | sha256sum\n' % (DEV, BS, block, count))
    return out.split()[0]


def bounds(block, count):
    if block < 0 or count <= 0 or block + count > BLOCKS:
        sys.exit('veux-darwin: blocks %d..%d are not inside darwin (0..%d)' % (block, block + count - 1, BLOCKS - 1))


def sha256_file(path, offset=0, length=None):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        f.seek(offset)
        left = length if length is not None else os.path.getsize(path) - offset
        while left:
            b = f.read(min(left, 1 << 22))
            if not b:
                break
            h.update(b)
            left -= len(b)
    return h.hexdigest()


def allowed():
    if os.environ.get('VEUX_DARWIN_WRITE') != 'yes':
        sys.exit('veux-darwin: writes need VEUX_DARWIN_WRITE=yes')


def write(image, block):
    allowed()
    size = os.path.getsize(image)
    if size % BS:
        sys.exit('veux-darwin: %s is not a whole number of blocks' % image)
    count = size // BS
    bounds(block, count)
    want = sha256_file(image)
    log('write %s (%d blocks, sha256 %s) at block %d' % (image, count, want, block))
    subprocess.run(['adb', 'push', image, TMP], check=True)
    phone(GUARD + '''
[ "$(sha256sum %(tmp)s | cut -d' ' -f1)" = %(want)s ] || { echo "the copy on the phone is not the image"; exit 4; }
dd if=%(tmp)s of=%(dev)s bs=%(bs)d seek=%(block)d count=%(count)d conv=notrunc,fsync 2>/dev/null
sync; echo 3 > /proc/sys/vm/drop_caches; rm -f %(tmp)s
''' % dict(tmp=TMP, want=want, dev=DEV, bs=BS, block=block, count=count))
    got = phone_sum(block, count)
    log('read back %s: %s' % (got, 'same' if got == want else 'DIFFERENT'))
    if got != want:
        sys.exit(1)


def hfs_used(path):
    """Runs [first, count] of the allocation blocks an HFS Plus volume uses, from its own bitmap."""
    with open(path, 'rb') as img:
        img.seek(1024)
        vh = img.read(512)
        if struct.unpack('>H', vh[0:2])[0] not in (0x482B, 0x4858):
            sys.exit('veux-darwin: no HFS Plus volume header')
        block_size, total = struct.unpack('>II', vh[40:48])
        if block_size != BS:
            sys.exit('veux-darwin: HFS block size %d' % block_size)
        fork = vh[112:192]
        bitmap = bytearray()
        for i in range(8):
            start, count = struct.unpack('>II', fork[16 + 8 * i:24 + 8 * i])
            if count:
                img.seek(start * BS)
                bitmap += img.read(count * BS)
    runs = []
    for b in range(total):
        if bitmap[b >> 3] & (0x80 >> (b & 7)):
            if runs and runs[-1][0] + runs[-1][1] == b:
                runs[-1][1] += 1
            else:
                runs.append([b, 1])
    # the alternate volume header, in the volume's second-to-last 512 bytes: in the last block, always written
    if not runs or runs[-1][0] + runs[-1][1] != total:
        runs.append([total - 1, 1])
    return total, runs


def datavol():
    """newfs_hfs on a disk image of the data area's exact size (macOS: hdiutil attaches it as a disk)."""
    allowed()
    blocks = BLOCKS - DATA_FIRST
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, 'data.hfs')
        with open(path, 'wb') as f:
            f.truncate(blocks * BS)
        disk = subprocess.run(['hdiutil', 'attach', '-nomount', '-imagekey', 'diskimage-class=CRawDiskImage', path],
                              check=True, capture_output=True, text=True).stdout.split()[0]
        try:
            # case-sensitive, journaled, root's 0755 root (otherwise Darwin takes it for a volume to migrate)
            subprocess.run(['newfs_hfs', '-s', '-J', '-b', str(BS), '-U', '0', '-G', '0', '-M', '755',
                            '-v', 'Data', disk.replace('/dev/disk', '/dev/rdisk')], check=True)
        finally:
            subprocess.run(['hdiutil', 'detach', disk], check=True, capture_output=True)
        total, runs = hfs_used(path)
        if total != blocks:
            sys.exit('veux-darwin: the volume has %d blocks, the data area %d' % (total, blocks))
        # block 0 holds the volume header (at 1024): written with the runs if in use, as the bitmap says it is
        log('datavol: %d blocks, %d runs used (%d blocks)' % (total, len(runs), sum(c for _, c in runs)))
        for first, count in runs:
            piece = os.path.join(tmp, 'piece')
            with open(path, 'rb') as src, open(piece, 'wb') as dst:
                src.seek(first * BS)
                dst.write(src.read(count * BS))
            write(piece, DATA_FIRST + first)


def main():
    a = sys.argv[1:]
    if a == ['check']:
        check()
    elif len(a) == 3 and a[0] == 'sum':
        bounds(int(a[1], 0), int(a[2], 0))
        print(phone_sum(int(a[1], 0), int(a[2], 0)))
    elif len(a) == 3 and a[0] == 'write':
        write(a[1], int(a[2], 0))
    elif a == ['datavol']:
        datavol()
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
