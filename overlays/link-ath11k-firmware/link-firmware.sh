#!/bin/bash
set -euo pipefail

DST=/lib/firmware/updates/ath11k/QCA6698AQ/hw2.1
mkdir -p "$DST"

ln -sf /vendor/wlan/amss20.bin "$DST/amss.bin"
ln -sf /vendor/wlan/amss20.bin "$DST/amss20.bin"
ln -sf /vendor/wlan/m3.bin     "$DST/m3.bin"
ln -sf /vendor/wlan/regdb.bin  "$DST/regdb.bin"
ln -sf /vendor/wlan/bdwlang.elf "$DST/board.bin"

# Defer ath11k_pci probe until /vendor is mounted so firmware symlinks resolve
mkdir -p /etc/modprobe.d /etc/systemd/system/multi-user.target.wants
cat <<'EOF' > /etc/modprobe.d/ath11k-wait-vendor.conf
blacklist ath11k_pci
EOF

cat <<'EOF' > /etc/systemd/system/ath11k-load.service
[Unit]
Description=Load ath11k_pci after /vendor firmware mount
After=vendor.mount local-fs.target
RequiresMountsFor=/vendor/wlan

[Service]
Type=oneshot
ExecStart=/sbin/modprobe ath11k_pci
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

ln -sf /etc/systemd/system/ath11k-load.service /etc/systemd/system/multi-user.target.wants/ath11k-load.service
