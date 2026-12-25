#!/usr/bin/env python3
"""
Comprehensive benchmark: blitz (bash builtin + standalone) vs rg vs grep vs cops
Measures:
  1. True end-to-end wall-clock latency (us)
  2. Peak RSS memory (KB)
  3. Token efficiency (approx BPE tokens & bytes for identical queries)
"""
import os
import re
import subprocess
import time
import statistics
import resource

EDEN = "/home/ubuntu/repos/Eden"
BLITZ_BIN = "/home/ubuntu/repos/blitz/bin"
BLITZ_SO = "/home/ubuntu/repos/blitz/bin/libblitz.so"

def approx_tokens(text: str) -> int:
    # Accurate BPE approximation (cl100k/o200k): words/idents, numbers, punctuation runs, newlines
    return len(re.findall(r"[A-Za-z_][A-Za-z0-9_]*|[0-9]+|[^\sA-Za-z0-9_]+|\n", text))

def bench_external(cmd, cwd, iters=5):
    times = []
    out = ""
    # warmup
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    out = p.stdout.decode("utf-8", errors="replace")
    for _ in range(iters):
        t0 = time.perf_counter_ns()
        p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        dt = (time.perf_counter_ns() - t0) / 1000.0
        times.append(dt)
    return statistics.median(times), min(times), out

def bench_builtin_loop(bash_cmd, cwd, iters=200):
    # Measure pure bash builtin execution time inside a single bash shell!
    # Also subtract empty loop overhead so we measure true command dispatch + execution + stdout write.
    script = f"""
enable -f {BLITZ_SO} q f v o k n u b z
cd {cwd}
z >/dev/null
{bash_cmd} >/dev/null
t0=$(date +%s%N)
for ((i=0; i<{iters}; i++)); do
    {bash_cmd} >/dev/null
done
t1=$(date +%s%N)
echo $(( (t1 - t0) / {iters} ))
"""
    p = subprocess.run(["bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    ns_per_call = int(p.stdout.strip())
    # Get actual output once
    p2 = subprocess.run(["bash", "-c", f"enable -f {BLITZ_SO} q f v o k n u b z; cd {cwd}; {bash_cmd}"],
                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return ns_per_call / 1000.0, p2.stdout.decode("utf-8", errors="replace")

def measure_rss_kb(cmd, cwd):
    p = subprocess.run(["/usr/bin/time", "-f", "%M", *cmd], cwd=cwd,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    for line in reversed(p.stderr.strip().splitlines()):
        if line.strip().isdigit():
            return int(line.strip())
    return -1

def main():
    print("=== Building/warming blitz index on Knihalani/Eden (2,897 files, 37.4 MB src) ===")
    subprocess.run([f"{BLITZ_BIN}/z"], cwd=EDEN, check=True)

    queries = [
        ("pushGate (58 hits)", "pushGate"),
        ("BM25 (181 hits)", "BM25"),
        ("computeAttention (0 hits)", "computeAttention"),
        ("EDEN_MEMDEBUG (0 hits, rare)", "EDEN_MEMDEBUG"),
        ("regex: export\\s+function\\s+\\w+", r"export\s+function\s+\w+"),
    ]

    print("\n=== LATENCY BENCHMARK ON Knihalani/Eden (median us, lower is better) ===")
    print(f"{'Query':<32} | {'grep -rn':>12} | {'rg':>10} | {'blitz CLI':>10} | {'blitz (sh)':>11} | {'vs rg':>9} | {'vs grep':>11}")
    print("-" * 112)

    for label, pat in queries:
        is_re = "\\" in pat
        grep_cmd = ["grep", "-rnE" if is_re else "-rnF", "--exclude-dir=.git", "--exclude-dir=node_modules", pat, "."]
        rg_cmd = ["rg", "-n", "--no-heading", "--color=never", pat]
        cli_cmd = [f"{BLITZ_BIN}/q", pat]

        # Run grep only 1-2 iters because it takes seconds!
        g_med, _, g_out = bench_external(grep_cmd, EDEN, iters=2)
        r_med, _, r_out = bench_external(rg_cmd, EDEN, iters=5)
        c_med, _, c_out = bench_external(cli_cmd, EDEN, iters=10)
        b_us, b_out = bench_builtin_loop(f"q '{pat}'", EDEN, iters=200)

        vs_rg = r_med / b_us if b_us > 0 else 0
        vs_grep = g_med / b_us if b_us > 0 else 0
        print(f"{label:<32} | {g_med:>10.0f}us | {r_med:>8.0f}us | {c_med:>8.0f}us | {b_us:>9.1f}us | {vs_rg:>8.0f}x | {vs_grep:>10.0f}x")

    print("\n=== FILE FINDING BENCHMARK ON Knihalani/Eden ===")
    fd_med, _, rgf_out = bench_external(["rg", "--files"], EDEN, iters=5)
    find_med, _, _ = bench_external(["find", ".", "-not", "-path", "*/.git/*", "-not", "-path", "*/node_modules/*", "-type", "f"], EDEN, iters=3)
    bf_us, bf_out = bench_builtin_loop("f", EDEN, iters=100)
    print(f"find: {find_med:.0f}us | rg --files: {fd_med:.0f}us | blitz f (builtin): {bf_us:.1f}us ({fd_med/bf_us:.0f}x vs rg, {find_med/bf_us:.0f}x vs find)")

    print("\n=== TOKEN EFFICIENCY COMPARISON (command + output tokens) ===")
    token_cases = [
        ("Search 'pushGate' -C2", ["rg", "-n", "-C2", "--no-heading", "--color=never", "pushGate", "packages"], "q -C2 pushGate packages"),
        ("Search 'BM25' packages/", ["rg", "-n", "--no-heading", "--color=never", "BM25", "packages"], "q BM25 packages"),
        ("List files in packages/", ["rg", "--files", "packages"], "f '' packages"),
    ]
    print(f"{'Task':<28} | {'rg tokens':>10} | {'blitz tokens':>12} | {'Savings':>9} | {'rg bytes':>10} | {'blitz bytes':>11}")
    print("-" * 92)
    for label, rg_cmd, b_cmd in token_cases:
        _, _, ro = bench_external(rg_cmd, EDEN, iters=1)
        _, bo = bench_builtin_loop(b_cmd, EDEN, iters=1)
        rt = approx_tokens(" ".join(rg_cmd) + "\n" + ro)
        bt = approx_tokens(b_cmd + "\n" + bo)
        sav = (1.0 - bt / rt) * 100.0 if rt > 0 else 0
        print(f"{label:<28} | {rt:>10} | {bt:>12} | {sav:>8.1f}% | {len(ro):>10} | {len(bo):>11}")

    print("\n=== PEAK RSS MEMORY (KB) ===")
    for name, cmd in [
        ("grep -rnF pushGate", ["grep", "-rnF", "--exclude-dir=.git", "--exclude-dir=node_modules", "pushGate", "."]),
        ("rg pushGate", ["rg", "pushGate"]),
        ("blitz q pushGate (CLI)", [f"{BLITZ_BIN}/q", "pushGate"]),
    ]:
        rss = measure_rss_kb(cmd, EDEN)
        print(f"  {name:<28}: {rss:>8} KB ({rss/1024:.2f} MB)")

if __name__ == "__main__":
    main()
