#!/usr/bin/env python3
"""Make the profiles for a profile-guided build from an instrumented one (GFX_ARM=pgogen).

    simee/bench/train.py --stack DIR --out DIR LIBDIR

DIR/train.profdata comes from vkbench's training workloads alone, which spend their time in other
Vulkan commands than the ones bench.py measures: a gain from it is one the profile was not fitted
to, and the least to expect. DIR/all.profdata adds the measured workloads: the most to expect.
"""

import glob
import os
import shutil
import subprocess

import bench

TRAINING = ("compute", "texture", "indexed", "sync")


def main():
    parser = bench.arguments(__doc__)
    parser.add_argument("libdir", type=os.path.abspath)
    args = parser.parse_args()
    profdata = shutil.which("llvm-profdata-15") or "llvm-profdata"
    raw = os.path.join(args.out, "raw")
    os.makedirs(raw)
    for name, workloads in ("train", TRAINING), ("measured", bench.WORKLOADS):
        for host in bench.HOSTS:
            bench.run(args, args.libdir, host, f"{name} {host}", 1, workloads=workloads,
                      extra_env={"LLVM_PROFILE_FILE": f"{raw}/{name}-{host}.profraw"})
    for name, pattern in ("train", "train-*"), ("measured", "measured-*"), ("all", "*"):
        files = sorted(glob.glob(f"{raw}/{pattern}.profraw"))
        if len(files) != (4 if name == "all" else 2):
            raise RuntimeError(f"the server wrote only {files}")
        subprocess.run([profdata, "merge", "-o", f"{args.out}/{name}.profdata", *files], check=True)
        subprocess.run(["xz", "-9", "-k", "-f", f"{args.out}/{name}.profdata"], check=True)
        sizes = [os.path.getsize(f"{args.out}/{name}.profdata{end}") for end in ("", ".xz")]
        print(f"{name}: {sizes[0]:,} bytes, {sizes[1]:,} with xz", flush=True)
    # How much of the measured runs' time the training set's profile knows about.
    subprocess.run([profdata, "overlap", f"{args.out}/train.profdata", f"{args.out}/measured.profdata"], check=True)
    shutil.rmtree(raw)


if __name__ == "__main__":
    main()
