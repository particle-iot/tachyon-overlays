#!/usr/bin/env python3
# Build a signed .swu for the Tachyon A/B layout from a directory of images.
#
# Usage: mk-swu.py <work dir> <release name> <signing key> <signing cert> <output.swu>
#
# The work dir must contain:
#   rootfs.ext4.zst.NN   root filesystem image, cut into pieces of rootfs.chunk.size
#                        bytes (uncompressed) and compressed one by one, together with
#                        rootfs.raw.size and rootfs.raw.sha256 of the whole image
#   bootaa64.efi         the UKI, written to EFI/BOOT/bootaa64.efi of the target slot
#   ab-update.sh         the post-install script
# and may contain:
#   uefi.img             UEFI image, padded to the partition size
#   xbl.img, xbl_config.img   written to the target boot LU by ab-update.sh
# The root filesystem and the UKI are both required: the kernel in the UKI and
# the modules in the root filesystem are one build, and the target slot may
# hold nothing at all (first update of a board). Firmware is optional because
# tachyon-ab-prepare copies the running firmware into the target slot first.
# The package has one set of entries per slot (stable,slot_a / stable,slot_b);
# tachyon-ab-install picks the set of the slot that is not running.
import hashlib, os, subprocess, sys
wd, rel, key, cert, out = sys.argv[1:6]
def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()
have = lambda n: os.path.exists(os.path.join(wd, n))
chunks = sorted(n for n in os.listdir(wd) if n.startswith('rootfs.ext4.zst.'))
if not chunks or not have('bootaa64.efi'):
    sys.exit('mk-swu.py: %s must hold both the root filesystem pieces (rootfs.ext4.zst.NN) and bootaa64.efi' % wd)
chunk_size = int(open(wd + '/rootfs.chunk.size').read())
files_in_cpio = []
def stanza(s):
    images, files, scripts = [], [], []
    rb = []
    # cpio (newc/crc) cannot hold a file of 4 GiB or more, so the rootfs travels as several compressed pieces written at increasing offsets
    for i, n in enumerate(chunks):
        images.append('{ filename = "%s"; device = "/dev/disk/by-partlabel/system_%s"; type = "raw"; compressed = "zstd"; installed-directly = true; offset = "%d"; sha256 = "%s"; }' % (n, s, i * chunk_size, sha(wd + '/' + n)))
    rb.append('system %s %s' % (open(wd + '/rootfs.raw.size').read().strip(), open(wd + '/rootfs.raw.sha256').read().strip()))
    if have('uefi.img'):
        images.append('{ filename = "uefi.img"; device = "/dev/disk/by-partlabel/uefi_%s"; type = "raw"; installed-directly = true; sha256 = "%s"; }' % (s, sha(wd + '/uefi.img')))
        rb.append('uefi %d %s' % (os.path.getsize(wd + '/uefi.img'), sha(wd + '/uefi.img')))
    rb.append('efifile:/EFI/BOOT/bootaa64.efi %d %s' % (os.path.getsize(wd + '/bootaa64.efi'), sha(wd + '/bootaa64.efi')))
    files.append('{ filename = "bootaa64.efi"; path = "/EFI/BOOT/bootaa64.efi"; device = "/dev/disk/by-partlabel/efi_%s"; filesystem = "vfat"; sha256 = "%s"; }' % (s, sha(wd + '/bootaa64.efi')))
    for n in ('xbl.img', 'xbl_config.img'):
        if have(n):
            files.append('{ filename = "%s"; path = "/run/ab-update/%s"; sha256 = "%s"; }' % (n, n, sha(wd + '/' + n)))
    open(wd + '/readback.txt', 'w').write('\n'.join(rb) + '\n')
    files.append('{ filename = "readback.txt"; path = "/run/ab-update/readback.txt"; sha256 = "%s"; }' % sha(wd + '/readback.txt'))
    scripts.append('{ filename = "ab-update.sh"; type = "shellscript"; sha256 = "%s"; }' % sha(wd + '/ab-update.sh'))
    j = lambda l: ',\n                    '.join(l)
    return '''            slot_%s: {
                images: (
                    %s
                );
                files: (
                    %s
                );
                scripts: (
                    %s
                );
            };''' % (s, j(images), j(files), j(scripts))
desc = '''software =
{
    version = "%s";
    description = "Tachyon A/B test release %s";
    hardware-compatibility: [ "1.0" ];
    tachyon = {
        hardware-compatibility: [ "1.0" ];
        stable = {
%s
%s
        };
    };
}
''' % (rel, rel, stanza('a'), stanza('b'))
open(wd + '/sw-description', 'w').write(desc)
subprocess.check_call(['openssl', 'cms', '-sign', '-in', wd + '/sw-description', '-out', wd + '/sw-description.sig',
                       '-signer', cert, '-inkey', key, '-outform', 'DER', '-nosmimecap', '-binary'])
order = ['sw-description', 'sw-description.sig'] + [n for n in ('ab-update.sh', 'readback.txt', 'xbl.img', 'xbl_config.img', 'uefi.img', 'bootaa64.efi') if have(n)] + chunks
p = subprocess.Popen(['cpio', '-o', '-H', 'crc', '--quiet'], stdin=subprocess.PIPE, stdout=open(out, 'wb'), cwd=wd)
p.communicate(('\n'.join(order) + '\n').encode())
assert p.returncode == 0
print('wrote', out, os.path.getsize(out), 'bytes;', 'contents:', ' '.join(order))
