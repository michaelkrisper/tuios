# Setup

How to reproduce the kiosk on a MacBook Pro 11,1 (13", late 2013: i5-4258U,
8 GB, Iris 5100, BCM4360 WLAN). The goal is a barebone Arch: start with almost
nothing and add only what turns out to be missing. Files under `system/` and
`home/` are copies of the live files at `/` and `~`; nothing installs them
automatically.

Placeholders in angle brackets (`<SSID>`, `<IP>`, `<Router-IP>`, the PSK) stand
for local values that do not belong in a public repo.

## 1. Disk and base system

One btrfs partition holds everything. Arch lives in its own subvolumes, so it
can be installed next to another system on the same partition and booted
without touching it:

```sh
mount -o subvolid=5 /dev/sda3 /mnt/top
btrfs subvolume create /mnt/top/arch
btrfs subvolume create /mnt/top/arch-home
btrfs property set /mnt/top/arch compression none       # no compression, no snapshots
btrfs property set /mnt/top/arch-home compression none
```

The property is needed because a compress mount option of another system on
the same filesystem would otherwise apply to these subvolumes too. Fedora ran
next to Arch this way until 2026-12; since then the disk holds only the EFI
partition (`sda1`) and the btrfs partition (`sda3`, label `arch`) with the
two Arch subvolumes. Fedora's 2 GiB `/boot` partition between them was
deleted and is left unpartitioned.

The base can be installed from any running Linux with the official bootstrap
tarball (verify `archlinux-bootstrap-x86_64.tar.zst.sig` with the release key
first), then `arch-chroot` into it and `pacstrap` into the mounted subvolume.
The first install was:

```sh
pacstrap -K /mnt base linux linux-headers intel-ucode broadcom-wl-dkms \
    wpa_supplicant sudo terminus-font git sway foot ttf-cascadia-mono-nerd ttf-dejavu
```

Arch has no prebuilt `broadcom-wl` any more, so the `wl` driver comes as DKMS,
which pulls in the kernel headers and gcc. `iwd` does not work with `wl`.
`packages.txt` has the full current list (`pacman -Qqe`); `google-chrome`,
`antigravity`, `antigravity-cli` and the `ai.storyteller.*` packages are not in
the repos (sections 6, 7 and 8).

Then, inside the new system: `system/etc/fstab`, `hostname`, `locale.conf`
(plus `locale-gen`), `vconsole.conf` (Terminus 32 for the Retina console,
`mac-de-latin1`), timezone, user `michi` in `wheel`, a sudoers drop-in and
`passwd -l root`.

8 GB of RAM is not always enough: without swap the OOM killer ended Java and
Chrome processes. The last `fstab` line expects an 8 GB swapfile in its own
subvolume:

```sh
btrfs subvolume create /swap
chmod 700 /swap
btrfs filesystem mkswapfile --size 8g --uuid clear /swap/swapfile
swapon -a
```

zswap is on by default in the Arch kernel and compresses pages in RAM before
they reach the SSD, so there is no zram and no extra package.

## 2. Boot without a boot loader and without an initrd

mkinitcpio builds a unified kernel image directly onto the EFI partition, and
the firmware starts it. AHCI, SCSI disk and btrfs are built into the Arch
kernel, so there is no init in the image: the kernel mounts the root itself.

- `system/etc/mkinitcpio.d/linux.preset`: only the `default` preset, written
  as `/efi/EFI/arch/linux.efi`.
- `system/etc/mkinitcpio.conf`: only the microcode and the ACPI table below.
- `system/etc/kernel/cmdline`: `root=PARTUUID=` (without an initrd nobody can
  resolve a filesystem UUID), `init=` for `early-init`, power options, `video=...:d`
  for HDMI and both DisplayPorts (always reported as disconnected, so no
  external screen), and `lsm=` without `bpf`, for which systemd would load a BPF
  program at boot (75 ms).

The image is built at the end of this section, when all its parts are in place.

### Apple's fixed waits

| seconds | before | now |
|---|---|---|
| firmware, power-on | 8.7 | 8.4-8.5 |
| firmware, restart | 6.6 | 4.9 |
| kernel and initrd | 7.1 | 0.8 |
| systemd | 3.6 | 2.1 |
| kernel start to the first shell | not measured | 2.6 |
| awake for one suspend and resume | 18.8 | 1.5-1.8 |
| WLAN back after the resume | 3.3 | 0.2-0.5 (about 2 if the first join fails) |

