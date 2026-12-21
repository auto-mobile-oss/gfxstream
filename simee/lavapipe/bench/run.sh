#!/usr/bin/env bash
# Composition-quad benchmark: two lavapipe builds, each with gfxstream's compositor shader and with
# a texture-only one, in alternating rounds on this machine (quadbench.c says what a frame is). The
# new build also runs a third time with llvmpipe's linear rasterizer off (LP_PERF=no_rast_linear),
# as "new-nolinear", to show whether its frame time comes from the linear path.
#
#   simee/lavapipe/bench/run.sh BASE_DIR NEW_DIR OUT_DIR [ROUNDS]
#
# BASE_DIR and NEW_DIR are unpacked lavapipe tarballs (lib64/vulkan/lvp_icd.json). ROUNDS (default 6)
# must be a multiple of 3. Writes OUT_DIR/results.jsonl (one line per run, with "build" and "round")
# and OUT_DIR/summary.md (the median over rounds of each run's median frame time, and NEW against
# BASE and NEW-NOLINEAR). Each build also draws one frame of quadbench --scaled (bilinear
# magnification, which the 1:1 frames never filter) with the texture shader, to
# OUT_DIR/scaled-BUILD.rgba; summary.md compares new and new-nolinear with base byte by byte (base
# takes llvmpipe's general path, the reference). Exits non-zero when a run fails, a composed frame
# is wrong, or a scaled frame is more than 2 away from base in any byte. Needs cc, libvulkan-dev and
# glslangValidator.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../../.." && pwd)
base=$(cd "$1" && pwd) new=$(cd "$2" && pwd) out=$3 rounds=${4:-6}
((rounds > 0 && rounds % 3 == 0)) || { echo "ROUNDS must be a positive multiple of 3" >&2; exit 2; }
mkdir -p "$out"
out=$(cd "$out" && pwd)
cc -O2 -std=c11 -o "$out/quadbench" "$here/quadbench.c" -lvulkan -lm
glslangValidator -V -o "$out/vert.spv" "$src/host/vulkan/compositor.vert" >/dev/null
glslangValidator -V -o "$out/compositor.spv" "$src/host/vulkan/compositor.frag" >/dev/null
glslangValidator -V -o "$out/texture.spv" "$here/texture.frag" >/dev/null
# The environment that runs build $1 (base, new or new-nolinear), into the array envs.
set_envs() {
  local dir=$new
  [[ $1 == base ]] && dir=$base
  envs=("VK_DRIVER_FILES=$dir/lib64/vulkan/lvp_icd.json" "VK_ICD_FILENAMES=$dir/lib64/vulkan/lvp_icd.json")
  # LP_PERF takes flag names, not numbers: no_rast_linear is PERF_NO_RAST_LINEAR (0x100).
  if [[ $1 == new-nolinear ]]; then envs+=("LP_PERF=no_rast_linear"); fi
}
: >"$out/results.jsonl"
failed=0
orders=("base new new-nolinear" "new new-nolinear base" "new-nolinear base new")
for r in $(seq 1 "$rounds"); do
  # Rotate through the three orders, so over every 3 rounds each build runs once in each slot
  # (first, second, last) and none always runs on a warmer or colder machine.
  for b in ${orders[(r - 1) % 3]}; do
    set_envs "$b"
    for frag in compositor texture; do
      rc=0
      line=$(env "${envs[@]}" "$out/quadbench" "$out/vert.spv" "$out/$frag.spv") || rc=$?
      [[ $line == \{* ]] || { echo "quadbench failed ($rc) on $b, $frag" >&2; exit 1; }
      ((rc == 0)) || failed=1
      echo "${line%\}}, \"build\": \"$b\", \"shader\": \"$frag\", \"round\": $r}" | tee -a "$out/results.jsonl"
    done
  done
done
# Scaled bilinear frames, one per build, compared with base below.
for b in base new new-nolinear; do
  set_envs "$b"
  env "${envs[@]}" "$out/quadbench" "$out/vert.spv" "$out/texture.spv" --width 1000 --height 1000 \
    --scaled "$out/scaled-$b.rgba" >"$out/scaled-$b.json" || { echo "quadbench --scaled failed on $b" >&2; exit 1; }
done
scaled_rc=0
python3 -I - "$out/results.jsonl" "$out/summary.md" "$out" <<'EOF' || scaled_rc=$?
import json, statistics as st, sys
rows = [json.loads(l) for l in open(sys.argv[1])]
m = {}
for r in rows:
    m.setdefault((r["build"], r["shader"]), []).append(r["ms_p50"])
med = {k: st.median(v) for k, v in m.items()}
lines = ["| shader | base, ms/frame | new, ms/frame | new-nolinear, ms/frame | new vs base | new vs new-nolinear |",
         "|---|---|---|---|---|---|"]
for s in ("compositor", "texture"):
    b, n, nl = med[("base", s)], med[("new", s)], med[("new-nolinear", s)]
    lines.append(f"| {s} | {b:.2f} | {n:.2f} | {nl:.2f} | {100 * (n / b - 1):+.0f}% | {100 * (n / nl - 1):+.0f}% |")
lines.append("")
bad = [r for r in rows if r["off_pixels"]]
lines.append(f"Median over {len(m[('base', 'compositor')])} rounds of each run's median of "
             f"{rows[0]['frames']} frames: {rows[0]['width']}x{rows[0]['height']}, {rows[0]['layers']} opaque layers and a translucent one, "
             f"on {rows[0]['device']}. new-nolinear is the new build with llvmpipe's linear rasterizer off "
             f"(LP_PERF=no_rast_linear). " + (f"{len(bad)} runs composed a frame that does not match its layer: "
             + ", ".join(f"{r['build']}/{r['shader']}" for r in bad) if bad else
             f"Every composed frame matched the blend of its layers to 1 in 255 (largest channel error {max(r['max_diff'] for r in rows):.2f})."))

# Scaled frames: each byte of new and new-nolinear against base (the general path).
ref = open(f"{sys.argv[3]}/scaled-base.rgba", "rb").read()
sj = json.load(open(f"{sys.argv[3]}/scaled-base.json"))
worst = 0
lines += ["", f"Scaled bilinear frame (texture shader, {sj['src_width']}x{sj['src_height']} hash-noise texture magnified "
          f"to {sj['width']}x{sj['height']}, LINEAR, CLAMP_TO_EDGE, one frame) against base, byte by byte:", "",
          "| build | max abs diff | differing bytes |", "|---|---|---|"]
for b in ("new", "new-nolinear"):
    got = open(f"{sys.argv[3]}/scaled-{b}.rgba", "rb").read()
    if len(got) != len(ref):
        lines.append(f"| {b} | size {len(got)}, base {len(ref)} | - |")
        worst = 256
        continue
    if got == ref:
        mx, n = 0, 0
    else:
        d = [abs(x - y) for x, y in zip(got, ref) if x != y]
        mx, n = max(d), len(d)
    worst = max(worst, mx)
    lines.append(f"| {b} | {mx} | {n} of {len(ref)} |")
lines += ["", "FAIL: a scaled frame is more than 2 from base." if worst > 2 else "Scaled frames are within 2 of base."]
open(sys.argv[2], "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
sys.exit(4 if worst > 2 else 0)
EOF
((scaled_rc == 0 || scaled_rc == 4)) || { echo "summary failed ($scaled_rc)" >&2; exit 1; }
((failed == 0)) || { echo "a composed frame did not match its layers: results.jsonl has off_pixels" >&2; exit 1; }
((scaled_rc == 0)) || { echo "a scaled frame differs from base by more than 2: see summary.md" >&2; exit 1; }
