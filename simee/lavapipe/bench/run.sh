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
# the 1:1 frames never filter) with the texture shader, as shader "scaled". After the rounds come
# untimed 1:1 frames. Base and new draw the texture shader on a BGRA8 target ("texture-bgra"),
# tint.frag, which must take the general path in every build, on an RGBA8 and a BGRA8 target ("tint",
# "tint-bgra"), and the texture shader blended by a constant alpha ("fade"). New and new-nolinear draw
# two solid colors from push constants, at offset 16 ("push16", "push16-bgra") and as a vec3 ("push3",
# "push3-bgra"); not base, whose linear path gets these wrong on x86_64. New also draws the texture
# and push16 shaders under an occlusion query that spans three render passes ("texture-query",
# "push16-query"; OUT_DIR/queries.jsonl). Writes OUT_DIR/results.jsonl
# (one line per timed run, with "build", "shader" and "round") and OUT_DIR/summary.md: the median over
# rounds of each run's median frame time, NEW against BASE and NEW-NOLINEAR, and the frames
# (OUT_DIR/SHADER-BUILD.rgba) byte by byte against a reference drawn by llvmpipe's general path: base,
# or new-nolinear for the push constants. Exits non-zero when a run fails, a composed frame or a query's count is wrong,
# any byte is further from its reference than allowed (1 for texture, texture-bgra and fade, 2 for
# scaled, 0 for the tints and the push constants), or NEW's texture or scaled time is above 0.7 x
# NEW-NOLINEAR (it no longer takes the linear path). Needs cc, libvulkan-dev and glslangValidator.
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
glslangValidator -V -o "$out/tint.spv" "$here/tint.frag" >/dev/null
glslangValidator -V -o "$out/push16.spv" "$here/push16.frag" >/dev/null
glslangValidator -V -o "$out/push3.spv" "$here/push3.frag" >/dev/null
# The environment that runs build $1 (base, new or new-nolinear), into the array envs.
set_envs() {
  local dir=$new
  [[ $1 == base ]] && dir=$base
  envs=("VK_DRIVER_FILES=$dir/lib64/vulkan/lvp_icd.json" "VK_ICD_FILENAMES=$dir/lib64/vulkan/lvp_icd.json")
  # LP_PERF takes flag names, not numbers: no_rast_linear is PERF_NO_RAST_LINEAR (0x100).
  if [[ $1 == new-nolinear ]]; then envs+=("LP_PERF=no_rast_linear"); fi
}
# Run quadbench on build $1, shader $2, with the arguments that follow; its JSON goes into line.
quadbench() {
  local b=$1 shader=$2 rc=0
  shift 2
  set_envs "$b"
  line=$(env "${envs[@]}" "$out/quadbench" "$out/vert.spv" "$@") || rc=$?
  [[ $line == \{* ]] || { echo "quadbench failed ($rc) on $b, $shader" >&2; exit 1; }
  ((rc == 0)) || failed=1
}
: >"$out/results.jsonl"
failed=0
orders=("base new new-nolinear" "new new-nolinear base" "new-nolinear base new")
for r in $(seq 1 "$rounds"); do
  # Rotate through the three orders, so over every 3 rounds each build runs once in each slot
  # (first, second, last) and none always runs on a warmer or colder machine.
  for b in ${orders[(r - 1) % 3]}; do
    for shader in compositor texture scaled; do
      case $shader in
        compositor) args=("$out/compositor.spv") ;;
        texture) args=("$out/texture.spv" --dump "$out/texture-$b.rgba") ;;
        scaled) args=("$out/texture.spv" --width 1000 --height 1000 --scaled --dump "$out/scaled-$b.rgba") ;;
      esac
      quadbench "$b" "$shader" "${args[@]}"
      echo "${line%\}}, \"build\": \"$b\", \"shader\": \"$shader\", \"round\": $r}" | tee -a "$out/results.jsonl"
    done
  done
done
for b in base new; do
  for shader in texture-bgra tint tint-bgra fade; do
    spv=${shader%-bgra}
    [[ $shader != fade ]] || spv=texture
    args=("$out/$spv.spv" --frames 1 --warmup 0 --dump "$out/$shader-$b.rgba")
    [[ $shader != *-bgra ]] || args+=(--bgra)
    [[ $shader != fade ]] || args+=(--fade)
    [[ $shader == texture* ]] || args+=(--no-check)  # its frame is not the usual blend of the layers
    quadbench "$b" "$shader" "${args[@]}"
    echo "$b, $shader, untimed: $line"
  done
