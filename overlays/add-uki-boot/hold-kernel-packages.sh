#!/bin/sh
# Keep apt away from the kernel packages.
#
# The kernel that boots is the one inside the UKI on the ESP, built from this
# rootfs when the image is composed. A kernel package that apt upgrades later
# is never booted, and an upgraded modules package replaces /lib/modules under
# the kernel that is. Kernel updates come with the A/B update packages, which
# bring a new rootfs and its UKI together.
set -e

pkgs=$(dpkg-query -W -f '${db:Status-Abbrev} ${Package}\n' \
         'linux-image-*' 'linux-modules-*' 'linux-headers-*' 'linux-particle*' 2>/dev/null |
       awk '$1 ~ /^.i/ { print $2 }')
[ -n "$pkgs" ] || { echo "hold-kernel-packages: no kernel package is installed" >&2; exit 1; }

# shellcheck disable=SC2086
apt-mark hold $pkgs
