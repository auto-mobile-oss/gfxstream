#!/usr/bin/env bash
# Conformance check for a lavapipe build against another: dEQP-VK groups that run llvmpipe's blit
# and linear paths, on both builds, on this machine. Fails on any case the base build passes and the
# new one does not.
#
#   simee/lavapipe/bench/deqp.sh build CTS_DIR          deqp-vk of VK-GL-CTS $CTS_TAG, and only what it
#                                                      runs with, into CTS_DIR/vulkan (kept if there)
#   simee/lavapipe/bench/deqp.sh run CTS_DIR BASE_DIR NEW_DIR OUT_DIR [NEW_SYMBOLS]
#
# BASE_DIR and NEW_DIR are unpacked lavapipe tarballs. Writes OUT_DIR/<build>-<n>.qpa and .log, one
# per group, OUT_DIR/results.tsv (case, base status, new status) and OUT_DIR/summary.md. If deqp-vk
# dies by a signal on the new build and NEW_SYMBOLS (NEW_DIR's driver before stripping) is given,
# the case it was running is run again under gdb with that driver, and the backtrace is printed and
# kept in OUT_DIR/gdb-new-<n>.log. Needs cmake, ninja, python3, git and a C++ compiler, and gdb for
# the backtrace. deqp-vk is built for CTS's vulkan_headless target: no window system, so no X11, GLX
# or Wayland development packages.
set -euo pipefail
CTS_TAG=${CTS_TAG:-vulkan-cts-1.4.7.2}
CASE_GROUPS=(
  'dEQP-VK.api.copy_and_blit.core.blit_image.simple_tests.*'
  'dEQP-VK.api.copy_and_blit.core.blit_image.all_formats.color.2d.r8g8b8a8_unorm.*'
  'dEQP-VK.api.copy_and_blit.core.blit_image.all_formats.color.2d.b8g8r8a8_unorm.*'
  'dEQP-VK.texture.filtering.2d.formats.r8g8b8a8_unorm.*'
  'dEQP-VK.pipeline.monolithic.sampler.view_type.2d.format.r8g8b8a8_unorm.*'
  'dEQP-VK.pipeline.monolithic.sampler.view_type.2d.format.b8g8r8a8_unorm.*'
  'dEQP-VK.pipeline.monolithic.image.suballocation.sampling_type.combined.view_type.2d.format.r8g8b8a8_unorm.*'
  'dEQP-VK.pipeline.monolithic.image.suballocation.sampling_type.combined.view_type.2d.format.b8g8r8a8_unorm.*'
  'dEQP-VK.pipeline.monolithic.push_constant.graphics_pipeline.*'
  'dEQP-VK.pipeline.monolithic.blend.format.r8g8b8a8_unorm.states.*'
  'dEQP-VK.query_pool.occlusion_query.*'
  'dEQP-VK.query_pool.statistics_query.fragment_shader_invocations.*'
  'dEQP-VK.api.image_clearing.core.clear_color_image.2d.optimal.single_layer.r8g8b8a8_unorm*'
  'dEQP-VK.renderpasses.renderpass1.suballocation.simple.*'
  'dEQP-VK.renderpasses.renderpass2.suballocation.simple.*'
)