done
for b in new new-nolinear; do
  for shader in push16 push16-bgra push3 push3-bgra; do
    args=("$out/${shader%-bgra}.spv" --frames 1 --warmup 0 --push --no-check --dump "$out/$shader-$b.rgba")
    [[ $shader != *-bgra ]] || args+=(--bgra)
    quadbench "$b" "$shader" "${args[@]}"
    echo "$b, $shader, untimed: $line"
  done
done
: >"$out/queries.jsonl"
for shader in texture push16; do
  args=("$out/$shader.spv" --frames 1 --warmup 0 --query)
  [[ $shader != push16 ]] || args+=(--push --no-check)
  quadbench new "$shader-query" "${args[@]}"
  echo "${line%\}}, \"shader\": \"$shader\"}" | tee -a "$out/queries.jsonl"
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

# Each byte of the frames against the general path's.
lines += ["", "Frames against the general path's, byte by byte. The tints take it in every build, and the push constants are "
          "exact in 8 bits, so they must match exactly:", "",
          "| frame | build | reference | max abs diff | allowed | differing bytes |", "|---|---|---|---|---|---|"]
over = []
both = ("new", "new-nolinear")
frames = [("1:1", "texture", 1, both, "base"), ("scaled", "scaled", 2, both, "base"),
          ("1:1, BGRA8 target", "texture-bgra", 1, ("new",), "base"),
          ("tint", "tint", 0, ("new",), "base"), ("tint, BGRA8 target", "tint-bgra", 0, ("new",), "base"),
          ("constant-alpha fade", "fade", 1, ("new",), "base")]
for name, shader in (("push constant at 16", "push16"), ("vec3 push constant", "push3")):
    frames += [(name, shader, 0, ("new",), "new-nolinear"),
               (f"{name}, BGRA8 target", f"{shader}-bgra", 0, ("new",), "new-nolinear")]
for name, shader, limit, builds, refbuild in frames:
    ref = open(f"{sys.argv[3]}/{shader}-{refbuild}.rgba", "rb").read()
    for b in builds:
        got = open(f"{sys.argv[3]}/{shader}-{b}.rgba", "rb").read()
        if len(got) != len(ref):
            lines.append(f"| {name} | {b} | {refbuild} | size {len(got)}, not {len(ref)} | {limit} | - |")
            over.append(f"{name} {b}")
            continue
        d = [] if got == ref else [abs(x - y) for x, y in zip(got, ref) if x != y]
        mx = max(d, default=0)
        lines.append(f"| {name} | {b} | {refbuild} | {mx} | {limit} | {len(d)} of {len(ref)} |")
        if mx > limit:
            over.append(f"{name} {b}")
lines += ["", "FAIL: too far from the general path: " + ", ".join(over) + "." if over else
          "Every frame is as close to the general path's as allowed."]
slow = False
lines.append("")
for name, shader in (("1:1", "texture"), ("scaled", "scaled")):
    ratio = med[("new", shader)] / med[("new-nolinear", shader)]
    ok = ratio <= 0.7
    slow |= not ok
    lines.append(f"{'' if ok else 'FAIL: '}The texture shader's {name} frame {'takes' if ok else 'does not take'} the linear path: "
                 f"new is {ratio:.2f} x new-nolinear, allowed 0.70.")
lines += ["", "Occlusion query over three render passes, new build:", ""]
for q in map(json.loads, open(f"{sys.argv[3]}/queries.jsonl")):
    ok = q["samples"] == q["samples_want"]
    lines.append(f"- {'' if ok else 'FAIL: '}{q['shader']}: {q['samples']} samples, expected {q['samples_want']}")
open(sys.argv[2], "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
sys.exit(4 if over or slow else 0)
EOF
((diff_rc == 0 || diff_rc == 4)) || { echo "summary failed ($diff_rc)" >&2; exit 1; }
((failed == 0)) || { echo "a composed frame did not match its layers, or a query miscounted: see off_pixels and samples in the lines above" >&2; exit 1; }
((diff_rc == 0)) || { echo "a frame is too far from the general path's, or the linear path is not used: see summary.md" >&2; exit 1; }
