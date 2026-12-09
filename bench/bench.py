#!/usr/bin/env python3
"""Compare ubus access methods: pyubus, python3-ubus (if installed) and the
`ubus` CLI run as a subprocess (what most Python code on OpenWrt does today).

Reports wall time and CPU time per call. CPU includes child processes, so the
subprocess numbers contain the cost of sh/ubus. --gil also measures how much
another Python thread can run while calls are in flight.

  bench.py system board
  bench.py -n 300 network.device status
  bench.py -s /tmp/ubus.sock bench big '{"n": 30}'
"""

import argparse
import json
import os
import resource
import shutil
import subprocess
import sys
import threading
import time


def cpu_seconds():
    s = resource.getrusage(resource.RUSAGE_SELF)
    c = resource.getrusage(resource.RUSAGE_CHILDREN)
    return s.ru_utime + s.ru_stime + c.ru_utime + c.ru_stime


def measure(fn, n):
    fn()  # warm up (and id lookup)
    wall, cpu = time.perf_counter(), cpu_seconds()
    for _ in range(n):
        fn()
    return (time.perf_counter() - wall) / n, (cpu_seconds() - cpu) / n


def gil_progress(fn, n):
    """Counter increments per second in another thread while calling fn
    (fn=None: main thread just sleeps, the baseline)."""
    count = [0]
    stop = threading.Event()

    def spin():
        while not stop.is_set():
            count[0] += 1

    t = threading.Thread(target=spin)
    t.start()
    start = time.perf_counter()
    if fn is None:
        time.sleep(0.5)
    else:
        for _ in range(n):
            fn()
    elapsed = time.perf_counter() - start
    stop.set()
    t.join()
    return count[0] / elapsed


NATIVE = ("pyubus", "python3-ubus")


def make_backends(args, params):
    backends = {}
    try:
        import pyubus

        conn = pyubus.Connection(args.socket)
        backends["pyubus"] = lambda: conn.call(args.object, args.method, params)
    except Exception as e:  # pragma: no cover
        print(f"pyubus unavailable: {e}", file=sys.stderr)

    if not args.no_python3_ubus:
        try:
            import ubus

            if getattr(ubus, "__name__", "") == "ubus" and hasattr(ubus, "loop") and not hasattr(ubus, "Connection"):
                ubus.connect(args.socket or "/var/run/ubus/ubus.sock")
                backends["python3-ubus"] = lambda: ubus.call(args.object, args.method, params or {})
        except ImportError:
            pass

    cli = shutil.which("ubus")
    if cli:
        cmd = [cli] + (["-s", args.socket] if args.socket else []) + ["call", args.object, args.method]
        if params:
            cmd.append(json.dumps(params))
        backends["subprocess ubus"] = lambda: json.loads(subprocess.run(cmd, capture_output=True, check=True).stdout or b"{}")
        shell = " ".join(f"'{c}'" for c in cmd)
        backends["os.popen (shell)"] = lambda: json.loads(os.popen(shell).read() or "{}")
    return backends


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("object")
    ap.add_argument("method")
    ap.add_argument("params", nargs="?", help="JSON arguments")
    ap.add_argument("-s", "--socket")
    ap.add_argument("-n", type=int, default=1000, help="calls per native backend")
    ap.add_argument("--n-subprocess", type=int, default=100, help="calls per subprocess backend")
    ap.add_argument("--gil", action="store_true", help="also measure other-thread progress")
    ap.add_argument("--no-python3-ubus", action="store_true")
    args = ap.parse_args()
    params = json.loads(args.params) if args.params else None

    backends = make_backends(args, params)
    sample = next(iter(backends.values()))()
    size = len(json.dumps(sample))
    print(f"{args.object} {args.method}: reply ~{size} bytes as JSON\n")
    print(f"{'backend':18} {'calls':>6} {'wall/call':>11} {'CPU/call':>11}" + ("  other-thread progress" if args.gil else ""))

    base = gil_progress(None, 0) if args.gil else None
    for name, fn in backends.items():
        n = args.n if name in NATIVE else args.n_subprocess
        wall, cpu = measure(fn, n)
        line = f"{name:18} {n:6d} {wall * 1e3:9.3f}ms {cpu * 1e3:9.3f}ms"
        if args.gil:
            line += f"  {gil_progress(fn, max(n // 4, 10)) / base * 100:5.0f}%"
        print(line)


if __name__ == "__main__":
    main()
