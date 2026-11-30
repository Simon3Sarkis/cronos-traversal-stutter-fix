"""Summarize a symbolized glidepath_hitches.txt: per hitch, what each thread did.

    python tools\\hitch_summary.py <glidepath_hitches.txt.symbolized.txt> [from_ms]

For each hitch after from_ms (default 60000: after loading), and each thread:
where it spent its time ("self", top entries) and the game functions on its
stack in 15-95% of the samples - the ones that tell this hitch apart from an
ordinary frame (the main loop is on every sample, so it's left out).
"""
import re, sys
from collections import Counter

path = sys.argv[1]
start = float(sys.argv[2]) if len(sys.argv) > 2 else 60000.0
text = open(path, encoding="utf-8", errors="replace").read()

reports = re.split(r"\n(?=HITCH )", text)
for r in reports:
    m = re.match(r"HITCH ([\d.]+) ms at ([\d.]+) ms", r)
    if not m or float(m.group(2)) < start:
        continue
    print(f"\n=== HITCH {m.group(1)} ms at {float(m.group(2)) / 1000:.1f} s")
    for t in re.finditer(r"  (\S[^:\n]*): (\d+) samples\n    self: (.*)\n    stack: (.*)", r):
        name, n = t.group(1), int(t.group(2))
        if not n:
            continue
        def items(s):
            out = []
            for it in s.split(" | "):
                mm = re.match(r"(.*) x(\d+)$", it.strip())
                if mm:
                    out.append((mm.group(1), int(mm.group(2))))
            return out
        self_ = items(t.group(3))
        stack = items(t.group(4))
        busy = [(w, c) for w, c in self_ if not re.search(r"Wait|Delay|Sleep|AlertByThreadId|SignalAndWait", w)]
        waiting = n - sum(c for _, c in busy)
        print(f"  {name}: {n} samples, {100 * waiting // n}% waiting")
        print("    busy in: " + " | ".join(f"{w} {100 * c // n}%" for w, c in busy[:5]))
        mid = [(w, c) for w, c in stack if 0.15 * n <= c <= 0.95 * n and "Shipping!" in w]
        if mid:
            print("    because of: " + " | ".join(f"{w} {100 * c // n}%" for w, c in mid[:8]))
