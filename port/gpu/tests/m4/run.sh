#!/usr/bin/env bash
# Run in tlg-dev. Each run builds in its own directory, so an earlier executable cannot mask a bad build.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O1 -Wall -Inative tests/m4/rules.cpp native/occlusion_live/stage.cpp native/render_core/frame_plan.cpp -o "$out/rules"
"$out/rules"
TLG_IGPU=1 TLG_IGPU_SHADOW=1024 "$out/rules"
TLG_IGPU=low "$out/rules"
if [[ ${1:-} == --rules ]]; then exit 0; fi
glslangValidator --target-env vulkan1.3 --vn M4_SPHERE -o "$out/sphere.h" native/frame_passes/sphere.comp
glslangValidator --target-env vulkan1.3 -DBALLOT_WIDTH=512 --vn M4_SPHERE_IGPU -o "$out/sphere_igpu.h" native/frame_passes/sphere.comp
glslangValidator --target-env vulkan1.3 --vn M4_FACING -o "$out/facing.h" native/frame_passes/facing.comp
glslangValidator --target-env vulkan1.3 --vn M4_FACING_V1 -o "$out/facing_v1.h" tests/m4/facing_v1.comp
glslangValidator --target-env vulkan1.3 -DONLY_SHARED --vn M4_FACING_SHARED -o "$out/facing_shared.h" native/frame_passes/facing.comp
# When checking a build, refuse to test a different copy of the shader.
link=()
if [[ -n ${M4_LIBRARY:-} ]]; then
    export M4_LIBRARY="$(realpath -e "$M4_LIBRARY")"
    export TLG_USER_DIR="$out/user" GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000
    mkdir "$TLG_USER_DIR"
    stubs=${STUBS:-../../../../testdata/gbuffer-own/rehearse/stubs.c}
    clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
    echo '__thread void* runtime_fault_recover;' | clang -x c -c - -o "$out/tls.o"
    echo '{ global: runtime_*; tlg_*; local: *; };' > "$out/guest.map"
    link=("$out/stubs.o" "$out/tls.o" -rdynamic "-Wl,--version-script=$out/guest.map")
fi
if [[ ${1:-} == --post ]]; then
    shift
    clang++ -std=c++23 -O1 -Wall -Inative -Itests tests/m4/post.cpp native/render_core/frame_plan.cpp "${link[@]}" -ldl -o "$out/post"
    "$out/post" "$@"
    if [[ -n ${M4_LIBRARY:-} ]]; then
        "$out/post" --off "$out/disabled"
        "$out/post" --on "$out/enabled"
    fi
    exit 0
fi
if [[ ${1:-} == --particles || ${1:-} == --late-views || ${1:-} == --sun ]]; then
    test=particles
    if [[ $1 == --late-views ]]; then test=late_views; fi
    if [[ $1 == --sun ]]; then test=sun; fi
    shift
    clang++ -std=c++23 -O1 -Wall -Inative -Itests "tests/m4/$test.cpp" native/scene_replay/{pieces,memory}.cpp "${link[@]}" -lzstd -ldl -o "$out/$test"
    "$out/$test" "$@"
    exit 0
fi
if [[ -n ${M4_LIBRARY:-} ]]; then
    python3 - "$M4_LIBRARY" "$out/sphere.h" "$out/sphere_igpu.h" "$out/facing.h" <<'SHADER'
import mmap, re, struct, sys
from pathlib import Path
with open(sys.argv[1], "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as lib:
    for header in sys.argv[2:]:
        words = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', Path(header).read_text())]
        binary = struct.pack("<%dI" % len(words), *words)
        if not words or words[0] != 0x07230203 or lib.find(binary) < 0:
            raise SystemExit("Library does not contain the tested shader " + Path(header).stem)
        print("Confirmed", Path(header).stem, "module in", sys.argv[1])
SHADER
fi
source=tests/m4/replay.cpp
if [[ ${1:-} == --post-gpu ]]; then
    [[ $# == 2 ]] || { echo "usage: tests/m4/run.sh --post-gpu MODULES" >&2; exit 2; }
    source=tests/m4/post_gpu.cpp
    # Pin the two buffer-free kernels whose interfaces we checked.
    (cd "$2" && sha256sum --check <<'MODULES'
bb163185c568afb568ca6338bc332fe7f15f90429bb1181b5d5336064f435d8f  sh3177
4a1f156f55a8c9bb4a5f17270ace5105099a23c6f909f5fce619a3dd78b5624b  sh3181
MODULES
    )
fi
clang++ -I"$out" -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers -Itests -Inative -I. -Ishadps4 "$source" native/render_core/frame_plan.cpp native/scene_replay/{pieces,memory}.cpp native/render_gpu/host_buffer.cpp shadps4/video_core/renderer_vulkan/vk_common.cpp "${link[@]}" -lzstd -lfmt -ldl -o "$out/replay"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
if [[ ${1:-} == --post-gpu ]]; then
    "$out/replay" "$2" "$out/pieces"
    exit 0
fi
if [[ ${1:-} == --effects ]]; then
    [[ $# == 2 ]] || { echo "usage: tests/m4/run.sh --effects DATASET" >&2; exit 2; }
    mkdir "$out/effects"
    M4_HDR_TRIAL=1 M4_PARTICLE_TRIAL=1 "$out/replay" "$2" "$out/effects"
    exit 0
fi
[ "$#" -gt 0 ] || { echo "usage: tests/m4/run.sh DATASET [DATASET ...]" >&2; exit 2; }
for dataset do
    echo "fixture $dataset"
    python3 tests/m4/consumer.py "$out/replay" "$dataset"
done
