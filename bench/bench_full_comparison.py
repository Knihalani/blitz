#!/usr/bin/env python3
"""
Full Multi-Tier Benchmark & Frontier Comparison for `blitz` (all 9 Frontiers).
Measures:
  Tier 1: Knihalani/Eden (2,897 files, 565k lines, 37.4 MB) — blitz (MCP, SHM-bus, builtin, CLI) vs rg, grep, find, git, cops
  Tier 2: Cold 200-file repo with .gitignore (zero index) — blitz vs rg, grep, cops
  Tier 3: Large Structured Data & Logs (50k CSV, 50k nested JSONL, 100k access log) — blitz vs jq, python3
  Tier 4: Token Compression Comparison (output bytes & est. tokens)
"""
import json, os, shutil, statistics, subprocess, sys, tempfile, time

BLITZ = os.path.expanduser("~/.local/bin/blitz")
LIBBLITZ = os.path.expanduser("~/.local/lib/blitz/libblitz.so")
EDEN = "/home/ubuntu/repos/Eden"
COPS = "/tmp/cops/cops.py"

def bench_cmd(cmd, cwd, runs=7, warmup=1):
    for _ in range(warmup):
        subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    times = []
    out_bytes = 0
    for _ in range(runs):
        t0 = time.perf_counter_ns()
        r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        t1 = time.perf_counter_ns()
        times.append((t1 - t0) / 1e3)  # us
        out_bytes = len(r.stdout)
    return statistics.median(times), out_bytes

def bench_builtin(cmd_str, cwd, iters=30):
    script = f"""
enable -f {LIBBLITZ} q f v o k n u b z w g j t e
{cmd_str} >/dev/null
python3 -c 'import time; print(time.perf_counter_ns())'
for i in $(seq 1 {iters}); do
  {cmd_str} >/dev/null
done
python3 -c 'import time; print(time.perf_counter_ns())'
"""
    r = subprocess.run(["bash", "-c", script], cwd=cwd, capture_output=True, text=True, check=True)
    lines = [l.strip() for l in r.stdout.splitlines() if l.strip().isdigit()]
    t0, t1 = int(lines[0]), int(lines[1])
    # Measure exact output bytes once
    ro = subprocess.run(["bash", "-c", f"enable -f {LIBBLITZ} q f v o k n u b z w g j t e; {cmd_str}"],
                        cwd=cwd, capture_output=True)
    return (t1 - t0) / 1e3 / iters, len(ro.stdout)

