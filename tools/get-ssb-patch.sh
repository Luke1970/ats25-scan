#!/bin/sh
# Fetch the Si473x SSB patch into src/ssb_patch.h (not part of this project).
#
# The patch was published by Vadim Afonkin and converted to a C header by
# Ricardo Caratti (PU2CLR) in his SI4735 Arduino library.  It is not covered
# by this project's licence and is not redistributed here; PU2CLR asks that it
# is not used for commercial purposes.  Without it, ats25-scan builds without
# LSB/USB.
set -e
cd "$(dirname "$0")/.."
url=https://raw.githubusercontent.com/pu2clr/SI4735/master/src/patch_init.h
sha=74a037415ceba9feeeeea507c6ec7d5e51bc3dcd425e6cc8962934054bf50172
curl -fsSL -o src/ssb_patch.h.tmp "$url"
if [ "$(sha256sum src/ssb_patch.h.tmp | cut -d' ' -f1)" != "$sha" ]; then
	echo "warning: patch_init.h differs from the tested version (sha256 $sha)" >&2
fi
mv src/ssb_patch.h.tmp src/ssb_patch.h
echo "src/ssb_patch.h: $(grep -c 0x src/ssb_patch.h) lines of patch data"
