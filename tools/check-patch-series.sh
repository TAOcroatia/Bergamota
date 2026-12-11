#!/usr/bin/env bash
# Check that the whole xnu patch series applies, without spending a CI run.
#
#   tools/check-patch-series.sh [XNU_CLONE] [PATCHDIR]
#
# XNU_CLONE is a checkout of apple-oss-distributions/xnu at the tag the workflow asks dxb for
# (26.5 = xnu-12377.121.6); PATCHDIR defaults to xnu/patches-12377. With no clone, the tag is
# cloned shallow into /tmp/opencode/xnu-<tag> (117 MB) and reused afterwards.
#
# The clone is copied before patching, so it stays pristine. Our patches are applied in the same
# order dxb's patches() loop does (sorted by file name, after dxb's own patches/26.0/*.patch).
# dxb's own patches and its sed edits are skipped: none of them touch bsd/dev/sweet_a630.c or
# iokit/Kernel/arm/SweetAdreno*; a failure caused by one of those shows up as a failure of the
# sweet patch that follows it.
set -uo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
PATCHDIR=${2:-$REPO/xnu/patches-12377}
TAG=xnu-12377.121.6
CLONE=${1:-/tmp/opencode/xnu-${TAG#xnu-}}
WORK=/tmp/opencode/patch-check

if [ ! -d "$CLONE/bsd" ]; then
	echo "cloning $TAG into $CLONE" >&2
	git clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/xnu.git "$CLONE" ||
		exit 1
fi

rm -rf "$WORK"
mkdir -p "$WORK"
cp -a "$CLONE/." "$WORK/"
# the clone's .git makes git apply fast and lets a failure leave clean state for inspection
cd "$WORK" || exit 1

for f in "$REPO"/dxb/patches/26.0/*.patch; do
	git apply -p1 "$f" 2>/dev/null || echo "dxb patch did not apply (expected for link_kdk/remove_applefeatures): $(basename "$f")"
done

# dxb runs the series' .sh scripts (0026-stage-hfs.sh stages bsd/sweet_hfs, 0031/0041/0155 need it)
for f in $(ls "$PATCHDIR"/*.sh 2>/dev/null | sort); do
	if MACHINE_CONFIG=SWEET MACOS_VERSION=26.5 KDKROOT=/nonexistent bash "$f" >/dev/null 2>&1; then
		echo "ran $(basename "$f")"
	else
		echo "script failed: $(basename "$f")"
	fi
done

fail=0
count=0
for f in $(ls "$PATCHDIR"/*.patch | sort); do
	count=$((count + 1))
	if ! out=$(git apply -p1 "$f" 2>&1); then
		fail=$((fail + 1))
		echo "FAIL $(basename "$f")"
		echo "$out" | sed 's/^/    /'
	fi
done

echo "$count patches in $PATCHDIR, $fail failed"
[ "$fail" -eq 0 ] || exit 1