Most of it was not work but `Sleep()` in Apple's ACPI tables:

- Thunderbolt: 2 s at boot, 2 s at resume, 9 s before suspend and power-off, plus
  2 s of link retraining by the kernel. `src/mbp11/tbt-ssdt.sh` builds a
  replacement for that one table from the machine's own (needs `iasl` from
  `acpica`; Apple's code stays out of this repo). Thunderbolt devices do not work
  with it.
- Kernel module `src/mbp11/mbp11.c`: switches off the camera and the SD card reader
  with Apple's own ACPI methods, puts the audio codec (headphone jack, speakers,
  microphone) and both audio controllers to D3, takes CPUs 1-3 offline before
  suspend (starting the second core inside the resume path took up to 5 s)
  and has the SMC switch off the WLAN card during standby. The firmware waits 4 s
  for a card reader that hangs, so the module gives it power again 0.3 s before a
  restart; after a power-on the wait stays. It also sets the panel's
  "max bpc" to 8: the kernel starts with 12, wlroots sets 8, and that change alone
  cost a full modeset, 1.3 s of black screen.
- `src/mbp11/noftrace.c`: loading i915 took 0.7 s, nearly all of it for registering
  its 6263 functions with ftrace. The DKMS package builds a copy of the stock
  module without that list: 0.08 s.

```sh
pacman -S --asdeps acpica
src/mbp11/tbt-ssdt.sh
install -Dm644 -t /usr/src/mbp11-1.0 src/mbp11/{Makefile,dkms.conf,*.c}
install -Dm644 -t /usr/share/dkms/modules_to_force_install system/usr/share/dkms/modules_to_force_install/mbp11
kernel=$(pacman -Qlq linux | sed -n 's|.*/modules/\(.*\)/vmlinuz|\1|p')    # in a chroot, uname -r is another one
dkms install mbp11/1.0 -k "$kernel"
```

The file in `modules_to_force_install` lets DKMS replace the kernel's i915, which
has no version of its own. For the stock i915 with `mbp11`, delete that file, then
`dkms remove mbp11/1.0 --all` and install again. To drop both, also delete
`/usr/src/mbp11-1.0`, or the next kernel update installs them again. After a change of
the sources: `dkms remove` first, then copy and install.

### early-init and masks

`src/early-init.c` runs as `init=` and hands over to systemd at once. In the
background it loads i915 and reads the files on the way to the first prompt
(`system/usr/local/lib/mbp11/readahead`), with one request at a time per reader:
a full SSD queue delayed every small read from 0.2 to 6-10 ms. It also mounts `/home` and
`/tmp`; device and subvolume are compiled in.

```sh
make early-init
sudo install -Dm755 early-init /usr/local/lib/mbp11/early-init
sudo install -m644 system/usr/local/lib/mbp11/readahead /usr/local/lib/mbp11/
```

Masked, because each does nothing here or repeats what a pacman hook has done:

```sh
systemctl mask ldconfig systemd-{hwdb-update,journal-catalog-update,network-generator,sysusers} \
    systemd-{tmpfiles-setup-dev-early,udev-load-credentials,update-done} \
    systemd-userdbd.{socket,service} systemd-userdb-load-credentials
cd /etc/systemd
mkdir -p system-generators user-generators system-environment-generators
ln -s /dev/null system-generators/podman-system-generator
ln -s /dev/null system-generators/systemd-imds-generator
ln -s /dev/null system-generators/systemd-tpm2-generator
ln -s /dev/null user-generators/podman-user-generator
ln -s /dev/null system-environment-generators/10-arch    # see system.conf.d/path.conf
systemctl disable bluetooth systemd-timesyncd
systemctl enable bluetooth.timer systemd-timesyncd.timer    # 8 s after boot
```

Without the podman generators, Quadlet files are ignored.

### The image

Now the ACPI table and `early-init` exist; without `early-init` the kernel panics.

```sh
mkdir -p /efi && mount /dev/sda1 /efi    # only in the chroot, later systemd mounts it on access
mkdir -p /efi/EFI/arch /efi/EFI/BOOT
mkinitcpio -P
sed 's/ init=[^ ]*//' /etc/kernel/cmdline >/run/cmdline
objcopy --update-section .cmdline=/run/cmdline /efi/EFI/arch/linux.efi /efi/EFI/BOOT/BOOTX64.EFI
efibootmgr -c -d /dev/sda -p 1 -L Arch -l '\EFI\arch\linux.efi'
```

