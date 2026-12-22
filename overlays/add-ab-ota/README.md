# add-ab-ota

OS side of the Tachyon A/B update path. This is the code that ran in the
feasibility test on Ubuntu 24.04. It is part of the Ubuntu 24.04 common stack
and needs the A/B partition layout and the slot-aware boot firmware.

## What it installs

| On the device | What it does |
| --- | --- |
| `/usr/sbin/abctl` | Qualcomm's abctl (from `meta-qcom-abota`, revision 54d5dc9) with the EFI-variable backend replaced. Slot and trial state are kept in the trial boot record of the `recoveryinfo` partition and in the UFS attribute `bBootLunEn`. Adds `--arm <slot> <count>`, `--confirm` and `--status`. |
| `swupdate` | From the distribution. Its daemon units are disabled; installs are one-shot. |
| `/usr/local/sbin/tachyon-ab-install` | Entry point: checks the package, runs `tachyon-ab-prepare`, then SWUpdate for the slot that is not running. One installation at a time. Rejects a package built for another distribution or region (it compares the package with `distribution` and `region` in `/etc/particle/distro_versions.json`). With `--no-downgrade` it also rejects a package older than the running release; without it an older release can be installed. |
| `/usr/local/sbin/tachyon-ab-prepare` | Refuses while a trial is unconfirmed, copies the firmware partitions and the device tree partition of the running slot into the other slot and reads them back, makes sure the other EFI partition has a filesystem. |
| `tachyon-ab-confirm.service` | Once per boot: health check, then `abctl --confirm`. Reboots when the check fails during a trial. |

The slot-aware initramfs scripts (`mount-vendor`, `tachyon-slot-root`) are in
`add-fstab-mounts`, because that overlay regenerates the initramfs. It also
installs the udev rule that links the device tree partition of the booted slot
as `/dev/tachyon/dtb`, which the fstab mounts at `/boot/dtb_a`.

## tools/

Not copied into the image.

- `mk-swu.py` builds a signed `.swu` from a directory of images. Every package
  carries the root filesystem, the UKI and the device tree file (written into
  the device tree partition of the target slot; overlays kept in that partition
  are copied over from the running slot and stay). It can carry an image for any of the
  firmware partitions that exist once per slot (`tz`, `aop`, `core_nhlos`, ...)
  and for XBL and xbl_config; what it does not carry stays as copied from the
  running slot. The package names the distribution and region it is for.
- `ab-update.sh` is the post-install script that goes into every package. It
  reads back what was written, writes XBL and xbl_config into the other boot
  LU, and arms the trial.

## Not done yet

- No verification certificate is installed. `tachyon-ab-install` expects
  `/etc/tachyon-ab/swupdate-cert.pem`; release signing has to provide it.
- abctl is compiled in the chroot, which pulls `g++` into the image. It should
  become a package.
- The health check only looks at the remote processors (modem, ADSP, CDSP)
  and the mounts.
- Nothing here builds the update package. The image composer builds the UKI
  (from the stub that `add-uki-boot` installs); the `.swu` is still made by hand
  with `mk-swu.py`.
