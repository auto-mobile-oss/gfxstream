#!/usr/bin/env bash
# Composition-quad benchmark: two lavapipe builds, each with gfxstream's compositor shader and with
# a texture-only one, in alternating rounds on this machine (quadbench.c says what a frame is). The
# new build also runs a third time with llvmpipe's linear rasterizer off (LP_PERF=no_rast_linear),
# as "new-nolinear", to show whether its frame time comes from the linear path.
#
#   simee/lavapipe/bench/run.sh BASE_DIR NEW_DIR OUT_DIR [ROUNDS]
#
# BASE_DIR and NEW_DIR are unpacked lavapipe tarballs (lib64/vulkan/lvp_icd.json). ROUNDS (default 6)
# must be a multiple of 3. Every round also times quadbench --scaled (bilinear magnification, which
# the 1:1 frames never filter) with the texture shader, as shader "scaled". Writes
# OUT_DIR/results.jsonl (one line per run, with "build", "shader" and "round") and OUT_DIR/summary.md:
# the median over rounds of each run's median frame time, NEW against BASE and NEW-NOLINEAR, and the
# texture shader's 1:1 and scaled frames (OUT_DIR/{texture,scaled}-BUILD.rgba) of new and
# new-nolinear against base byte by byte (base takes llvmpipe's general path, the reference). Exits
# non-zero when a run fails, a composed frame is wrong, any byte is more than 1 (1:1 frame) or 2
# (scaled frame) away from base, or the texture shader's NEW time is above 0.7 x NEW-NOLINEAR (it no
# longer takes the linear path). Needs cc, libvulkan-dev and glslangValidator.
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
    for shader in compositor texture scaled; do
      case $shader in
        compositor) args=("$out/compositor.spv") ;;
        texture) args=("$out/texture.spv" --dump "$out/texture-$b.rgba") ;;
        scaled) args=("$out/texture.spv" --width 1000 --height 1000 --scaled --dump "$out/scaled-$b.rgba") ;;
      esac
      rc=0
      line=$(env "${envs[@]}" "$out/quadbench" "$out/vert.spv" "${args[@]}") || rc=$?
      [[ $line == \{* ]] || { echo "quadbench failed ($rc) on $b, $shader" >&2; exit 1; }
      ((rc == 0)) || failed=1
      echo "${line%\}}, \"build\": \"$b\", \"shader\": \"$shader\", \"round\": $r}" | tee -a "$out/results.jsonl"
    done
  done
done
diff_rc=0
python3 -I - "$out/results.jsonl" "$out/summary.md" "$out" <<'EOF' || diff_rc=$?
import json, statistics as st, sys
rows = [json.loads(l) for l in open(sys.argv[1])]
m = {}
for r in rows:
    m.setdefault((r["build"], r["shader"]), []).append(r["ms_p50"])
med = {k: st.median(v) for k, v in m.items()}
lines = ["| shader | base, ms/frame | new, ms/frame | new-nolinear, ms/frame | new vs base | new vs new-nolinear |",
         "|---|---|---|---|---|---|"]
for s in ("compositor", "texture", "scaled"):
    b, n, nl = med[("base", s)], med[("new", s)], med[("new-nolinear", s)]
    lines.append(f"| {s} | {b:.2f} | {n:.2f} | {nl:.2f} | {100 * (n / b - 1):+.0f}% | {100 * (n / nl - 1):+.0f}% |")
lines.append("")
composed = [r for r in rows if r["shader"] != "scaled"]
scaled = next(r for r in rows if r["shader"] == "scaled")
bad = [r for r in composed if r["off_pixels"]]
lines.append(f"Median over {len(m[('base', 'compositor')])} rounds of each run's median of "
             f"{composed[0]['frames']} frames, on {composed[0]['device']}: {composed[0]['width']}x{composed[0]['height']}, "
             f"{composed[0]['layers']} opaque layers and a translucent one; scaled is one {scaled['src_width']}x{scaled['src_height']} "
             f"hash-noise layer magnified to {scaled['width']}x{scaled['height']} by the texture shader, "
             f"LINEAR, CLAMP_TO_EDGE. new-nolinear is the new build with llvmpipe's linear rasterizer off "
             f"(LP_PERF=no_rast_linear). " + (f"{len(bad)} runs composed a frame that does not match its layer: "
             + ", ".join(f"{r['build']}/{r['shader']}" for r in bad) if bad else
             f"Every composed frame matched the blend of its layers to 1 in 255 (largest channel error {max(r['max_diff'] for r in composed):.2f})."))

# Each byte of new's and new-nolinear's frames against base's (the general path).
lines += ["", "The texture shader's frames against base, byte by byte:", "",
          "| frame | build | max abs diff | allowed | differing bytes |", "|---|---|---|---|---|"]
over = []
for name, shader, limit in (("1:1", "texture", 1), ("scaled", "scaled", 2)):
    ref = open(f"{sys.argv[3]}/{shader}-base.rgba", "rb").read()
    for b in ("new", "new-nolinear"):
        got = open(f"{sys.argv[3]}/{shader}-{b}.rgba", "rb").read()
        if len(got) != len(ref):
            lines.append(f"| {name} | {b} | size {len(got)}, base {len(ref)} | {limit} | - |")
            over.append(f"{name} {b}")
            continue
        d = [] if got == ref else [abs(x - y) for x, y in zip(got, ref) if x != y]
        mx = max(d, default=0)
        lines.append(f"| {name} | {b} | {mx} | {limit} | {len(d)} of {len(ref)} |")
        if mx > limit:
            over.append(f"{name} {b}")
lines += ["", "FAIL: too far from base: " + ", ".join(over) + "." if over else "Every frame is as close to base as allowed."]
ratio = med[("new", "texture")] / med[("new-nolinear", "texture")]
slow = ratio > 0.7
if slow:
    lines += ["", f"FAIL: the texture shader does not take the linear path: new is {ratio:.2f} x new-nolinear, allowed 0.70."]
open(sys.argv[2], "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
sys.exit(4 if over or slow else 0)
EOF
((diff_rc == 0 || diff_rc == 4)) || { echo "summary failed ($diff_rc)" >&2; exit 1; }
((failed == 0)) || { echo "a composed frame did not match its layers: results.jsonl has off_pixels" >&2; exit 1; }
((diff_rc == 0)) || { echo "a frame is too far from base, or the linear path is not used: see summary.md" >&2; exit 1; }
