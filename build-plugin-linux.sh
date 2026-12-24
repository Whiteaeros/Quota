#!/bin/bash
# Builds stats.dll alone, for Windows x64, on Linux with zig. It needs nothing but this
# directory. The result is byte for byte what ../build-linux.sh, which calls this, puts in place.
#   ZIG=/path/to/zig ./build-plugin-linux.sh [OUTPUT_DIRECTORY]      (default: build-out/plugins)
# Without a zig in the nix store:  nix shell nixpkgs#zig -c ./build-plugin-linux.sh
# The released stats.dll was built with zig 0.16.0. Another version makes another file.
set -euo pipefail
OUT=$(realpath -m "${1:-$(dirname "$(readlink -f "$0")")/build-out/plugins}")
cd "$(dirname "$(readlink -f "$0")")"
ZIG=${ZIG:-$(command -v zig || ls -d /nix/store/*-zig-0.16.0/bin/zig 2>/dev/null | head -1 || true)}
[ -n "$ZIG" ] || { echo "no zig found: set ZIG=/path/to/zig" >&2; exit 1; }
# stats_dashboard.cpp includes the native texture bindings; never ship the header separately.
for input in dashboard_native.h stats.rml.json stats.ini stats_strings.ini lang/{en,ru}.ini; do
    [[ -s "$input" ]] || { echo "missing or empty: $input" >&2; exit 1; }
done
OBJ=$(mktemp -d); trap 'rm -rf "$OBJ"' EXIT
# -Xclang -fasync-exceptions is REQUIRED. Without it clang drops every __try/__except
# around plain memory reads, and the plugin's fail-closed fault handling disappears.
FLAGS="-target x86_64-windows-gnu -O2 -std=c++17 -fms-extensions -Xclang -fasync-exceptions
       -fno-sanitize=all -fno-strict-aliasing -Wno-everything"
SRC="stats stats_render stats_localization electricity_probe electricity_calibration
 history_persistence history_binning storage_history storage_span_ring storage_render
 station_history station_render vehicle_registry_probe mine_probe heat_probe
 heat_transaction_probe heat_history mine_history mine_render station_served_flow
 tsm_util water_history water_probe building_lane panel_families
 do_job_tickets stats_dashboard"
OBJS=()
for s in $SRC; do "$ZIG" c++ $FLAGS -c "$s.cpp" -o "$OBJ/$s.o"; OBJS+=("$OBJ/$s.o"); done
"$ZIG" c++ -target x86_64-windows-gnu -O2 -shared -s -o "$OBJ/stats.dll" "${OBJS[@]}" -lkernel32 -luser32
[[ ! -L "$OUT/lang" ]] || { echo "refusing symlink: $OUT/lang" >&2; exit 1; }
mkdir -p "$OUT/lang"
cp --remove-destination "$OBJ/stats.dll" stats.rml.json stats.ini stats_strings.ini "$OUT/"
cp --remove-destination lang/*.ini "$OUT/lang/"
# Drop retired translations only in the two build trees. A custom destination
# might have its own translations, or belong to another plugin.
if [[ "$OUT" == "$PWD/build-out/plugins" || "$OUT" == "${PWD%/*}/build-out/plugins" ]]; then
    for staged in "$OUT"/lang/*.ini; do
        [[ -f "lang/${staged##*/}" ]] || rm -f -- "$staged"
    done
fi
sha256sum "$OUT/stats.dll"
