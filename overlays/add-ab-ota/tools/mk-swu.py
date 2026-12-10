#!/usr/bin/env python3
# Build a signed .swu for the Tachyon A/B layout from a directory of images.
#
# Usage: mk-swu.py <work dir> <release version> <signing key> <signing cert> <output.swu>
#
# The release version is what "tachyon-ab-install --no-downgrade" compares, so it
# has to be a version number (1.2.3 or 1.2.3.4, a semver suffix is allowed).
#
# The work dir must contain:
#   rootfs.ext4.zst.NN   root filesystem image, cut into pieces of rootfs.chunk.size
#                        bytes (uncompressed) and compressed one by one, together with
#                        rootfs.raw.size and rootfs.raw.sha256 of the whole image
#   bootaa64.efi         the UKI, written to EFI/BOOT/bootaa64.efi of the target slot
#   combined-dtb.dtb     the device tree of that kernel, written as a file into the
#                        device tree partition of the target slot (overlays that
#                        tachyon-ab-prepare copied there stay)
#   ab-update.sh         the post-install script
#   compat               one line, <distribution>-<region> of the root filesystem
#                        (ubuntu-RoW, ubuntu-NA); tachyon-ab-install only accepts a
#                        package whose line equals that of the running system
# and may contain:
#   <partition>.img      image for the firmware partition <partition>_<slot>, for any
#                        partition in FW below (tz.img, aop.img, core_nhlos.img, ...)
#   xbl.img, xbl_config.img   written to the target boot LU by ab-update.sh
# The root filesystem, the UKI and the device tree are all required: the kernel
# in the UKI, the modules in the root filesystem and the device tree are one
# build, and the target slot may hold nothing at all (first update of a board). Firmware is optional because
# tachyon-ab-prepare copies the running firmware into the target slot first;
# what the package carries then replaces that copy. core_nhlos holds the modem
# firmware, which differs by region: that is what the compat line protects.
# The package has one set of entries per slot (stable,slot_a / stable,slot_b);
# tachyon-ab-install picks the set of the slot that is not running.
import hashlib, os, re, subprocess, sys
# The firmware partitions that exist once per slot (the list of tachyon-ab-prepare
# without dtb, which is updated as a file).
FW = ('aop apdp xbl_ramdump uefi tz hyp mdtpsecapp mdtp devcfg qupfw uefisecapp imagefv shrm '
      'multiimgoem cpucp qweslicstore core_nhlos').split()
wd, rel, key, cert, out = sys.argv[1:6]
if not re.match(r'\d+(\.\d+){2,3}([-+].*)?$', rel):
    sys.exit('mk-swu.py: the release version must look like 1.2.3 or 1.2.3.4, got %r' % rel)
def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()
have = lambda n: os.path.exists(os.path.join(wd, n))
chunks = sorted(n for n in os.listdir(wd) if n.startswith('rootfs.ext4.zst.'))
if not chunks or not have('bootaa64.efi') or not have('combined-dtb.dtb'):
    sys.exit('mk-swu.py: %s must hold the root filesystem pieces (rootfs.ext4.zst.NN), bootaa64.efi and combined-dtb.dtb' % wd)
if not have('compat'):
    sys.exit('mk-swu.py: %s/compat is missing (<distribution>-<region>, for example ubuntu-RoW)' % wd)
compat = open(wd + '/compat').read().strip()
if not re.match(r'[A-Za-z0-9.]+-[A-Za-z0-9.]+$', compat):
    sys.exit('mk-swu.py: compat must be <distribution>-<region>, got %r' % compat)
chunk_size = int(open(wd + '/rootfs.chunk.size').read())
raw_size = int(open(wd + '/rootfs.raw.size').read())
if (raw_size + chunk_size - 1) // chunk_size != len(chunks):
    sys.exit('mk-swu.py: rootfs.raw.size (%d) does not fit %d pieces of %d bytes' % (raw_size, len(chunks), chunk_size))
fw = [p for p in FW if have(p + '.img')]
files_in_cpio = []
def stanza(s):
    images, files, scripts = [], [], []
    rb = []
    # cpio (newc/crc) cannot hold a file of 4 GiB or more, so the rootfs travels as several compressed pieces written at increasing offsets
    for i, n in enumerate(chunks):
        images.append('{ filename = "%s"; device = "/dev/disk/by-partlabel/system_%s"; type = "raw"; compressed = "zstd"; installed-directly = true; offset = "%d"; sha256 = "%s"; }' % (n, s, i * chunk_size, sha(wd + '/' + n)))
    rb.append('system %s %s' % (open(wd + '/rootfs.raw.size').read().strip(), open(wd + '/rootfs.raw.sha256').read().strip()))
    for p in fw:
        f = wd + '/' + p + '.img'
        images.append('{ filename = "%s.img"; device = "/dev/disk/by-partlabel/%s_%s"; type = "raw"; installed-directly = true; sha256 = "%s"; }' % (p, p, s, sha(f)))
        rb.append('%s %d %s' % (p, os.path.getsize(f), sha(f)))
    rb.append('efifile:/EFI/BOOT/bootaa64.efi %d %s' % (os.path.getsize(wd + '/bootaa64.efi'), sha(wd + '/bootaa64.efi')))
    files.append('{ filename = "bootaa64.efi"; path = "/EFI/BOOT/bootaa64.efi"; device = "/dev/disk/by-partlabel/efi_%s"; filesystem = "vfat"; sha256 = "%s"; }' % (s, sha(wd + '/bootaa64.efi')))
    rb.append('dtbfile:/combined-dtb.dtb %d %s' % (os.path.getsize(wd + '/combined-dtb.dtb'), sha(wd + '/combined-dtb.dtb')))
    files.append('{ filename = "combined-dtb.dtb"; path = "/combined-dtb.dtb"; device = "/dev/disk/by-partlabel/dtb_%s"; filesystem = "vfat"; sha256 = "%s"; }' % (s, sha(wd + '/combined-dtb.dtb')))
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
    description = "Tachyon A/B release %s";
    hardware-compatibility: [ "%s" ];
    tachyon = {
        hardware-compatibility: [ "%s" ];
        stable = {
%s
%s
        };
    };
}
''' % (rel, rel, compat, compat, stanza('a'), stanza('b'))
open(wd + '/sw-description', 'w').write(desc)
subprocess.check_call(['openssl', 'cms', '-sign', '-in', wd + '/sw-description', '-out', wd + '/sw-description.sig',
                       '-signer', cert, '-inkey', key, '-outform', 'DER', '-nosmimecap', '-binary'])
order = ['sw-description', 'sw-description.sig'] + [n for n in ['ab-update.sh', 'readback.txt', 'xbl.img', 'xbl_config.img'] + [p + '.img' for p in fw] + ['combined-dtb.dtb', 'bootaa64.efi'] if have(n)] + chunks
p = subprocess.Popen(['cpio', '-o', '-H', 'crc', '--quiet'], stdin=subprocess.PIPE, stdout=open(out, 'wb'), cwd=wd)
p.communicate(('\n'.join(order) + '\n').encode())
assert p.returncode == 0
print('wrote', out, os.path.getsize(out), 'bytes;', 'contents:', ' '.join(order))
