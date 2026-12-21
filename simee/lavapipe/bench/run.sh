#!/usr/bin/env bash
# Composition-quad benchmark: two lavapipe builds, each with gfxstream's compositor shader and with
# a texture-only one, in alternating rounds on this machine (quadbench.c says what a frame is). The
# new build also runs a third time with llvmpipe's linear rasterizer off (LP_PERF=no_rast_linear),
# as "new-nolinear", to show whether its frame time comes from the linear path.
#
#   simee/lavapipe/bench/run.sh BASE_DIR NEW_DIR OUT_DIR [ROUNDS]
#
# BASE_DIR and NEW_DIR are unpacked lavapipe tarballs (lib64/vulkan/lvp_icd.json). Writes
# OUT_DIR/results.jsonl (one line per run, with "build" and "round") and OUT_DIR/summary.md (the
# median over rounds of each run's median frame time, and NEW against BASE and NEW-NOLINEAR). Exits
# non-zero when a run fails or a composed frame is wrong. Needs cc, libvulkan-dev and glslangValidator.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../../.." && pwd)
base=$(cd "$1" && pwd) new=$(cd "$2" && pwd) out=$3 rounds=${4:-5}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cc -O2 -std=c11 -o "$out/quadbench" "$here/quadbench.c" -lvulkan -lm
glslangValidator -V -o "$out/vert.spv" "$src/host/vulkan/compositor.vert" >/dev/null
glslangValidator -V -o "$out/compositor.spv" "$src/host/vulkan/compositor.frag" >/dev/null
glslangValidator -V -o "$out/texture.spv" "$here/texture.frag" >/dev/null
: >"$out/results.jsonl"
failed=0
for r in $(seq 1 "$rounds"); do
  # Alternate the order each round, so no build always runs on a warmer machine.
  if ((r % 2)); then order="base new new-nolinear"; else order="new-nolinear new base"; fi
  for b in $order; do
    dir=$new
    [[ $b == base ]] && dir=$base
    envs=("VK_DRIVER_FILES=$dir/lib64/vulkan/lvp_icd.json" "VK_ICD_FILENAMES=$dir/lib64/vulkan/lvp_icd.json")
    # LP_PERF takes flag names, not numbers: no_rast_linear is PERF_NO_RAST_LINEAR (0x100).
    [[ $b == new-nolinear ]] && envs+=("LP_PERF=no_rast_linear")
    for frag in compositor texture; do
      rc=0
      line=$(env "${envs[@]}" "$out/quadbench" "$out/vert.spv" "$out/$frag.spv") || rc=$?
      [[ $line == \{* ]] || { echo "quadbench failed ($rc) on $b, $frag" >&2; exit 1; }
      ((rc == 0)) || failed=1
      echo "${line%\}}, \"build\": \"$b\", \"shader\": \"$frag\", \"round\": $r}" | tee -a "$out/results.jsonl"
    done
  done
done
python3 -I - "$out/results.jsonl" "$out/summary.md" <<'EOF'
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
open(sys.argv[2], "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
EOF
((failed == 0)) || { echo "a composed frame did not match its layers: results.jsonl has off_pixels" >&2; exit 1; }