class McpClient:
    def __init__(self, cwd):
        self.p = subprocess.Popen([BLITZ, "--mcp"], cwd=cwd,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.id = 1
        self.rpc("initialize", {})

    def rpc(self, method, params):
        req = json.dumps({"jsonrpc": "2.0", "id": self.id, "method": method, "params": params}) + "\n"
        self.id += 1
        self.p.stdin.write(req.encode())
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        return json.loads(line)

    def bench(self, cmd_str, iters=40):
        # warmup
        res = self.rpc("tools/call", {"name": "blitz", "arguments": {"cmd": cmd_str}})
        txt = res["result"]["content"][0]["text"]
        t0 = time.perf_counter_ns()
        for _ in range(iters):
            self.rpc("tools/call", {"name": "blitz", "arguments": {"cmd": cmd_str}})
        t1 = time.perf_counter_ns()
        return (t1 - t0) / 1e3 / iters, len(txt.encode())

    def close(self):
        self.p.stdin.close()
        self.p.wait()

def fmt_us(us):
    if us < 1000:
        return f"{us:.1f} us"
    return f"{us/1000:.2f} ms"

def main():
    print("=" * 90)
    print("BLITZ FULL MULTI-TIER BENCHMARK & COMPARISON (All 9 Frontiers, PGO build)")
    print("=" * 90)
    doc = subprocess.run([BLITZ, "z", "--doctor"], capture_output=True, text=True).stdout.strip()
    print(f"Doctor: {doc}\n")

    # Warm Eden index once
    subprocess.run([BLITZ, "z"], cwd=EDEN, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    mcp = McpClient(EDEN)

    print("### TIER 1: Medium Real-World Monorepo — Knihalani/Eden (2,897 files, 565k lines, 37.4 MB)")
    print(f"{'Workload':<34} | {'blitz MCP':>10} | {'blitz bltin':>11} | {'rg':>10} | {'grep -rn':>10} | {'cops':>10} | {'vs rg':>8} | {'vs grep':>9}")
    print("-" * 116)

    t1_cases = [
        ("Literal count (pushGate)",
         "q -c pushGate",
         ["rg", "-c", "pushGate"],
         ["grep", "-rn", "-c", "pushGate", "packages"],
         ["python3", COPS, "grep", "pushGate", "--count"]),
        ("Case-insens count (-i pushgate)",
         "q -ic pushgate",
         ["rg", "-ic", "pushgate"],
         ["grep", "-rni", "-c", "pushgate", "packages"],
         ["python3", COPS, "grep", "pushgate", "-i", "--count"]),
        ("JIT Regex (export\\s+fn\\s+\\w{3,8})",
         r"q -c export\s+function\s+\w{3,8}",
         ["rg", "-c", r"export\s+function\s+\w{3,8}"],
         ["grep", "-rnE", "-c", r"export[[:space:]]+function[[:space:]]+[A-Za-z0-9_]{3,8}", "packages"],
         None),
        ("Inner-lit Regex (return.*pushGate)",
         "q -c return.*pushGate",
         ["rg", "-c", "return.*pushGate"],
         ["grep", "-rnE", "-c", "return.*pushGate", "packages"],
         None),
        ("Char-class Regex ([0-9]{4}-[0-9]{2})",
         "q -c [0-9]{4}-[0-9]{2}",
         ["rg", "-c", "[0-9]{4}-[0-9]{2}"],
         ["grep", "-rnE", "-c", "[0-9]{4}-[0-9]{2}", "packages"],
         None),
        ("16-Pat Fat Teddy Secret Scan (q -K)",
         "q -K packages/engine",
         ["rg", "-c", "AKIA|ASIA|ghp_|gho_|ghu_|ghs_|ghr_|sk-ant-|sk-proj-|xoxb-|xoxp-|xoxa-|hf_|AIza|SG\\.|PRIVATE KEY", "packages/engine"],
         ["grep", "-rnE", "-c", "AKIA|ASIA|ghp_|gho_|ghu_|ghs_|ghr_|sk-ant-|sk-proj-|xoxb-|xoxp-|xoxa-|hf_|AIza|PRIVATE KEY", "packages/engine"],
         None),
        ("File Finder (f -d 2 packages)",
         "f -d 2 packages",
         ["find", "packages", "-maxdepth", "2"],
         None,
         ["python3", COPS, "tree", "packages", "--depth", "2"]),
        ("Native Git Status (u vs git)",
         "u",
         ["git", "status", "--porcelain"],
         None,
         None),
    ]

    for name, bcmd, rg_cmd, grep_cmd, cops_cmd in t1_cases:
        m_us, m_b = mcp.bench(bcmd, iters=25 if "0-9" not in bcmd else 5)
        bl_us, _ = bench_builtin(bcmd, EDEN, iters=15 if "0-9" not in bcmd else 3)
        rg_us, _ = bench_cmd(rg_cmd, EDEN, runs=5) if rg_cmd else (None, 0)
        gr_us, _ = bench_cmd(grep_cmd, EDEN, runs=3) if grep_cmd else (None, 0)
        cp_us, _ = bench_cmd(cops_cmd, EDEN, runs=3) if (cops_cmd and os.path.exists(COPS)) else (None, 0)
        vs_rg = f"{rg_us/m_us:.0f}x" if rg_us else "-"
        vs_gr = f"{gr_us/m_us:.0f}x" if gr_us else "-"
        print(f"{name:<34} | {fmt_us(m_us):>10} | {fmt_us(bl_us):>11} | {fmt_us(rg_us) if rg_us else '-':>10} | {fmt_us(gr_us) if gr_us else '-':>10} | {fmt_us(cp_us) if cp_us else '-':>10} | {vs_rg:>8} | {vs_gr:>9}")

    mcp.close()

    # Tier 2: Cold 200-file repo with .gitignore (zero index)
    print("\n### TIER 2: Cold 200-File Repo with .gitignore (Zero Index, Single-Shot CLI)")
    d_cold = tempfile.mkdtemp(prefix="blitz_bench_cold_")
    open(os.path.join(d_cold, ".gitignore"), "w").write("ignored/\n*.tmp\n")
    os.makedirs(os.path.join(d_cold, "src"))
    os.makedirs(os.path.join(d_cold, "ignored"))
    for i in range(200):
        open(os.path.join(d_cold, "src", f"mod_{i}.ts"), "w").write(
            f"export function handler_{i}(x: number) {{ return x + {i}; }}\n" * 40 +
            ("const NEEDLE = 'AKIA1234567890ABCDEF';\n" if i == 42 else "")
        )
    for i in range(100):
        open(os.path.join(d_cold, "ignored", f"ign_{i}.ts"), "w").write("const NEEDLE = 'ignored';\n" * 20)

    print(f"{'Cold Workload':<34} | {'blitz CLI':>10} | {'rg':>10} | {'grep -rn':>10} | {'vs rg':>8} | {'vs grep':>9}")
    print("-" * 92)
    for name, bcmd, rcmd, gcmd in [
        ("Cold literal (NEEDLE)", [BLITZ, "q", "-c", "NEEDLE"], ["rg", "-c", "NEEDLE"], ["grep", "-rn", "-c", "NEEDLE", "src"]),
        ("Cold secret scan (q -K)", [BLITZ, "q", "-K"], ["rg", "-c", "AKIA|ghp_|sk-ant-|hf_|PRIVATE KEY"], ["grep", "-rnE", "-c", "AKIA|ghp_|sk-ant-|hf_|PRIVATE KEY", "src"]),
        ("Cold file finder (f -d 2)", [BLITZ, "f", "-d", "2"], ["find", ".", "-maxdepth", "2"], None),
    ]:
        bu, _ = bench_cmd(bcmd, d_cold, runs=7)
        ru, _ = bench_cmd(rcmd, d_cold, runs=7)
        gu, _ = bench_cmd(gcmd, d_cold, runs=5) if gcmd else (None, 0)
        print(f"{name:<34} | {fmt_us(bu):>10} | {fmt_us(ru):>10} | {fmt_us(gu) if gu else '-':>10} | {ru/bu:>7.2f}x | {(f'{gu/bu:.2f}x' if gu else '-'):>9}")
    shutil.rmtree(d_cold)

    # Tier 3: Structured Data & Logs (50k CSV, 50k JSONL, 100k access log)
    print("\n### TIER 3: Large Structured Data & Logs (50k CSV, 50k Nested JSONL, 100k Access Log)")
    d_data = tempfile.mkdtemp(prefix="blitz_bench_data_")
    csv_p = os.path.join(d_data, "sales.csv")
    with open(csv_p, "w") as f:
        f.write("id,city,amount,ts\n")
        cities = ['"NYC, NY"', '"SF, CA"', '"Austin, TX"', '"London, UK"', '"Tokyo, JP"']
        for i in range(50000):
            f.write(f"{i},{cities[i%5]},{(i%100)+0.5},2025-08-{(i%28)+1:02d}T12:00Z\n")
    jsonl_p = os.path.join(d_data, "events.jsonl")
    with open(jsonl_p, "w") as f:
        cs = ["NYC", "SF", "Austin", "London", "Tokyo"]
        for i in range(50000):
            f.write(f'{{"id":"{i}","user":{{"city":"{cs[i%5]}"}},"meta":{{"amt":{(i%100)+1}}},"ts":"2025-08-{(i%28)+1:02d}"}}\n')
    log_p = os.path.join(d_data, "access.log")
    with open(log_p, "w") as f:
        for i in range(100000):
            if i % 5 == 0:
                f.write(f"2025-08-12T10:01:{i%60:02d}Z ERROR db timeout after {100+(i%50)} ms on 10.0.1.{i%250}\n")
            else:
                f.write(f"2025-08-12T10:00:{i%60:02d}Z GET /api/v1/items from 10.0.2.{i%250} status 200\n")

    print(f"{'Data/Log Workload':<36} | {'blitz':>10} | {'jq / py3':>10} | {'Speedup':>8} | {'blitz out':>10} | {'raw/alt out':>11}")
    print("-" * 100)
    data_cases = [
        ("50k RFC-4180 CSV group-by+sum",
         [BLITZ, "j", "-g", "city", "-S", "amount", csv_p],
         ["python3", "-c", f"import csv,collections; c=collections.Counter(); s=collections.defaultdict(float)\nfor r in csv.DictReader(open('{csv_p}')): c[r['city']]+=1; s[r['city']]+=float(r['amount'])\nfor k,v in c.most_common(): print(k,v,s[k])"]),
        ("50k Nested JSONL dot-path group+sum",
         [BLITZ, "j", "-g", "user.city", "-S", "meta.amt", jsonl_p],
         ["jq", "-s", "group_by(.user.city)|map({k:.[0].user.city,c:length,s:(map(.meta.amt)|add)})", jsonl_p]),
        ("50k JSONL date-range filter",
         [BLITZ, "j", "--date", "ts", "--from", "2025-08-10", "--to", "2025-08-12", jsonl_p],
         ["jq", "-c", 'select(.ts >= "2025-08-10" and .ts <= "2025-08-12")', jsonl_p]),
        ("100k Log Drain Clusterer (n --cluster)",
         [BLITZ, "n", "--cluster", log_p],
         ["python3", "-c", f"import re,collections; c=collections.Counter()\nfor l in open('{log_p}'): c[re.sub(r'[0-9][0-9a-fA-F:.-]*','<N>',l.strip())]+=1\nfor k,v in c.most_common(15): print(v,k)"]),
        ("Streaming v :1-5 on 50k JSONL",
         [BLITZ, "v", f"{jsonl_p}:1-5"],
         ["sed", "-n", "1,5p", jsonl_p]),
    ]
    for name, bcmd, acmd in data_cases:
        bu, bb = bench_cmd(bcmd, d_data, runs=5)
        au, ab = bench_cmd(acmd, d_data, runs=3)
        print(f"{name:<36} | {fmt_us(bu):>10} | {fmt_us(au):>10} | {au/bu:>7.1f}x | {bb:>8} B | {ab:>9} B")
    shutil.rmtree(d_data)

    # Tier 4: Token Compression on blitz repo itself
    print("\n### TIER 4: Agent Token Compression (Output Bytes & Est. Tokens = B/4)")
    blitz_repo = "/home/ubuntu/repos/blitz"
    print(f"{'Task':<38} | {'blitz (B / tok)':>18} | {'std tool (B / tok)':>20} | {'Token Reduction':>15}")
    print("-" * 98)
    tok_cases = [
        ("v --for 'mprotect start_state' vs cat",
         [BLITZ, "v", "--for", "mprotect start_state", "-T", "120", "src/jit.c"],
         ["cat", "src/jit.c"]),
        ("v -s AST skeleton vs cat (cmds_extra.c)",
         [BLITZ, "v", "-s", "src/cmds_extra.c"],
         ["cat", "src/cmds_extra.c"]),
        ("q dir-factored vs rg (FIONREAD)",
         [BLITZ, "q", "FIONREAD", "src"],
         ["rg", "-n", "FIONREAD", "src"]),
        ("f -d 2 dir-factored vs find (Eden)",
         [BLITZ, "f", "-d", "2", "packages"],
         ["find", "packages", "-maxdepth", "2"]),
    ]
    for name, bcmd, scmd in tok_cases:
        cwd = EDEN if "Eden" in name else blitz_repo
        rb = subprocess.run(bcmd, cwd=cwd, capture_output=True).stdout
        rs = subprocess.run(scmd, cwd=cwd, capture_output=True).stdout
        red = (1.0 - len(rb) / max(1, len(rs))) * 100.0
        print(f"{name:<38} | {len(rb):>7} B / {len(rb)//4:>5}t | {len(rs):>8} B / {len(rs)//4:>6}t | {red:>13.1f}%")

if __name__ == "__main__":
    main()
