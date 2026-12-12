#!/usr/bin/env python3
"""Compare builds of libgfxstream_backend.so by what they cost a guest's Vulkan calls.

    simee/bench/bench.py --stack DIR --out DIR [--against NAME] NAME=LIBDIR...

Each run starts a fresh kumquat server on one build and has vkbench drive it through Mesa's
gfxstream guest driver: the guest encoder, the ring and the host decoder are the ones a virtual
machine uses, without the machine. The host driver is lavapipe, either as it is or (`null`) under a
layer that drops its work and leaves the renderer's.

The first NAME is the baseline. It also runs a second time in every round, as `A/A`: that is what
two identical libraries measure as here, so a difference no larger is no difference. Arms take turns
inside a round, in an order that changes each round. --against repeats the comparison with another
arm as the reference, for the arms after it. Results go to DIR/results.json and DIR/summary.md.

The client has one processor core and the server's threads the cores after it, two at most, with
every core's other hardware threads left idle: two busy threads of one core slow each other down by
amounts that change from run to run.
"""

import argparse
import glob
import json
import os
import random
import select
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


def cores():
    """The first processor of every core this process may use."""
    usable, found = os.sched_getaffinity(0), {}
    for cpu in sorted(usable):
        with open(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list") as siblings:
            found.setdefault(siblings.read().strip(), cpu)
    if len(found) < 2:
        sys.exit(f"bench: the client and the server need a core each, found {found}")
    return found


def pinned(cpus, command):
    return ["taskset", "-c", ",".join(map(str, cpus)), *command]


def client_cpus():
    return list(cores().values())[:1]


def server_cpus():
    return list(cores().values())[1:3]


def tail(path):
    return "".join(open(path, errors="replace").readlines()[-60:])


class Server:
    """A kumquat server running one build, ready for a client. `wrap` is a command to start it under."""

    def __init__(self, args, libdir, host, log, extra_env=None, wrap=()):
        env = dict(os.environ, LD_LIBRARY_PATH=libdir, VK_DRIVER_FILES=lavapipe(), LP_NUM_THREADS="1")
        if host == "null":
            env.update(VK_LAYER_PATH=os.path.join(args.stack, "layer"), VK_INSTANCE_LAYERS="VK_LAYER_SIMEE_null")
        env.update(extra_env or {})
        ready, wake = os.pipe()
        command = [os.path.join(args.stack, "kumquat"), "--capset-names=gfxstream-vulkan",
                   f"--gpu-socket-path={SOCKET}", f"--pipe-descriptor={wake}"]
        with open(log, "ab") as out:
            self.process = subprocess.Popen([*wrap, *pinned(server_cpus(), command)], env=env, stdout=out,
                                            stderr=out, stdin=subprocess.DEVNULL, pass_fds=(wake,))
        os.close(wake)
        readable, _, _ = select.select([ready], [], [], 60)
        started = bool(readable) and len(os.read(ready, 8)) == 8
        os.close(ready)
        if not started:
            self.stop()
            raise RuntimeError(f"the server did not start on {libdir}\n{tail(log)}")
        if not wrap:
            with open(f"/proc/{self.process.pid}/maps") as maps:
                loaded = os.path.realpath(os.path.join(libdir, "libgfxstream_backend.so")) in maps.read()
            if not loaded:
                self.stop()
                raise RuntimeError(f"the server did not load the library in {libdir}")

    def stop(self):
        """SIGTERM: perf ends its recording on it, and an instrumented library writes its profile."""
        self.process.terminate()
        try:
            return self.process.wait(60)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise RuntimeError("the server did not stop") from None


def run(args, libdir, host, label, seconds, workloads=WORKLOADS, control=None, **server_options):
    """One fresh server and client. Returns {workload: [wall, server, client, units]}, the frame's hash."""
    log = os.path.join(args.out, f"server-{host}.log")
    with open(log, "a") as out:
        out.write(f"== {label}\n")
    server = Server(args, libdir, host, log, **server_options)
    try:
        env = dict(os.environ, VIRTGPU_KUMQUAT="1", LP_NUM_THREADS="1")
        # The guest driver maps host memory through the host's own driver. It clears VK_DRIVER_FILES
        # first; the older name stays.
        env["VK_ICD_FILENAMES"] = lavapipe()
        if control:
            env["VKBENCH_CONTROL"] = control
        pid = "0" if server_options.get("wrap") else str(server.process.pid)
        command = [os.path.join(args.stack, "vkbench"), os.path.join(args.stack, "libvulkan_gfxstream.so"),
                   pid, str(seconds), *workloads]
        try:
            client = subprocess.run(pinned(client_cpus(), command), env=env, capture_output=True, text=True,
                                    timeout=120 + 10 * seconds)
        except subprocess.TimeoutExpired as e:
            raise RuntimeError(f"{label}: the client hung after\n{e.stdout}\n{e.stderr}\n-- server\n{tail(log)}")
        if client.returncode or server.process.poll() is not None:
            raise RuntimeError(f"{label}: client exit {client.returncode}, server exit {server.process.poll()}\n"
                               f"{client.stdout}{client.stderr}\n-- server\n{tail(log)}")
    finally:
        server.stop()
    results, frame = {}, None
    for line in client.stdout.splitlines():
        name, *values = line.split()
        if name == "frame":
            frame = values[0]
        else:
            results[name] = [float(v) for v in values]
    if set(results) != set(workloads):
        raise RuntimeError(f"{label}: unexpected output\n{client.stdout}")
    return results, frame


LOAD = """
import ctypes, os, sys, time
t = time.perf_counter_ns()
ctypes.CDLL(sys.argv[1], mode=os.RTLD_NOW)
print(time.perf_counter_ns() - t)
"""


def load_time(libdir):
    """Milliseconds to dlopen the library in a fresh process, its files already cached."""
    command = [sys.executable, "-I", "-c", LOAD, os.path.join(libdir, "libgfxstream_backend.so")]
    return int(subprocess.check_output(pinned(client_cpus(), command))) / 1e6


def ratio(samples, base):
    """The median of the per-round ratios and its bootstrapped 95% confidence interval."""
    ratios = [a / b for a, b in zip(samples, base)]
    rng = random.Random(1)
    medians = sorted(statistics.median(rng.choices(ratios, k=len(ratios))) for _ in range(4000))
    return statistics.median(ratios), medians[100], medians[3899]


def geomean(values):
    return statistics.geometric_mean([max(v, 1e-9) for v in values])


def series(samples, host, arm, workload, metric):
    runs = samples[host][arm]
    if workload == "all":
        return [geomean([r[w][metric] for w in WORKLOADS]) for r in runs]
    return [r[workload][metric] for r in runs]


def compare(samples, reference, arms):
    """Markdown and data for `arms` against `reference`, per host driver, metric and workload."""
    md, table = [], {}
    names = list(samples[HOSTS[0]])
    for host in HOSTS:
        for m, metric in enumerate(METRICS[:2]):
            md += [f"#### {metric}, host driver: {host} ({len(samples[host][reference])} rounds)", "",
                   f"| workload | `{reference}` (ns, median ± IQR/2) | " + " | ".join(f"`{a}`" for a in arms) + " |",
                   "|---" * (len(arms) + 2) + "|"]
            for workload in (*WORKLOADS, "all"):
                base = series(samples, host, reference, workload, m)
                q = statistics.quantiles(base, n=4)
                # The same for every comparison: what two runs of the first arm differ by.
                _, low, high = ratio(series(samples, host, SAME, workload, m),
                                     series(samples, host, names[0], workload, m))
                floor = max(abs(low - 1), abs(high - 1))
                row = []
                for arm in arms:
                    mid, low, high = ratio(series(samples, host, arm, workload, m), base)
                    real = arm != SAME and (low > 1 or high < 1) and abs(mid - 1) > floor
                    text = f"{100 * (mid - 1):+.1f}% [{100 * (low - 1):+.1f}, {100 * (high - 1):+.1f}]"
                    row.append(f"**{text}**" if real else text)
                    table[f"{host}/{metric}/{workload}/{arm}"] = {
                        "ratio": mid, "low": low, "high": high, "floor": floor, "real": real}
                label = "**all** (geometric mean)" if workload == "all" else workload
                md.append(f"| {label} | {statistics.median(base):,.0f} ± {(q[2] - q[0]) / 2:,.0f} | "
                          + " | ".join(row) + " |")
            md.append("")
    return md, table


def summarize(args, arms, samples, loads):
    md = [f"## Renderer benchmark ({os.uname().machine})", "",
          f"Interleaved rounds, {args.seconds} s a workload. Client on processor {client_cpus()}, server on "
          f"{server_cpus()}; cores: {' / '.join(cores())}. Each cell is the median change from the reference "
          f"(negative is faster), with its 95% interval. `{SAME}` is `{arms[0]}` against itself. **Bold**: the "
          "interval leaves zero out and the change is larger than anything the A/A interval reaches.", ""]
    tables = {}
    references = [arms[0]] + ([args.against] if args.against else [])
    for reference in references:
        md += [f"### Against `{reference}`", ""]
        lines, tables[reference] = compare(samples, reference, arms[arms.index(reference) + 1:])
        md += lines
    md += ["### Loading the library", "", "| arm | dlopen ms (median) | min | max |", "|---|---|---|---|"]
    md += [f"| `{a}` | {statistics.median(v):.2f} | {min(v):.2f} | {max(v):.2f} |" for a, v in loads.items()]
    md.append("")
    return "\n".join(md) + "\n", tables


def arguments(description):
    """What every script that runs the stack takes."""
    parser = argparse.ArgumentParser(description=description, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stack", required=True, type=os.path.abspath, help="what stack.sh built")
    parser.add_argument("--out", required=True, type=os.path.abspath, help="where results go")
    return parser


def main():
    parser = arguments(__doc__)
    parser.add_argument("--null-rounds", type=int, default=40)
    parser.add_argument("--lavapipe-rounds", type=int, default=16)
    parser.add_argument("--seconds", type=float, default=0.6)
    parser.add_argument("--against", metavar="NAME")
    parser.add_argument("arms", nargs="+", metavar="NAME=LIBDIR")
    args = parser.parse_args()
    rounds = {"null": args.null_rounds, "lavapipe": args.lavapipe_rounds}
    if min(rounds.values()) < 5:
        sys.exit("bench: fewer than 5 rounds say nothing")
    given = [a.split("=", 1) for a in args.arms]
    libs = {given[0][0]: os.path.abspath(given[0][1]), SAME: os.path.abspath(given[0][1])}
    libs.update((name, os.path.abspath(path)) for name, path in given[1:])
    arms = list(libs)
    if args.against and args.against not in arms[:-1]:
        sys.exit(f"bench: no arm after {args.against}")
    os.makedirs(args.out, exist_ok=True)

    samples = {host: {arm: [] for arm in arms} for host in HOSTS}
    frames = {}
    total = max(rounds.values())
    for step in range(total):
        for host in HOSTS:
            index = step * rounds[host] // total  # spreads the host with fewer rounds over the whole time
            if len(samples[host][arms[0]]) > index:
                continue
            order = arms[index % len(arms):] + arms[:index % len(arms)]
            if index // len(arms) % 2:
                order.reverse()
            for arm in order:
                results, frame = run(args, libs[arm], host, f"round {index} {host} {arm}", args.seconds)
                samples[host][arm].append(results)
                if host == "lavapipe":
                    frames.setdefault(frame, set()).add(arm)
        print(f"bench: step {step + 1} of {total}", file=sys.stderr, flush=True)
    if len(frames) != 1:
        sys.exit(f"bench: the arms render different frames: {frames}")

    loads = {arm: [] for arm in arms}
    for index in range(20):
        for arm in arms if index % 2 else reversed(arms):
            loads[arm].append(load_time(libs[arm]))

    summary, tables = summarize(args, arms, samples, loads)
    summary += f"Every arm rendered the same lavapipe frame ({next(iter(frames))}).\n"
    with open(os.path.join(args.out, "summary.md"), "w") as out:
        out.write(summary)
    with open(os.path.join(args.out, "results.json"), "w") as out:
        json.dump({"metrics": METRICS, "samples": samples, "dlopen_ms": loads, "comparison": tables}, out, indent=1)
    print(summary)


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as error:
        sys.exit(f"bench: {error}")
