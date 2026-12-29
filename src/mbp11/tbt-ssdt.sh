#!/bin/sh
# Builds an override for Apple's Thunderbolt ACPI table ("PcieTbt") without its
# waits: 2 s at boot (RMC1), 2 s at resume (DTLK) and 9 s before suspend and
# power-off (UTLK tries five times to power up a controller that stays off).
# RMC1 also limits the dead port to 2.5 GT/s, otherwise the kernel spends 2 s
# retraining it. Thunderbolt devices do not work with this table.
# Needs iasl (acpica). The kernel only takes a table with a higher OEM revision.
set -eu
command -v iasl >/dev/null || { echo "iasl fehlt: pacman -S --asdeps acpica" >&2; exit 1; }
out=${1:-/etc/initcpio/acpi_override/tbt.aml}
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
for t in /sys/firmware/acpi/tables/DSDT /sys/firmware/acpi/tables/SSDT*; do
    if grep -q PcieTbt "$t"; then cp "$t" "$dir/tbt.dat"; else cp "$t" "$dir/$(basename "$t").ext"; fi
done
cd "$dir"
iasl -e ./*.ext -d tbt.dat >/dev/null 2>&1
grep -q '"PcieTbt", 0x00001000)' tbt.dsl || { echo "Tabelle ist schon ersetzt oder unbekannt" >&2; exit 1; }
awk '
    /^        Method \((RMC1|DTLK|UTLK),/ { m = substr($2, 2, 4) }
    m == "UTLK" && /^        \{/ { print; skip = 1; next }
    m == "UTLK" && /^        \}/ { skip = 0 }
    skip { next }
    m ~ /RMC1|DTLK/ && /Sleep \(0x07D0\)/ {
        if (m == "RMC1") print "            \\_SB.PCI0.RP05.TSPD = 0x01"
        sub(/0x07D0/, "0x0A"); n++
    }
    /^        \}/ { m = "" }
    { sub(/"PcieTbt", 0x00001000\)/, "\"PcieTbt\", 0x00001001)"); print }
    END { exit n != 2 }
' tbt.dsl >new.dsl
iasl -oa -p new new.dsl >/dev/null 2>&1
install -Dm644 new.aml "$out"
echo "$out"
