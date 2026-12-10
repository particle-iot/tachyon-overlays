#!/bin/bash
# Build abctl from the sources copied to /usr/src/tachyon-abctl and install it
# as /usr/sbin/abctl. The sources are removed afterwards.
#
# Interim: abctl is meant to become a package built outside the image.
set -euo pipefail

SRC=/usr/src/tachyon-abctl

g++ -O2 -Wall -I"$SRC/inc" -o /usr/sbin/abctl \
    "$SRC/src/abctl.cpp" "$SRC/src/libabctl.cpp" "$SRC/src/tachyonabctl.cpp"
chmod 755 /usr/sbin/abctl
rm -rf "$SRC"
