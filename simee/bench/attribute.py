#!/usr/bin/env python3
"""Say who the renderer's server spends its CPU time for, one workload and host driver at a time.

    simee/bench/attribute.py --stack DIR --out DIR LIBDIR

Two runs each, neither of them a timing: perf with DWARF call graphs, and libcount.so counting calls
into libc. Time in libc and the kernel belongs to the library that asked for it: the innermost
caller that is not libc, libstdc++ (counted with libc), the dynamic loader or the kernel. Needs perf, and
libc6-dbg for libc's names. Writes DIR/attribution.md and, per run, DIR/stacks-HOST-WORKLOAD.txt:
every distinct call stack, outermost frame first, and its samples.
"""

import collections
import os
import re
import subprocess
import sys
import tempfile

import bench

FRAME = re.compile(r"^\s+([0-9a-f]+) (.*) \((.*)\)$")
SYSCALL = re.compile(r"^__(?:x64|arm64|se|do)_sys_(\w+)")
FAULT = re.compile(r"page_fault|user_addr_fault|el0_da|mem_abort")
INTERRUPT = re.compile(r"^(asm_)?sysvec_|^el[01]t?_?(64)?_irq|^gic_handle_irq")
ALLOCATION = re.compile(r"alloc|free|^_int_|^sysmalloc|^unlink_chunk|^tcache|^systrim|morecore")
COPY = re.compile(r"mem(cpy|move|set|cmp|chr)")
LOCK = re.compile(r"mutex|rwlock|lll_|pthread_cond|futex|cancel")
OWNERS = (("libgfxstream_backend", "gfxstream"), ("libvulkan_lvp", "lavapipe"), ("libLLVM", "lavapipe"),
          ("libgallium", "lavapipe"), ("libvulkan.so", "Vulkan loader"), ("libnull_layer", "null layer"),
          ("kumquat", "kumquat"), ("libcount", "counter"))
NEUTRAL = ("libc.so", "libstdc++", "libgcc_s", "libm.so", "ld-linux")


def owner(dso):
    """The part of the stack a library belongs to; None for those that only work for others."""
    name = os.path.basename(dso)
    for part, who in OWNERS:
        if part in name:
            return who
    # llvmpipe's shaders run from anonymous memory.
    if "anon" in dso or "JIT" in dso or "memfd" in dso:
        return "lavapipe"
    # The rest in brackets: the kernel and its modules, the vDSO and the unknown.
    return None if dso.startswith("[") or not name or any(part in name for part in NEUTRAL) else name


def in_kernel(dso):
    return dso.startswith("[") and dso not in ("[vdso]", "[unknown]")


def short(symbol):
    """A C++ name without its arguments and namespaces."""
    symbol = re.sub(r"\(anonymous namespace\)::", "", symbol)
    symbol = symbol.split("(")[0] if not symbol.startswith("(") else symbol
    while "<" in symbol and symbol != (cut := re.sub(r"<[^<>]*>", "", symbol)):
        symbol = cut
    symbol = re.sub(r"\b(gfxstream|host|vk|base)::", "", symbol)
    return symbol.strip()[:70] or "?"


def stacks(data):
    """Each sample as its frames, innermost first: (symbol, dso)."""
    command = ["perf", "script", "-i", data, "--no-inline", "-F", "comm,tid,ip,sym,dso"]
    env = dict(os.environ, DEBUGINFOD_URLS="")
    script = subprocess.run(command, env=env, capture_output=True, text=True, errors="replace")
    if script.returncode:
        raise RuntimeError(f"perf script: {script.stderr[-2000:]}")
    frames = []
    for line in [*script.stdout.splitlines(), ""]:
        match = FRAME.match(line)
        if match:
            frames.append((match[2], match[3]))
        elif frames:
            yield frames
            frames = []


def classify(frames):
    """(who asked, where the time went, what it was, the asking functions)."""
    at = next((i for i, (_, dso) in enumerate(frames) if owner(dso)), None)
    inner = frames if at is None else frames[:at]
    who = "nobody found" if at is None else owner(frames[at][1])
    caller = ""
    if at is not None and who in ("gfxstream", "kumquat", "null layer"):
        names = []
        for symbol, dso in frames[at:]:
            if owner(dso) == who and short(symbol) not in names:
                names.append(short(symbol))
        caller = " < ".join(names[:3])
    elif at is not None:
        # Nameless inside lavapipe; name gfxstream's call into it.
        caller = next((f"called by {short(s)}" for s, dso in frames[at:] if owner(dso) == "gfxstream"),
                      "its own thread")
    if not inner:
        return who, "own code", "", caller
    libc = next((s for s, dso in inner if not dso.startswith("[")), "")
    libc = re.sub(r"^_*(?:GI_+)?|_(avx|evex|sse|erms|unaligned|generic|sve|mops|neon|simd|a64fx|thunderx).*$", "", libc)
    if ALLOCATION.search(libc):
        libc = "malloc/free"
    elif match := COPY.search(libc):
        libc = match[0]
    elif LOCK.search(libc):
        libc = "locks"
    if not in_kernel(inner[0][1]):
        return who, "libc", libc, caller
    names = [s for s, dso in inner if in_kernel(dso)]
    if call := next((m[1] for n in names if (m := SYSCALL.match(n))), None):
        what = f"{call} syscall"
    elif any(FAULT.search(n) for n in names):
        return who, "kernel", f"page fault in {libc or 'its code'}", caller
    elif any(INTERRUPT.search(n) for n in names):
        what = "interrupt"
    else:
        what = f"entry or exit of {libc or 'a syscall'}"
    return who, "kernel", what, caller


