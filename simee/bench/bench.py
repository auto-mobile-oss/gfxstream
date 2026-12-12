#!/usr/bin/env python3
"""Compare builds of libgfxstream_backend.so by what they cost a guest's Vulkan calls.

    simee/bench/bench.py --stack DIR --out DIR [--rounds N] [--seconds S] NAME=LIBDIR...

Each run starts a fresh kumquat server on one build and has vkbench drive it through Mesa's
gfxstream guest driver: the guest encoder, the ring and the host decoder are the ones a virtual
machine uses, without the machine. The host driver is lavapipe, either as it is or (`null`) under a
layer that drops its work and leaves the renderer's.

The first NAME is the baseline. It also runs a second time in every round, as `A/A`: that is what
two identical libraries measure as here, so a difference no larger is no difference. Arms take turns
inside a round, in an order that changes each round. Results go to DIR/results.json and
DIR/summary.md.
"""

import argparse
import glob
import json
import os
import random
import select
import shutil
import statistics
import subprocess
import sys

SOCKET = "/tmp/kumquat-gpu-0"  # where the guest driver looks
HOSTS = ("null", "lavapipe")
WORKLOADS = ("draw", "descriptor", "object", "pipeline", "upload")
METRICS = ("wall", "server CPU", "client CPU")
SAME = "A/A"


def lavapipe():
    found = glob.glob("/usr/share/vulkan/icd.d/lvp_icd*.json")
    if len(found) != 1:
        sys.exit(f"bench: expected one lavapipe ICD, found {found}")
    return found[0]


class Server:
    """A kumquat server running one build, ready for a client."""

    def __init__(self, args, libdir, host, log):
        env = dict(os.environ, LD_LIBRARY_PATH=libdir, VK_DRIVER_FILES=lavapipe(), LP_NUM_THREADS="1")
        if host == "null":
            env.update(VK_LAYER_PATH=os.path.join(args.stack, "layer"), VK_INSTANCE_LAYERS="VK_LAYER_SIMEE_null")
        self.log = log
        ready, wake = os.pipe()
        command = [os.path.join(args.stack, "kumquat"), "--capset-names=gfxstream-vulkan",
                   f"--gpu-socket-path={SOCKET}", f"--renderer-features={args.features}",
                   f"--pipe-descriptor={wake}"]
        with open(log, "ab") as out:
            self.process = subprocess.Popen(pinned(args.server_cpus, command), env=env, stdout=out, stderr=out,
                                            stdin=subprocess.DEVNULL, pass_fds=(wake,))
        os.close(wake)
        readable, _, _ = select.select([ready], [], [], 60)
        started = bool(readable) and len(os.read(ready, 8)) == 8
        os.close(ready)
        if not started:
            self.stop()
            raise RuntimeError(f"the server did not start on {libdir}\n{tail(log)}")
        maps = open(f"/proc/{self.process.pid}/maps").read()
        if os.path.realpath(os.path.join(libdir, "libgfxstream_backend.so")) not in maps:
            self.stop()
            raise RuntimeError(f"the server did not load the library in {libdir}")

    def stop(self):
        self.process.kill()
        self.process.wait()


def pinned(cpus, command):
    return ["taskset", "-c", cpus, *command] if cpus else command


def tail(path):
    return "".join(open(path, errors="replace").readlines()[-60:])


def run(args, libdir, host, label, seconds, perf=None):
    """One fresh server and client. Returns {workload: [wall, server, client]} and the frame hash."""
    log = os.path.join(args.out, f"server-{host}.log")
    with open(log, "a") as out:
        out.write(f"== {label}\n")
    server = Server(args, libdir, host, log)
    profile = None
    try:
        if perf:
            profile = subprocess.Popen(["perf", "record", "-q", "-e", "cpu-clock", "-F", "1999", "-o", perf,
                                        "-p", str(server.process.pid)])
        env = dict(os.environ, VIRTGPU_KUMQUAT="1", LP_NUM_THREADS="1")
        # The guest driver maps host memory through the host's own driver. It clears VK_DRIVER_FILES
        # first; the older name stays.
        env["VK_ICD_FILENAMES"] = lavapipe()
        command = [os.path.join(args.stack, "vkbench"), os.path.join(args.stack, "libvulkan_gfxstream.so"),
                   str(server.process.pid), str(seconds)]
        try:
            client = subprocess.run(pinned(args.client_cpus, command), env=env, capture_output=True, text=True,
                                    timeout=120 + 10 * seconds)
        except subprocess.TimeoutExpired as e:
            raise RuntimeError(f"{label}: the client hung after\n{e.stdout}\n{e.stderr}\n-- server\n{tail(log)}")
        if client.returncode or server.process.poll() is not None:
            raise RuntimeError(f"{label}: client exit {client.returncode}, server exit {server.process.poll()}\n"
                               f"{client.stdout}{client.stderr}\n-- server\n{tail(log)}")
    finally:
        server.stop()
        if profile:
            profile.wait()
    results, frame = {}, None
    for line in client.stdout.splitlines():
        name, *values = line.split()
        if name == "frame":
            frame = values[0]
        else:
            results[name] = [float(v) for v in values]
    if set(results) != set(WORKLOADS) or frame is None:
        raise RuntimeError(f"{label}: unexpected output\n{client.stdout}")
    return results, frame


