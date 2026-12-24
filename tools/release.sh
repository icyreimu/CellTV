#!/bin/sh
# Collects the files of a release in build/release. Called by "make release".
# usage: tools/release.sh BUILD_DIR
set -e
cd "$(dirname "$0")/.."
B=$1 O=build/release
V=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' src/celltv.h)
[ -n "$V" ] || { echo "no version in src/celltv.h"; exit 1; }
# the first line under the version's heading in the change log is what CellTV shows
NOTES=$(awk -v h="## $V" 'index($0, h) == 1 { on = 1; next } on && NF { print; exit }' CHANGELOG.md | cut -c1-180)
[ -n "$NOTES" ] || { echo "CHANGELOG.md has nothing about $V"; exit 1; }
mkdir -p "$O"
cp "$B/celltv.gnpdrm.pkg" "$O/CellTV.pkg"
cp "$B/pkg/USRDIR/EBOOT.BIN" "$O/EBOOT.BIN"
{
    echo "version=$V"
    echo "size=$(wc -c < "$O/EBOOT.BIN" | tr -d ' ')"
    echo "sha256=$(sha256sum "$O/EBOOT.BIN" | cut -d' ' -f1)"
    echo "notes=$NOTES"
} > "$O/update.txt"
# the whole section, for the release page
awk -v h="## $V" 'index($0, h) == 1 { on = 1; next } on && /^## / { exit } on' CHANGELOG.md > build/release-notes.md
cat "$O/update.txt"