Holding Alt at power-on brings up the Mac boot picker if something goes wrong.
"EFI Boot" there is the fallback `\EFI\BOOT\BOOTX64.EFI`, which the firmware also
starts after an NVRAM reset: the same image without `init=`, in case `early-init` is
what broke. After a kernel update it stays the old one until the new kernel has carried
the session for ten minutes (`linux-modules-cleanup.timer`). After a change of the
command line, repeat `sed` and `objcopy` once the new image has booted.

An NVRAM reset also deletes the boot entry. Create it again with the `efibootmgr` line,
or the machine keeps starting the fallback (`/proc/cmdline` without `init=`), which no
update reaches any more.

On the running system, `efibootmgr` needs
`mount -t efivarfs efivarfs /sys/firmware/efi/efivars` first: `early-init` covers that
directory, because reading the variables takes 0.4 s at boot and 0.9 s at every resume.

## 3. Network

`wpa_supplicant@wlp3s0` associates, `systemd-networkd` configures, and
`systemd-resolved` resolves (`/etc/resolv.conf` -> `stub-resolv.conf`):

- `system/etc/wpa_supplicant/wpa_supplicant-wlp3s0.conf`: `update_config=1`,
  control socket for `wheel`, so new networks can be added with `wpa_cli`.
  The home network is limited to 2.4 GHz (`freq_list`/`scan_freq`): its 5 GHz
  band is too weak at the desk, and after every resume the attempt ran into a
  10 s authentication timeout before falling back (reconnect 17.5 s -> 3.3 s).
- `system/etc/systemd/network/20-wlan-home.network`: static address for the
  home SSID (reserved at the router), `IgnoreCarrierLoss=yes`, so the address
  survives suspend and no DHCP round trip follows the resume.
- `system/etc/systemd/network/25-wlan.network`: DHCP for every other SSID.
- `system/etc/dkms/broadcom-wl.conf` and `broadcom-wl/`: DKMS patches `wl` before
  every build. The stock driver scans both bands (3-4 s) whatever is asked for; the
  first scan now only looks at the channel where the access point was, or at
  `first_channel` from `system/etc/modprobe.d/mbp11.conf` after booting. If it is
  elsewhere (another place, a hotspot), `wpa_supplicant` waits 5 s before the full
  scan. A failed join is reported at once instead of after a 10 s timeout. If the patch
  no longer fits, the module is built without it. After copying the files, reinstall
  `broadcom-wl-dkms`: that rebuilds `wl`.

```sh
systemctl enable systemd-networkd systemd-resolved wpa_supplicant@wlp3s0
```

Never `modprobe -r wl` to test something: `wpa_supplicant` keeps running with a
stale nl80211 handle and every scan fails until reboot (or
`systemctl restart wpa_supplicant@wlp3s0`).

## 4. Session

- `system/etc/systemd/system/kiosk.service`: starts sway on tty1 without getty, login
  or shell in between, as soon as logind and the graphics driver are there; the
  other services come up meanwhile. It needs `system/etc/pam.d/kiosk`,
  `system/etc/udev/rules.d/84-screen.rules` and the `early.conf` drop-ins next to it.
  Output: `journalctl -t sway`. With `~/.no-sway` it stays off (then Ctrl+Alt+F2);
  if sway keeps failing, a normal login appears on tty1.

  ```sh
  systemctl disable getty@tty1
  systemctl enable kiosk
  ```

- `home/config/sway/config`: `foot --server`, first window is a shell,
  every window a tab, `Mod+c` opens Claude Code. Closing the last window opens a new
  shell (`swaybar-status`). Brightness keys go through `brightnessctl` (works
  without root via logind): F1/F2 display, F5/F6 keyboard. `hid_apple`
  defaults to `fnmode=3`, so they work without Fn.
