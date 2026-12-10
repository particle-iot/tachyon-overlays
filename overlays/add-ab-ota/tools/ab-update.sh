#!/bin/sh
# SWUpdate post-install hook for the Tachyon A/B layout (the pre-install part
# is tachyon-ab-prepare, run by tachyon-ab-install before SWUpdate starts).
#
# postinst: read back what the package wrote into the target slot, write
#           XBL / xbl_config into the target boot LU (from the package if it
#           carries them, otherwise a copy of the running ones), then arm a
#           trial and switch the next boot to the target slot in one step.
set -e
ATTEMPTS=3
XBL_TYPE=DEA0BA2C-CBDD-4805-B4F9-F428251C3E98
XCFG_TYPE=5A325AE4-4276-B66D-0ADD-3494DF27706A
T=/run/ab-update
log() { echo "ab-update: $*"; }

boot=0; abctl --get_boot_slot >/dev/null || boot=$?
case $boot in
    0) TGT=b; TNUM=1; CLUN=1; TLUN=2 ;;
    1) TGT=a; TNUM=0; CLUN=2; TLUN=1 ;;
    *) log "cannot tell the running slot"; exit 1 ;;
esac

lun_disk() { echo /dev/$(ls /sys/class/scsi_disk/0:0:0:$1/device/block/); }
# partition of <disk> with type GUID <guid>
part_by_type() {
    for n in $(sgdisk -p "$1" | awk '$1 ~ /^[0-9]+$/ {print $1}'); do
        t=$(sgdisk -i "$n" "$1" | awk -F': ' '/Partition GUID code/ {print $2}' | cut -d' ' -f1)
        if [ "$t" = "$2" ]; then echo "$1$n"; return 0; fi
    done
    return 1
}
# first <bytes> bytes of <partition> into <file>, read past the page cache; fails on a short read
grab() { dd if="$1" bs=4096 iflag=direct status=none | head -c "$2" > "$3"; [ "$(stat -c %s "$3")" = "$2" ]; }

case "$1" in
postinst)
    # Read back what the package wrote into the target slot before anything is armed.
    [ -f $T/readback.txt ] || { log "no read-back list in the package, not arming"; exit 1; }
    while read -r name size want; do
        case "$name" in
            efifile:*|dtbfile:*)
                case "$name" in efifile:*) part=efi ;; *) part=dtb ;; esac
                M=$(mktemp -d /run/ab-efi.XXXXXX); mount -o ro /dev/disk/by-partlabel/${part}_$TGT $M
                got=$(sha256sum < "$M${name#*:}" | cut -c1-64); umount $M; rmdir $M ;;
            *)
                got=$(dd if=/dev/disk/by-partlabel/${name}_$TGT bs=1M iflag=direct status=none | head -c "$size" | sha256sum | cut -c1-64) ;;
        esac
        [ "$got" = "$want" ] || { log "read-back of $name in slot $TGT does not match, not arming"; exit 1; }
        log "read-back ok: $name ($size bytes)"
    done < $T/readback.txt
    CD=$(lun_disk $CLUN); TD=$(lun_disk $TLUN)
    for pair in "$XBL_TYPE:xbl.img" "$XCFG_TYPE:xbl_config.img"; do
        guid=${pair%%:*}; name=${pair#*:}
        dst=$(part_by_type $TD $guid)
        if [ -f $T/$name ]; then
            what=package; cp $T/$name $T/src.bin
        else
            what="copy of boot LU $CLUN"; src=$(part_by_type $CD $guid)
            grab $src $(blockdev --getsize64 $src) $T/src.bin || { log "boot LU $CLUN $name: read failed"; exit 1; }
        fi
        # The image may be shorter than the partition: compare its own length only.
        n=$(stat -c %s $T/src.bin)
        [ "$n" -gt 0 ] && [ "$n" -le "$(blockdev --getsize64 $dst)" ] || { log "boot LU $TLUN $name: image size $n does not fit"; exit 1; }
        grab $dst $n $T/dst.bin || { log "boot LU $TLUN $name: read failed"; exit 1; }
        if cmp -s $T/src.bin $T/dst.bin; then
            log "boot LU $TLUN $name: already the same, not written"
        else
            dd if=$T/src.bin of=$dst bs=4096 oflag=direct conv=fsync status=none
            grab $dst $n $T/dst.bin && cmp -s $T/src.bin $T/dst.bin || { log "boot LU $TLUN $name: verify failed"; exit 1; }
            log "boot LU $TLUN $name: written ($what, $n bytes)"
        fi
    done
    rm -rf $T
    sync
    abctl --arm $TNUM $ATTEMPTS
    ;;
esac
exit 0
