#!/bin/sh
# Applies fast-scan.patch to the wl sources. If it no longer fits, the module is
# built unpatched: slow scans are better than no WLAN.
cd "/var/lib/dkms/broadcom-wl/6.30.223.271/build" || exit 0
p=/etc/dkms/broadcom-wl/fast-scan.patch
if patch -p1 --dry-run <"$p" >/dev/null; then
    patch -p1 <"$p"
else
    echo "fast-scan.patch passt nicht, baue ohne"
fi
exit 0