- `home/config/foot/foot.ini`, `home/bashrc` (ble.sh + plain prompt), `home/blerc`.
  `EDITOR` is [cano](https://github.com/michaelkrisper/cano): put its static release
  binary into `~/.local/bin`.

The bar:

```sh
make && make install
```

and in the sway config
`status_command ~/.local/bin/swaybar-status --loop 5 --cols 160` with the bar
font `CaskaydiaMono NFP 10`. 160 columns is the 1280 px logical width of the
panel at scale 2.

The Claude limit at the left of the status comes from `claude-usage`
(`src/claude-usage.c`, built and installed by the same `make install`, links
OpenSSL) and its user units in `home/config/systemd/user/`:

```sh
systemctl --user enable --now claude-usage.timer
```

Copying `~/.local/state/claude-usage/history.tsv` from an older machine keeps
the projection's history of past weeks.

## 5. Power

Measured on battery, display at 14 %, keyboard light at 10 %, Claude Code idle
at its prompt, average of `power_now` over 60 s:

| state | draw |
|---|---|
| barebone, untuned | 5.8 W |
| + WLAN power save | 5.2 W |

Standby with the lid closed: about 0.35 W, 5 % of the battery in 9.7 h (one night,
no wake-up in between).

What was measured and left out:

- Runtime PM `auto` for all PCI devices and SATA: 5.85 / 5.80 / 5.79 W
  (off/on/off), no effect.
- The package never reaches C7-C10, with or without the above; the panel has
  no PSR. Brightness is the remaining lever.
- `mbpfan`: the SMC firmware runs the fan at ~1300 rpm at idle and ramps it
  under load by itself.

Kept: `system/etc/udev/rules.d/81-wlan-powersave.rules` (power save survives
suspend, tested), `system/etc/modprobe.d/no-audio.conf` (no audio at all),
`82-card-reader-off.rules` (the reader's USB port off, or its re-enumeration delays
the resume by 2.3 s) and `83-wakeup.rules` (only lid, keyboard and power button end
the standby). The card reader and, in standby, the WLAN card have no power at
all (section 2).

Measuring pitfall: while Claude Code runs a tool its spinner redraws ~13 times
a second and the draw rises to ~9.4 W (package C6 29 % instead of 91 %). Measure
idle draw only from a background job that starts after the turn has ended.

## 6. Development

- Node and npm from the repos. Do not run `npm update -g`: it replaces
  pacman's npm files.
- Rust via `rustup`; `home/cargo/config.toml` trades a little speed for much
  faster local builds: debug info reduced, release without LTO and with 16
  codegen units and incremental builds (a rebuild after a change 0.4 s instead
  of 19 s on ttycast; sudoku solvers 0-2 % slower, binaries ~23 % larger).
  `cargo build --profile release-full` restores full optimisation for
  benchmarks.
- Python: the repos lag behind, so the newest CPython comes from `uv` into
  `/opt/python` with links in `/usr/local/bin` (ahead of `/usr/bin` in PATH;
  pacman's python stays untouched):

  ```sh
  UV_PYTHON_INSTALL_DIR=/opt/python UV_PYTHON_BIN_DIR=/usr/local/bin \
      uv python install 3.15 --default --preview
  ```

- Java: `jdk-openjdk` (newest release).
- C toolchain extras (`clang` with clangd, `lld`, `meson`, `ninja`, `nasm`,
  `valgrind`, `perf`, `musl`), `biome`, `typescript`, `platformio-core`,
  `google-cloud-cli` and `glab` come from the repos. `semgrep` is a
  `pipx install`. Antigravity is two AUR PKGBUILDs (`antigravity`,
  `antigravity-cli` for `agy`) that only repackage Google's tarballs:
  clone them into `~/.cache/arch-setup/aur/` and `makepkg -si` once;
  `auto-update.sh` keeps them current.
- Android SDK in `/opt/android-sdk`, owned by the user so `sdkmanager` and AGP
  can install into it without root; `system/etc/profile.d/android.sh` sets
  `ANDROID_HOME`. Older projects point `sdk.dir` at `~/Android/Sdk`, which is a
  symlink to it. Start from the command-line tools zip (checksum from
  `repository2-3.xml`), then `sdkmanager --licenses` and install
  `platform-tools`, the newest `platforms;android-*`, `build-tools` and `ndk`;
  Gradle fetches anything else a project needs. Rust on Android additionally
  needs `rustup target add aarch64-linux-android` and `cargo install cargo-ndk`.
- Reverse engineering: `ghidra`, `jadx`, `radare2`, `rizin` with `rz-cutter`
  and `rz-ghidra`, `binwalk`, `wireshark-cli` and the unpackers come from the
  repos (join group `wireshark` to capture without root). The rest is
  installed once by hand and then kept current by `re-tools-update` (section 9):
  - `npm i -g --prefix ~/.local --allow-scripts=frida rea-agents` (CLI `rea`,
    finds Ghidra in `/opt/ghidra` itself; without the flag npm blocks frida's
    install script; `rea doctor` names the `jadx-headless-mcp` jar and its
    checksum for `REA_JADX_MCP_JAR` in `home/bashrc`).
  - `pipx install unblob jefferson ubi_reader`.
  - `sasquatch` and `sasquatch-v4be` built from onekey-sec/sasquatch (`make` in
    `squashfs-tools`, the second one with `CFLAGS=-DFIX_BE`) into `~/.local/bin`.
  - `dotnet tool install -g ilspycmd` (needs `dotnet-sdk`), linked into
    `~/.local/bin`.
  - `apktool` and `uber-apk-signer`: the release jar as
    `~/.local/opt/<name>/<name>.jar` with its tag in `VERSION` next to it, and
    a two-line `java -jar` wrapper each in `~/.local/bin`. `sasquatch` keeps its
    tag in `~/.cache/build/sasquatch/VERSION`.

## 7. Browser

Google Chrome rather than Chromium, so the profile and Google sync carry over.
It comes from the AUR PKGBUILD, which only repackages Google's own .deb:

```sh
git clone https://aur.archlinux.org/google-chrome.git && cd google-chrome
makepkg -si
```

Chrome decodes H.264 on the GPU without any flags, but this GPU knows neither VP9
nor AV1, which YouTube prefers. The file in
`system/usr/share/google-chrome/extensions/` makes Chrome install enhanced-h264ify,
which asks YouTube for H.264 (at most 1080p).

## 8. Craft apps

WordCraft, GridCraft, DeckCraft, PhotoCraft, VectorCraft and PdfCraft publish
Arch packages in their GitHub releases (`storytold/<app>`). `craft-update`
installs newer ones after checking the signature of `SHA256SUMS.txt` against
the fixed ArtCraft key and the checksum of the package. Without XWayland
installed they all run as native Wayland clients.

`home/config/mimeapps.list` makes them the default for their file types (PDF
-> PdfCraft, raster images -> PhotoCraft, SVG -> VectorCraft) and Chrome the
default for web links.

## 9. Updates

Arch has no official counterpart to Debian's `unattended-upgrades` and
recommends updating by hand. This machine updates itself anyway:
`auto-update.timer` (daily 12:00, catches up after sleep) runs
`/usr/local/sbin/auto-update.sh`: `pacman -Syu`, every AUR clone in
`~/.cache/arch-setup/aur/` (google-chrome, antigravity, antigravity-cli),
`craft-update`, `uv python upgrade`, `rustup update`, `sdkmanager --update` and
`re-tools-update` (rea, `pipx upgrade-all`, ilspycmd, the apktool and
uber-apk-signer jars, a sasquatch rebuild on a new tag).
`pacman -Syu` is tried up to three times; if it still fails, the unit ends as
failed (`systemctl --failed`). Reboots stay manual; after a kernel update the
script creates `/run/reboot-needed`. Log: `journalctl -u auto-update`.

A kernel upgrade normally deletes the running kernel's modules, so nothing new
(USB storage, a Bluetooth driver) can be loaded until the reboot.
Two hooks in `system/etc/pacman.d/hooks/` save them before the upgrade and put
them back afterwards; `linux-modules-cleanup.service` deletes them ten minutes after
the next boot. The copy belongs to no package, which is how `auto-update.sh` recognises a
pending reboot. It also means that reinstalling exactly the running version
before the reboot needs `pacman --overwrite '/usr/lib/modules/*'`.
If the power fails in between, `early-init` puts the copy back at the next boot. Then
delete `/var/lib/pacman/db.lck` and repeat the update with the same `--overwrite`.
The package `kernel-modules-hook` does the same with rsync: 6-10 s per copy (485 MB
in 26,000 files) instead of 1 s with `cp --reflink`, and another 6 s of CPU at boot.

```sh
systemctl enable --now auto-update.timer
systemctl enable linux-modules-cleanup.timer
```
