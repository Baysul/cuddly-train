#!/bin/bash
# Tests xivperf_native.dll against the real game code, outside the game.
#   run.sh [test...]          default: every test (about 35 s)
#   run.sh bench              times the bone matrices and the job list, the game's and the replacements
# It never touches the game's files, its Wine prefix or the plugin's build output.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
game=${XIV_EXE:-"$HOME/.local/share/Steam/steamapps/common/FINAL FANTASY XIV Online/game/ffxiv_dx11.exe"}
wine=${XIV_WINE:-/usr/share/steam/compatibilitytools.d/proton-cachyos-slr/files/bin/wine}
work=${XIV_TEST_DIR:-/var/tmp/xivperf-test}
game_sha256=7cd1fed8ac63eef70c9e1b0f112527d05ceae39a5dad747fe1112c98a44e9be6

mkdir -p "$work"
echo "$game_sha256  $game" | sha256sum --quiet --check || {
    echo "not game 2026.11.25: the addresses in the tests need updating" >&2
    exit 2
}
sh "$here/../build.sh" "$work"
cp --reflink=auto "$game" "$work/game.exe"
cd "$work"
export WINEPREFIX="$work/prefix" WINEDEBUG=-all WINENTSYNC=1 DISPLAY= WAYLAND_DISPLAY=
export WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe=d"
[ -d "$WINEPREFIX" ] || "$wine" wineboot -i >/dev/null 2>&1

build() {   # the test's own image base keeps the game's address range free
    x86_64-w64-mingw32-gcc -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-function \
        -Wl,--image-base,0x10000000 -Wl,--disable-dynamicbase -o "$1.exe" "$here/$1.c"
}
run() {
    nice timeout 90 "$wine" "$1.exe" game.exe xivperf_native.dll "${@:2}" 2>&1 | grep -v ntsync
}

if [ "${1:-}" = bench ]; then   # one after the other: timings must not overlap
    build bone_matrices
    build job_list_bench
    run bone_matrices bench
    run job_list_bench
    exit
fi

report() {
    build "$1" && output=$(run "$1") && result=ok || result=FAILED
    printf '%s: %s\n%s\n' "$1" "$result" "${output:-}" | sed '2,$s/^/    /'
    [ $result = ok ]
}

[ $# -gt 0 ] || set -- bone_matrices job_list havok_child_table command_sort notifier_list temp_allocator
failed=0
while [ $# -gt 0 ]; do   # two at a time: some use 15 threads
    report "$1" & first=$!
    [ $# -gt 1 ] && { report "$2" || failed=1; }
    wait $first || failed=1
    shift $(($# > 1 ? 2 : 1))
done
exit $failed