def table(header, rows):
    return ["| " + " | ".join(header) + " |", "|---" * len(header) + "|",
            *("| " + " | ".join(str(c).replace("|", "\\|") for c in row) + " |" for row in rows), ""]


def control_pipes(directory):
    for name in ("ctl", "ack"):
        os.mkfifo(os.path.join(directory, name))
    return directory


def perf(args, host, workload):
    with tempfile.TemporaryDirectory() as scratch:
        control_pipes(scratch)
        data = os.path.join(scratch, "perf.data")
        wrap = ["perf", "record", "-q", "-e", "cpu-clock", "-F", "999", "--call-graph", "dwarf,16384", "-m", "1024",
                "-D", "-1", "--control", f"fifo:{scratch}/ctl,{scratch}/ack", "-o", data, "--"]
        bench.run(args, args.libdir, host, f"perf {workload}", 2, workloads=(workload,), control=scratch, wrap=wrap)
        samples = list(stacks(data))
    if len(samples) < 200:
        raise RuntimeError(f"only {len(samples)} samples of {workload} on {host}")
    with open(os.path.join(args.out, f"stacks-{host}-{workload}.txt"), "w") as out:
        folded = collections.Counter(
            ";".join(f"{short(s)} [{os.path.basename(d)}]" for s, d in reversed(f)) for f in samples)
        for stack, count in folded.most_common():
            out.write(f"{stack} {count}\n")

    kinds = collections.Counter(classify(f) for f in samples)
    shares, rows = collections.defaultdict(collections.Counter), []
    for (who, where, what, caller), count in kinds.items():
        shares[who][where] += count
    def percent(count):
        return f"{100 * count / len(samples):.1f}%"
    places = ("own code", "libc", "kernel")
    md = [f"### {workload}, host driver: {host}", "", f"{len(samples)} samples.", ""]
    md += table(("who asked", *places, "all"),
                [(who, *(percent(c[p]) for p in places), percent(c.total()))
                 for who, c in sorted(shares.items(), key=lambda x: -x[1].total())])
    for (who, where, what, caller), count in kinds.most_common(400):
        if where != "own code" and count >= 0.01 * len(samples):
            rows.append((percent(count), who, f"{where}: {what}", caller))
    md += ["libc and kernel time, by what asked for it (innermost function first):", ""]
    md += table(("share", "who", "what", "where from"), rows[:25])
    own = collections.Counter(short(f[0][0]) for f in samples if owner(f[0][1]) == "gfxstream")
    md += ["gfxstream's own code: " + ", ".join(f"`{n}` {percent(c)}" for n, c in own.most_common(12)), ""]
    return md


def count(args, host, workload):
    with tempfile.TemporaryDirectory() as scratch:
        control_pipes(scratch)
        results, _ = bench.run(args, args.libdir, host, f"count {workload}", 0.5, workloads=(workload,),
                               control=scratch, extra_env={"LD_PRELOAD": os.path.join(args.stack, "libcount.so"),
                                                           "COUNT_DIR": scratch})
        with open(os.path.join(scratch, "sites")) as sites:
            lines = [line.split(None, 4) for line in sites.read().splitlines()]
    units = results[workload][3]
    totals, named = collections.defaultdict(lambda: [0, 0]), []
    for function, calls, size, offset, path in lines:
        who = owner(path) or os.path.basename(path)
        totals[who, function][0] += int(calls)
        totals[who, function][1] += int(size)
        named.append((int(calls), int(size), function, who, offset, path))
    def row(calls, size):
        return f"{calls / units:,.3f}", f"{size / calls:,.0f}" if size else "", f"{size / units:,.0f}" if size else ""
    md = [f"Calls into libc per unit of work ({units:,.0f} units):", ""]
    md += table(("who", "function", "calls", "bytes a call", "bytes a unit"),
                [(who, f, *row(*t)) for (who, f), t in sorted(totals.items(), key=lambda x: -x[1][0])
                 if t[0] / units >= 0.005][:24])
    named = [n for n in named if n[3] in ("gfxstream", "kumquat")]
    top = sorted(named, reverse=True)[:12] + sorted(named, key=lambda n: -n[1])[:6]
    rows = []
    for calls, size, function, who, offset, path in dict.fromkeys(top):
        # The call is just before the address it returns to.
        symbol = subprocess.run(["addr2line", "-f", "-C", "-e", path, hex(int(offset, 16) - 1)],
                                capture_output=True, text=True).stdout.splitlines()
        rows.append((who, short(symbol[0]) if symbol else "?", function, *row(calls, size)))
    md += ["Their busiest callers and largest movers of bytes in gfxstream and kumquat:", ""]
    md += table(("who", "caller", "function", "calls", "bytes a call", "bytes a unit"), rows)
    return md


def main():
    parser = bench.arguments(__doc__)
    parser.add_argument("libdir", type=os.path.abspath)
    args = parser.parse_args()
    os.makedirs(args.out, exist_ok=True)
    md, failed = [f"## Where the server's CPU time goes ({os.uname().machine})", ""], []
    for host in bench.HOSTS:
        for workload in bench.WORKLOADS:
            for step in perf, count:
                try:
                    md += step(args, host, workload)
                except (RuntimeError, OSError, subprocess.SubprocessError) as e:
                    failed.append(f"{step.__name__} {host} {workload}")
                    print(f"attribute: {failed[-1]}: {e}", file=sys.stderr, flush=True)
            with open(os.path.join(args.out, "attribution.md"), "w") as out:
                out.write("\n".join(md) + "\n")
    print("\n".join(md))
    if failed:
        sys.exit(f"attribute: failed: {', '.join(failed)}")


if __name__ == "__main__":
    main()