LOAD = """
import ctypes, os, sys, time
t = time.perf_counter_ns()
ctypes.CDLL(sys.argv[1], mode=os.RTLD_NOW)
print(time.perf_counter_ns() - t)
"""


def load_time(args, libdir):
    """Milliseconds to dlopen the library in a fresh process, its files already cached."""
    command = [sys.executable, "-I", "-c", LOAD, os.path.join(libdir, "libgfxstream_backend.so")]
    return int(subprocess.check_output(pinned(args.client_cpus, command))) / 1e6


def ratio(samples, base):
    """The median of the per-round ratios and its bootstrapped 95% confidence interval."""
    ratios = [a / b for a, b in zip(samples, base)]
    rng = random.Random(1)
    medians = sorted(statistics.median(rng.choices(ratios, k=len(ratios))) for _ in range(4000))
    return statistics.median(ratios), medians[100], medians[3899]


def geomean(values):
    return statistics.geometric_mean([max(v, 1e-9) for v in values])


def summarize(args, arms, samples, loads, profiles):
    names = [a for a in arms if a != SAME]
    base = names[0]
    md = [f"## Renderer benchmark ({os.uname().machine})", "",
          f"{args.rounds} interleaved rounds, {args.seconds} s a workload, features `{args.features or 'default'}`. Each cell is the median change from "
          f"`{base}` (negative is faster), with its 95% interval. `{SAME}` is `{base}` against itself. "
          "**Bold**: the interval leaves zero out and the change is larger than anything the A/A interval reaches.",
          ""]
    table = {}
    for host in HOSTS:
        for m, metric in enumerate(METRICS[:2]):
            md += [f"### {metric}, host driver: {host}", "",
                   "| workload | " + " | ".join([f"`{base}` (ns, median ± IQR/2)", *(f"`{a}`" for a in arms[1:])]) + " |",
                   "|---" * (len(arms) + 1) + "|"]
            for workload in (*WORKLOADS, "all"):
                def series(arm):
                    runs = samples[host][arm]
                    if workload == "all":
                        return [geomean([r[w][m] for w in WORKLOADS]) for r in runs]
                    return [r[workload][m] for r in runs]
                reference = series(base)
                q = statistics.quantiles(reference, n=4)
                spread = f"{statistics.median(reference):,.0f} ± {(q[2] - q[0]) / 2:,.0f}"
                cells = {a: ratio(series(a), reference) for a in arms[1:]}
                _, low, high = cells[SAME]
                floor = max(abs(low - 1), abs(high - 1))
                row = []
                for arm in arms[1:]:
                    mid, low, high = cells[arm]
                    real = arm != SAME and (low > 1 or high < 1) and abs(mid - 1) > floor
                    text = f"{100 * (mid - 1):+.1f}% [{100 * (low - 1):+.1f}, {100 * (high - 1):+.1f}]"
                    row.append(f"**{text}**" if real else text)
                    table[f"{host}/{metric}/{workload}/{arm}"] = {
                        "ratio": mid, "low": low, "high": high, "floor": floor, "real": real}
                label = "**all** (geometric mean)" if workload == "all" else workload
                md.append(f"| {label} | {spread} | " + " | ".join(row) + " |")
            md.append("")
    md += ["### Loading the library", "", "| arm | dlopen ms (median) | min | max |", "|---|---|---|---|"]
    md += [f"| `{a}` | {statistics.median(v):.2f} | {min(v):.2f} | {max(v):.2f} |" for a, v in loads.items()]
    md.append("")
    for host, text in profiles.items():
        md += [f"### Where the server's CPU time goes: `{base}`, host driver {host}", "", "```", text.strip(), "```", ""]
    return "\n".join(md) + "\n", table


