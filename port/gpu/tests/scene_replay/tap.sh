#!/usr/bin/env bash
# The recorder of whole dispatches in the built library, and their replay (tlg-dev distrobox): tap.sh DATASET [LIB]. No game, no launch. As live.sh, which builds the same way
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/tap"; mkdir -p "$out"; lib="${2:-$gpu/../out/gpu/libtlggpu.so}"
stubs="${STUBS:-$gpu/../../../../testdata/gbuffer-own/rehearse/stubs.c}"; user="$(mktemp -d)"; trap 'rm -rf "$user"' EXIT
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
glslangValidator --quiet -V --target-env vulkan1.3 "$here/tap.comp" -o "$out/tap.spv"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; }
eval "clang++ -std=gnu++23 -O1 -w -fPIE -pie -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -I\"$gpu/tests\" $(flags INCLUDES)" \
    '"$here/tap.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_core/image_diff.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$bin"'
export VK_LOADER_LAYERS_DISABLE='~implicit~'
data="$1"
record() { GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" ${DEBUGGER:-} timeout 200 "$bin" "$lib" "$data" "$out/tap.spv" "$1"; }
record "$user/whole"
# The replay, and what it must not call a pass: each spoiled copy of the dataset has to end with its own verdict
g++ -std=c++20 -Wall -Wextra -Werror -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" "$here/coverage.cpp" -o "$out/coverage"
"$out/coverage" # (either one failing ends this script)
bad=0
try() { # WANTED-RC NAME DATASET ARGS...
    local want=$1 name=$2 rc=0; shift 2
    bash "$here/lighting.sh" "$@" > "$out/tap-$name.txt" 2>&1 || rc=$?
    if [ "$rc" = "$want" ]; then echo "ok   $name: $(tail -1 "$out/tap-$name.txt")"; else bad=1; echo "FAIL $name: ended with $rc, not $want"; tail -12 "$out/tap-$name.txt"; fi
}
copy() { rm -rf "$user/$1"; cp -r "$user/whole" "$user/$1"; python3 - "$user/$1" "$1" <<'P'
import json, sys
d, kind = sys.argv[1:]
lines = [json.loads(l) for l in open(d + "/dispatches.jsonl")]
about = json.load(open(d + "/dataset.json"))
target = lambda l: next(i for i in l["whole"]["images"] if i["written"])
if kind == "one_lost": lines.pop()
if kind == "no_counts": del about["whole_came_by"]
if kind == "other_result": target(lines[1])["after"] = target(lines[1])["before"]
if kind == "input_lost": lines[0]["whole"]["missing"] = "image 2 is not there"
if kind == "never_came": lines, about["whole_came_by"] = [], {"0000000000001234": 0}
if kind == "other_frame": about["whole_frames"][1]["came_by"]["0000000000001234"] = 3; about["whole_frames"][0]["came_by"] = {}
if kind == "no_frames": del about["whole_frames"]
if kind == "other_subgroup": lines[0]["whole"]["subgroup"] = 16
if kind == "two_programs": about["whole_came_by"]["0000000000001235"] = 0
open(d + "/dispatches.jsonl", "w").write("".join(json.dumps(l) + "\n" for l in lines))
json.dump(about, open(d + "/dataset.json", "w"))
P
}
CUT=1 record "$user/cut"
try 3 last_frame_cut_off "$user/cut" --expect 1234
try 0 as_it_is "$user/whole" --expect 1234
try 3 the_six_are_not_there "$user/whole"
for k in one_lost no_counts input_lost never_came other_frame no_frames other_subgroup; do copy $k; try 3 $k "$user/$k" --expect 1234; done
copy two_programs; try 3 two_programs "$user/two_programs" --expect 1234,1235
copy other_result; try 1 other_result "$user/other_result" --expect 1234
[ $bad = 0 ] && echo "PASS whole dispatches: recorder, replay and its verdicts" || { echo "FAIL whole dispatches"; exit 1; }
