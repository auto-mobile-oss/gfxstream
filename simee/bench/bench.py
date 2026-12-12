#!/usr/bin/env python3
"""Compare builds of libgfxstream_backend.so by what they cost a guest's Vulkan calls.

    simee/bench/bench.py --stack DIR --out DIR NAME=LIBDIR...

Each run starts a fresh kumquat server on one build and has vkbench drive it through Mesa's
gfxstream guest driver: the guest encoder, the ring and the host decoder are the ones a virtual
machine uses, without the machine. The host driver is lavapipe, either as it is or (`null`) under a
layer that drops its work and leaves the renderer's.

The first NAME is the baseline. It also runs a second time in every round, as `A/A`: that is what
two identical libraries measure as here, so a difference no larger is no difference. Arms take turns
inside a round, in an order that changes each round. Results go to DIR/results.json and
DIR/summary.md.

The client has one processor, the first. --placement says where the server's threads go, of which
more than one can be busy: one decodes and, while it waits for the guest, polls with sched_yield.

    one     one processor, on a core of its own. The threads take turns on it, so a thread that
            polls takes time from one that has work, and a change in how long either runs also
            changes who waits for whom.
    two     two processors: both hardware threads of that core, or, where a core has one, two cores.
    shared  two processors: the other hardware thread of the client's core and one of the next core.
            Pinning to CPUs 2 and 3 does that where the cores are 0,2 and 1,3, as on GitHub's Intel
            Xeon 6975P-C.

A simee virtual machine does not pin its renderer, so a thread with work finds a processor while
another is busy, and the guest's processor is usually on another core. `two` is the closest to that,
and the default. It is kinder than `one` to polling, and harsher than simee on a machine with idle
cores: two busy hardware threads of one core slow each other down, by amounts that change from run
to run.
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
METRICS = ("wall", "server CPU", "client CPU", "server voluntary switches", "server involuntary switches")
PLACEMENTS = ("one", "two", "shared")
SAME = "A/A"


def lavapipe():
    found = glob.glob("/usr/share/vulkan/icd.d/lvp_icd*.json")
    if len(found) != 1:
        sys.exit(f"bench: expected one lavapipe ICD, found {found}")
    return found[0]


def cpu_model():
    described = subprocess.check_output(["lscpu"], text=True, env=dict(os.environ, LC_ALL="C"))
    names = (line.split(":", 1)[1].strip() for line in described.splitlines() if line.startswith("Model name:"))
    return next(names, "unknown processor")


def cores():
    """The processors of every core this process may use: [[0, 1], [2, 3]]."""
    usable, found = os.sched_getaffinity(0), {}
    for cpu in sorted(usable):
        with open(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list") as siblings:
            found.setdefault(siblings.read().strip(), []).append(cpu)
    if len(found) < 2:
        sys.exit(f"bench: the client and the server need a core each, found {found}")
    return list(found.values())


def pinned(cpus, command):
    return ["taskset", "-c", ",".join(map(str, cpus)), *command]


def client_cpus():
    return cores()[0][:1]


def server_cpus(placement):
    first, second, *rest = cores()
    if placement == "one":
        return second[:1]
    if placement == "shared":
        if len(first) < 2:
            sys.exit("bench: --placement shared needs cores with two hardware threads")
        return [first[1], second[0]]
    two = (second + [cpu for core in rest for cpu in core])[:2]
    if len(two) < 2:
        sys.exit("bench: --placement two needs a third core, or cores with two hardware threads")
    return two


def tail(path):
    return "".join(open(path, errors="replace").readlines()[-60:])


class Server:
    """A kumquat server running one build, ready for a client."""

    def __init__(self, args, libdir, host, log):
        env = dict(os.environ, LD_LIBRARY_PATH=libdir, VK_DRIVER_FILES=lavapipe(), LP_NUM_THREADS="1")
        if host == "null":
            env.update(VK_LAYER_PATH=os.path.join(args.stack, "layer"), VK_INSTANCE_LAYERS="VK_LAYER_SIMEE_null")
        ready, wake = os.pipe()
        command = [os.path.join(args.stack, "kumquat"), "--capset-names=gfxstream-vulkan",
                   f"--gpu-socket-path={SOCKET}", f"--pipe-descriptor={wake}"]
        with open(log, "ab") as out:
            self.process = subprocess.Popen(pinned(server_cpus(args.placement), command), env=env, stdout=out, stderr=out,
                                            stdin=subprocess.DEVNULL, pass_fds=(wake,))
        os.close(wake)
        readable, _, _ = select.select([ready], [], [], 60)
        started = bool(readable) and len(os.read(ready, 8)) == 8
        os.close(ready)
        if not started:
            self.stop()
            raise RuntimeError(f"the server did not start on {libdir}\n{tail(log)}")
        with open(f"/proc/{self.process.pid}/maps") as maps:
            loaded = os.path.realpath(os.path.join(libdir, "libgfxstream_backend.so")) in maps.read()
        if not loaded:
            self.stop()
            raise RuntimeError(f"the server did not load the library in {libdir}")

    def stop(self):
        self.process.kill()
        self.process.wait()


def run(args, libdir, host, label):
    """One fresh server and client. Returns {workload: METRICS}, the frame's hash."""
    log = os.path.join(args.out, f"server-{host}.log")
    with open(log, "a") as out:
        out.write(f"== {label}\n")
    server = Server(args, libdir, host, log)
    try:
        env = dict(os.environ, VIRTGPU_KUMQUAT="1", LP_NUM_THREADS="1")
        # The guest driver maps host memory through the host's own driver. It clears VK_DRIVER_FILES
        # first; the older name stays.
        env["VK_ICD_FILENAMES"] = lavapipe()
        command = [os.path.join(args.stack, "vkbench"), os.path.join(args.stack, "libvulkan_gfxstream.so"),
                   str(server.process.pid), str(args.seconds)]
        try:
            client = subprocess.run(pinned(client_cpus(), command), env=env, capture_output=True, text=True,
                                    timeout=120 + 10 * args.seconds)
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
    if set(results) != set(WORKLOADS):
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