case ${1:-} in
  build)
    cts=$2
    if [[ -x $cts/vulkan/deqp-vk && $(cat "$cts/TAG" 2>/dev/null) == "$CTS_TAG" ]]; then
      echo "deqp-vk $CTS_TAG is built"
      exit 0
    fi
    rm -rf "$cts"
    git clone --quiet --depth 1 --branch "$CTS_TAG" https://github.com/KhronosGroup/VK-GL-CTS.git "$cts/src"
    python3 "$cts/src/external/fetch_sources.py" >/dev/null
    cmake -S "$cts/src" -B "$cts/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDEQP_TARGET=vulkan_headless >/dev/null
    ninja -C "$cts/build" deqp-vk
    # The binary and the data it reads from its own directory; not the objects, sources or build tree.
    cp -a "$cts/build/external/vulkancts/modules/vulkan" "$cts/vulkan"
    find "$cts/vulkan" -name CMakeFiles -type d -prune -exec rm -rf {} +
    find "$cts/vulkan" \( -name '*.a' -o -name '*.o' -o -name '*.ninja' -o -name 'cmake_install.cmake' \) -type f -delete
    rm -rf "$cts/build" "$cts/src"
    echo "$CTS_TAG" >"$cts/TAG"
    du -sh "$cts/vulkan"
    ;;
  run)
    cts=$2 base=$(cd "$3" && pwd) new=$(cd "$4" && pwd) out=$5 syms=${6:-}
    mkdir -p "$out"
    out=$(cd "$out" && pwd)
    bin=$cts/vulkan
    for b in base new; do
      dir=$base
      [[ $b == new ]] && dir=$new
      for i in "${!CASE_GROUPS[@]}"; do
        # deqp-vk reads its data relative to its own directory. A crash ends the group early:
        # the parser below counts the cases it never reached as missing.
        rc=0
        (cd "$bin" && VK_DRIVER_FILES=$dir/lib64/vulkan/lvp_icd.json VK_ICD_FILENAMES=$dir/lib64/vulkan/lvp_icd.json \
          ./deqp-vk -n "${CASE_GROUPS[$i]}" --deqp-log-filename="$out/$b-$i.qpa" --deqp-log-images=disable \
          --deqp-log-shader-sources=disable >"$out/$b-$i.log" 2>&1) || rc=$?
        if ((rc)); then
          echo "deqp-vk exited $rc on $b, ${CASE_GROUPS[$i]}"
          tail -n 20 "$out/$b-$i.log"
        fi
        if ((rc > 128)) && [[ $b == new && -n $syms ]]; then
          # The case it died in: the last one begun and never ended (the group if none began).
          crashed=$(awk '/^#beginTestCaseResult /{c=$2} /^#(endTestCaseResult|terminateTestCaseResult)/{c=""}
            END{print c}' "$out/$b-$i.qpa" 2>/dev/null || true)
          crashed=${crashed:-${CASE_GROUPS[$i]}}
          if ! command -v gdb >/dev/null; then
            echo "no gdb: no backtrace for $crashed"
          elif [[ ! -f $syms ]]; then
            echo "no $syms: no backtrace for $crashed"
          else
            # The same driver with its symbol table, next to a copy of the manifest (whose
            # library_path is ./libvulkan_lvp.so).
            icd=$out/gdb-new-$i
            rm -rf "$icd"
            mkdir -p "$icd"
            cp "$dir/lib64/vulkan/lvp_icd.json" "$icd/"
            cp "$syms" "$icd/libvulkan_lvp.so"
            echo "Running $crashed under gdb, with the driver's symbols:"
            # shellcheck disable=SC2016  # $pc is gdb's
            (cd "$bin" && VK_DRIVER_FILES=$icd/lvp_icd.json VK_ICD_FILENAMES=$icd/lvp_icd.json \
              timeout 900 gdb -q -batch -iex 'set debuginfod enabled off' -ex 'set pagination off' -ex run \
              -ex bt -ex 'info registers' -ex 'x/6i $pc' \
              --args ./deqp-vk -n "$crashed" --deqp-log-filename="$icd/case.qpa" --deqp-log-images=disable \
              --deqp-log-shader-sources=disable >"$out/gdb-new-$i.log" 2>&1) || true
            if grep -q 'received signal' "$out/gdb-new-$i.log"; then
              { sed -n '/received signal/,$p' "$out/gdb-new-$i.log" | head -n 60; } || true
            else
              echo "no signal under gdb; its last lines:"
              tail -n 20 "$out/gdb-new-$i.log"
            fi
          fi
        fi
        grep -q '^#beginTestCaseResult ' "$out/$b-$i.qpa" 2>/dev/null ||
          { echo "no case of ${CASE_GROUPS[$i]} ran on $b: the group is misnamed or deqp-vk is broken" >&2; exit 1; }
        tail -n 8 "$out/$b-$i.log" | grep -E 'Passed|Failed|Not supported' || true
      done
    done
    python3 -I - "$out" <<'EOF'
import glob, os, re, sys
out = sys.argv[1]
res = {"base": {}, "new": {}}
for b in res:
    for f in sorted(glob.glob(os.path.join(out, f"{b}-*.qpa"))):
        text = open(f, errors="replace").read()
        for m in re.finditer(r"#beginTestCaseResult (\S+)\n(.*?)(?:#endTestCaseResult|#terminateTestCaseResult ([^\n]*))", text, re.S):
            st = re.search(r'StatusCode="([^"]+)"', m.group(2))
            res[b][m.group(1)] = st.group(1) if st and not m.group(3) else f"Crash({m.group(3) or 'no result'})"
cases = sorted(set(res["base"]) | set(res["new"]))
with open(os.path.join(out, "results.tsv"), "w") as f:
    for c in cases:
        f.write(f"{c}\t{res['base'].get(c, 'Missing')}\t{res['new'].get(c, 'Missing')}\n")
reg = [c for c in cases if res["base"].get(c) == "Pass" and res["new"].get(c) != "Pass"]
fixed = [c for c in cases if res["new"].get(c) == "Pass" and res["base"].get(c) != "Pass"]
def count(b, s): return sum(1 for v in res[b].values() if v == s)
lines = [f"dEQP-VK: {len(cases)} cases.", "",
         "| build | Pass | Fail | NotSupported | other |", "|---|---|---|---|---|"]
for b in ("base", "new"):
    p, fl, ns = count(b, "Pass"), count(b, "Fail"), count(b, "NotSupported")
    lines.append(f"| {b} | {p} | {fl} | {ns} | {len(res[b]) - p - fl - ns} |")
lines += ["", f"Passing on base, not on new: {len(reg)}. Passing on new, not on base: {len(fixed)}."]
lines += [f"- {c}: {res['base'].get(c)} -> {res['new'].get(c, 'Missing')}" for c in reg[:50]]
open(os.path.join(out, "summary.md"), "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
if not cases or count("new", "Pass") == 0:
    sys.exit("no dEQP case passed: the run itself is broken")
sys.exit(1 if reg else 0)
EOF
    ;;
  *)
    sed -n '2,12p' "$0" >&2
    exit 2
    ;;
esac
