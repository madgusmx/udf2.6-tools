#!/bin/bash
# build-win-installer.sh - the Windows installer (64-bit), on Linux with NSIS
# (Debian: nsis):
#
#   WINFSP_MSI=winfsp-2.2.26323.msi scripts/build-win-installer.sh
#                                   ->  build/udf26-VERSION-x64.exe
#
# It builds the programs (scripts/build-win.sh x64) and carries the official
# WinFsp MSI, unmodified: https://github.com/winfsp/winfsp/releases
set -euo pipefail
cd "$(dirname "$0")/.."
WINFSP_VERSION=2.2.26323
WINFSP_SHA256=36ce01f9eedbbe6842b7fb4bedc79d7d4f71983e8aceb6877b46a07b331c7e19
MSI=$(realpath "${WINFSP_MSI:-investigacion/windows/dl/winfsp-$WINFSP_VERSION.msi}")
echo "$WINFSP_SHA256  $MSI" | sha256sum -c --quiet || { echo "not the WinFsp $WINFSP_VERSION MSI expected"; exit 1; }
VERSION=$(sed -n 's/^VERSION := //p' Makefile)
scripts/build-win.sh x64 | tail -1 | tee /dev/stderr | grep -q "no warnings"
[ -e build/win-x64/udf26fs.exe ]
OUT=$PWD/build/udf26-$VERSION-x64.exe
rm -f "$OUT"
# the license with Windows line ends, for Notepad
sed 's/\r*$/\r/' LICENSE > build/win-x64/LICENSE.txt
makensis -V2 -WX -DVERSION="$VERSION" -DVERSION4="$VERSION.0" -DBIN="$PWD/build/win-x64" \
    -DLICENSE="$PWD/build/win-x64/LICENSE.txt" -DWINFSP="$MSI" -DWINFSP_VERSION="$WINFSP_VERSION.0" \
    -DOUTFILE="$OUT" windows/installer.nsi
ls -l "$OUT"; sha256sum "$OUT"