def compare(samples, arms):
    """Markdown and data for the arms against the first, per host driver, metric and workload."""
    md, table = [], {}
    first, others = arms[0], arms[1:]
    for host in HOSTS:
        for m, metric in enumerate(METRICS[:2]):
            md += [f"### {metric}, host driver: {host} ({len(samples[host][first])} rounds)", "",
                   f"| workload | `{first}` (ns, median ± IQR/2) | " + " | ".join(f"`{a}`" for a in others) + " |",
                   "|---" * (len(others) + 2) + "|"]
            for workload in (*WORKLOADS, "all"):
                base = series(samples, host, first, workload, m)
                q = statistics.quantiles(base, n=4)
                _, low, high = ratio(series(samples, host, SAME, workload, m), base)
                floor = max(abs(low - 1), abs(high - 1))
                row = []
                for arm in others:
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


def switches(samples, arms):
    """Markdown for the server's context switches, per host driver and workload."""
    md = ["### The server's context switches per 1000 units, voluntary / involuntary", "",
          "Medians. A thread that waits switches voluntarily. One that is preempted, or that polls with sched_yield "
          "and gives way to another, switches involuntarily; sched_yield with nobody to give way to is no switch.", "",
          "| host driver | workload | " + " | ".join(f"`{a}`" for a in arms) + " |", "|---" * (len(arms) + 2) + "|"]
    for host in HOSTS:
        for workload in WORKLOADS:
            cells = [" / ".join(f"{statistics.median(series(samples, host, arm, workload, m)):,.2f}" for m in (3, 4))
                     for arm in arms]
            md.append(f"| {host} | {workload} | " + " | ".join(cells) + " |")
    return md + [""]


def summarize(args, arms, samples, loads):
    md = [f"## {cpu_model()} ({os.uname().machine}), server placement `{args.placement}`: "
          f"{', '.join(f'`{a}`' for a in arms[2:])} against `{arms[0]}`", "",
          f"Interleaved rounds, {args.seconds} s a workload. Client on processor {client_cpus()}, server on "
          f"{server_cpus(args.placement)}; cores: {cores()}. Each cell is the median change from `{arms[0]}` "
          f"(negative is faster), with its 95% interval. `{SAME}` is `{arms[0]}` against itself. **Bold**: the "
          "interval leaves zero out and the change is larger than anything the A/A interval reaches.", ""]
    lines, table = compare(samples, arms)
    md += lines
    md += switches(samples, arms)
    md += ["### Loading the library", "", "| arm | dlopen ms (median) | min | max |", "|---|---|---|---|"]
    md += [f"| `{a}` | {statistics.median(v):.2f} | {min(v):.2f} | {max(v):.2f} |" for a, v in loads.items()]
    md.append("")
    return "\n".join(md) + "\n", table


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stack", required=True, type=os.path.abspath, help="what stack.sh built")
    parser.add_argument("--out", required=True, type=os.path.abspath, help="where results go")
    parser.add_argument("--placement", choices=PLACEMENTS, default="two", help="the server's processors")
    parser.add_argument("--null-rounds", type=int, default=40)
    parser.add_argument("--lavapipe-rounds", type=int, default=16)
    parser.add_argument("--seconds", type=float, default=0.6)
    parser.add_argument("arms", nargs="+", metavar="NAME=LIBDIR")
    args = parser.parse_args()
    rounds = {"null": args.null_rounds, "lavapipe": args.lavapipe_rounds}
    if min(rounds.values()) < 5:
        sys.exit("bench: fewer than 5 rounds say nothing")
    given = [a.split("=", 1) for a in args.arms]
    libs = {given[0][0]: os.path.abspath(given[0][1]), SAME: os.path.abspath(given[0][1])}
    libs.update((name, os.path.abspath(path)) for name, path in given[1:])
    arms = list(libs)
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
                results, frame = run(args, libs[arm], host, f"round {index} {host} {arm}")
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

    summary, table = summarize(args, arms, samples, loads)
    summary += f"Every arm rendered the same lavapipe frame ({next(iter(frames))}).\n"
    with open(os.path.join(args.out, "summary.md"), "w") as out:
        out.write(summary)
    with open(os.path.join(args.out, "results.json"), "w") as out:
        json.dump({"cpu": cpu_model(), "placement": args.placement, "server cpus": server_cpus(args.placement),
                   "cores": cores(), "metrics": METRICS, "samples": samples, "dlopen_ms": loads, "comparison": table}, out, indent=1)
    print(summary)


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as error:
        sys.exit(f"bench: {error}")
