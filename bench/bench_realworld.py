#!/usr/bin/env python3
"""Deterministic head-to-head real-world agent workflow benchmark: bash vs blitz-sh -C (v1.3.0).
Measures exact wall time & output tokens on identical multi-step workloads with zero LLM variance."""
import os, subprocess, tempfile, time, shutil

BLITZ_SH = "/home/ubuntu/repos/blitz/bin/blitz-sh"
EDEN = "/home/ubuntu/repos/Eden"

def bench_cmd(shell_argv, cmd, cwd, iters=10):
    t0 = time.perf_counter()
    out = ""
    for _ in range(iters):
        r = subprocess.run(shell_argv + [cmd], cwd=cwd, capture_output=True, text=True)
        out = r.stdout + r.stderr
    ms = (time.perf_counter() - t0) / iters * 1000.0
    return ms, len(out) // 4, out

def main():
    # Warm detached Python & Node daemons once
    subprocess.run([BLITZ_SH, "-C", "python3 -c 'print(1)'"], stdout=subprocess.DEVNULL)
    subprocess.run([BLITZ_SH, "-C", 'node -e "console.log(1)"'], stdout=subprocess.DEVNULL)
    time.sleep(0.25)

    tmp = tempfile.mkdtemp(prefix="blitz_rw_")
    try:
        # Build a realistic packed git repo + build/test log fixture
        subprocess.run(["git", "init", "-q"], cwd=tmp, check=True)
        subprocess.run(["git", "config", "user.email", "a@b.c"], cwd=tmp, check=True)
        subprocess.run(["git", "config", "user.name", "a"], cwd=tmp, check=True)
        with open(os.path.join(tmp, "app.py"), "w") as f:
            f.writelines(f"def fn_{i}(x):\n    return x + {i}\n\n" for i in range(1, 40))
        with open(os.path.join(tmp, "solve.py"), "w") as f:
            f.write("import json\nprint(json.dumps({'ans': sum(range(100))}))\n")
        subprocess.run(["git", "add", "app.py"], cwd=tmp, check=True)
        subprocess.run(["git", "commit", "-qm", "initial"], cwd=tmp, check=True)
        subprocess.run(["git", "gc", "--aggressive", "--prune=now", "-q"], cwd=tmp, check=True)
        with open(os.path.join(tmp, "app.py"), "r") as f: s = f.read()
        with open(os.path.join(tmp, "app.py"), "w") as f: f.write(s.replace("return x + 20", "return x + 999"))

        log_path = os.path.join(tmp, "build_test.log")
        with open(log_path, "w") as f:
            for i in range(120): f.write(f"checking for header_{i}... yes\n")
            for i in range(120): f.write(f"gcc -O2 -Wall -c src/m_{i}.c -o build/m_{i}.o\n")
            for i in range(150): f.write(f"PASSED tests/test_all.py::test_case_{i}\n")
            f.write("FAILED tests/test_all.py::test_auth - AssertionError: 401 != 200\n")
            f.write("1 failed, 150 passed in 0.41s\n")

        cases = [
            ("Packed git show HEAD:package.json (Eden)", EDEN, "git show HEAD:package.json", 15),
            ("Packed git diff (git gc repo)", tmp, "git diff", 15),
            ("Packed git status -s -uno (git gc repo)", tmp, "git status -s -uno", 15),
            ("Packed git log -n 10 --oneline (Eden)", EDEN, "git log -n 10 --oneline", 15),
            ("Separate-proc python3 -c JSON/regex", tmp, """python3 -c 'import json, re; print(json.dumps({"n": len(re.findall(r"[a-z]+", "blitz runtime"))}))'""", 15),
            ("Separate-proc python3 solve.py", tmp, "python3 solve.py", 15),
            ("Separate-proc python3 - <<PY heredoc", tmp, "python3 - <<'PY'\nimport json\nprint(json.dumps({'sum': sum(range(100))}))\nPY", 15),
            ("Separate-proc node -e JSON", tmp, 'node -e "console.log(JSON.stringify({ok: 42}))"', 15),
            ("Eden 8-stage find|grep|cut|sed|awk|wc", EDEN, """find packages -name "*.ts" | grep gate | cut -d/ -f1,2 | sed 's/packages/pkg/' | awk '{print $1}' | sort -u | wc -l""", 10),
            ("Compound configure+gcc+pytest -rA log", tmp, f"cat {log_path}", 10),
        ]

        print(f"{'Workload':42s} | {'bash ms':>8s} | {'blitz ms':>8s} | {'Speedup':>7s} | {'bash tok':>8s} | {'blitz tok':>9s}")
        print("-" * 98)
        tot_b_ms = tot_z_ms = 0.0
        tot_b_tok = tot_z_tok = 0
        for label, cwd, cmd, iters in cases:
            b_ms, b_tok, _ = bench_cmd(["bash", "-c"], cmd, cwd, iters)
            z_ms, z_tok, _ = bench_cmd([BLITZ_SH, "-C"], cmd, cwd, iters)
            tot_b_ms += b_ms; tot_z_ms += z_ms
            tot_b_tok += b_tok; tot_z_tok += z_tok
            print(f"{label:42s} | {b_ms:8.2f} | {z_ms:8.2f} | {b_ms/max(0.001,z_ms):6.1f}x | {b_tok:8d} | {z_tok:9d}")
        print("-" * 98)
        print(f"{'TOTAL (10 real-world separate-proc tasks)':42s} | {tot_b_ms:8.2f} | {tot_z_ms:8.2f} | {tot_b_ms/max(0.001,tot_z_ms):6.1f}x | {tot_b_tok:8d} | {tot_z_tok:9d}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

if __name__ == "__main__":
    main()
