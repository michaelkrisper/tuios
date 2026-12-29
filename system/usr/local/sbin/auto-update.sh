#!/bin/bash
# Daily updates (auto-update.timer). Log: journalctl -u auto-update
# Reboots stay manual; a kernel update leaves /run/reboot-needed.
set -u -o pipefail
U=michi
as_user() { runuser -u "$U" -- env HOME=/home/$U "$@"; }
# runuser opens a PAM session, so a child's own output would land in the user
# session's journal instead of this unit's; piping it through keeps it here.
log_user() { as_user "$@" 2>&1 | cat; }
step() { echo "== $*"; }

step pacman
# Single downloads fail now and then on Wi-Fi; finished ones stay cached.
status=1
for try in 1 2 3; do
    # A power-off in the middle would leave the running kernel without modules.
    systemd-inhibit --what=shutdown --who=auto-update --why="Pakete werden aktualisiert" \
        pacman -Syu --noconfirm && { status=0; break; }
    [ "$try" = 3 ] || sleep 60
done
rm -rf /var/cache/pacman/pkg/download-*    # leftovers of aborted downloads
pacman -Sc --noconfirm >/dev/null          # keep only packages that are installed

step AUR
# Every clone in this directory is one AUR package (google-chrome, antigravity, ...).
for A in "/home/$U/.cache/arch-setup/aur"/*/; do
    A=${A%/}; p=$(basename "$A")
    as_user git -C "$A" pull -q --ff-only
    new=$(as_user bash -c "cd '$A' && source PKGBUILD && echo \${epoch:+\$epoch:}\$pkgver-\$pkgrel")
    cur=$(pacman -Q "$p" 2>/dev/null | awk '{print $2}')
    if [ "$new" != "$cur" ]; then
        rm -f "$A"/*.pkg.tar.zst
        log_user bash -c "cd '$A' && makepkg -f --noconfirm -c" && pacman -U --noconfirm "$A/$p-$new-"*.pkg.tar.zst
        rm -f "$A"/*.pkg.tar.zst "$A"/*.deb "$A"/*.tar.gz
    else echo "$p aktuell ($cur)"; fi
done

step "Craft-Apps"
log_user /usr/local/bin/craft-update

step "Python (uv, /opt/python)"
UV_PYTHON_INSTALL_DIR=/opt/python UV_PYTHON_BIN_DIR=/usr/local/bin uv python upgrade --preview 2>&1 | tail -3

step rustup
as_user rustup update 2>&1 | tail -3

step "Android-SDK"
as_user /opt/android-sdk/cmdline-tools/latest/bin/sdkmanager --update 2>&1 | grep -vE 'deprecated|Android CLI|d.android.com|android sdk|^\s*$' | tail -3

step "Reverse-Engineering-Tools"
log_user /usr/local/bin/re-tools-update


# The pacman hooks keep the running kernel's modules after an upgrade, but
# no package owns them any more: that marks a pending reboot.
if ! pacman -Qqo "/usr/lib/modules/$(uname -r)" >/dev/null 2>&1; then
    echo "Kernel aktualisiert -> Neustart noetig"; touch /run/reboot-needed
fi

# pacman failed -> mark the unit as failed (systemctl --failed).
exit "$status"