def profile(args, libdir):
    """The share of the server's CPU time each library takes; what no build of ours can change."""
    shares = {}
    for host in HOSTS:
        data = os.path.join(args.out, f"perf-{host}.data")
        try:
            run(args, libdir, host, f"perf {host}", args.seconds, perf=data)
            report = ["perf", "report", "-i", data, "--stdio", "-q", "--percent-limit", "0.5", "--sort"]
            shares[host] = subprocess.check_output([*report, "dso"], text=True, stderr=subprocess.DEVNULL)
            with open(os.path.join(args.out, f"perf-{host}.txt"), "w") as out:
                subprocess.run([*report, "dso,symbol"], stdout=out, stderr=subprocess.DEVNULL, check=True)
        except (RuntimeError, OSError, subprocess.SubprocessError) as e:
            print(f"bench: no profile for {host}: {e}", file=sys.stderr)
        finally:
            if os.path.exists(data):
                os.remove(data)
    return shares


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stack", required=True, type=os.path.abspath)
    parser.add_argument("--out", required=True, type=os.path.abspath)
    parser.add_argument("--rounds", type=int, default=10)
    parser.add_argument("--seconds", type=float, default=0.6)
    parser.add_argument("--client-cpus", default="", help="taskset list for the client")
    parser.add_argument("--server-cpus", default="", help="taskset list for the server")
    parser.add_argument("arms", nargs="+", metavar="NAME=LIBDIR")
    args = parser.parse_args()
    if args.rounds < 5:
        sys.exit("bench: fewer than 5 rounds say nothing")
    given = [a.split("=", 1) for a in args.arms]
    libs = {given[0][0]: os.path.abspath(given[0][1]), SAME: os.path.abspath(given[0][1])}
    libs.update((name, os.path.abspath(path)) for name, path in given[1:])
    arms = list(libs)
    os.makedirs(args.out, exist_ok=True)

    # Host memory reaches the guest as file descriptors lavapipe exports, or, if this lavapipe can't,
    # as shared memory the renderer makes itself.
    for args.features in ("", "SystemBlob:enabled"):
        try:
            for host in HOSTS:
                run(args, libs[arms[0]], host, f"check {host}", 0.1)
            break
        except RuntimeError as e:
            print(f"bench: features '{args.features}' don't work here: {e}", file=sys.stderr, flush=True)
    else:
        sys.exit("bench: the stack does not run")
    print(f"bench: running with features '{args.features}'", file=sys.stderr, flush=True)

    samples = {host: {arm: [] for arm in arms} for host in HOSTS}
    frames = {}
    for index in range(args.rounds):
        for host in HOSTS:
            order = arms[index % len(arms):] + arms[:index % len(arms)]
            if index % 2:
                order.reverse()
            for arm in order:
                results, frame = run(args, libs[arm], host, f"round {index} {host} {arm}", args.seconds)
                samples[host][arm].append(results)
                if host == "lavapipe":
                    frames.setdefault(frame, set()).add(arm)
        print(f"bench: round {index + 1} of {args.rounds}", file=sys.stderr, flush=True)
    if len(frames) != 1:
        sys.exit(f"bench: the arms render different frames: {frames}")

    loads = {arm: [] for arm in arms}
    for index in range(20):
        for arm in arms if index % 2 else reversed(arms):
            loads[arm].append(load_time(args, libs[arm]))

    profiles = profile(args, libs[arms[0]]) if shutil.which("perf") else {}
    summary, table = summarize(args, arms, samples, loads, profiles)
    summary += f"Every arm rendered the same lavapipe frame ({next(iter(frames))}).\n"
    with open(os.path.join(args.out, "summary.md"), "w") as out:
        out.write(summary)
    with open(os.path.join(args.out, "results.json"), "w") as out:
        json.dump({"metrics": METRICS, "samples": samples, "dlopen_ms": loads, "comparison": table}, out, indent=1)
    print(summary)


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as error:
        sys.exit(f"bench: {error}")
