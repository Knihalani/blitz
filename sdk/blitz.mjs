// Zero-dep Node/Bun wrapper for blitz (persistent --mcp or direct CLI)
import { spawn } from "node:child_process";
import { createInterface } from "node:readline";

export class BlitzClient {
  constructor(bin = process.env.BLITZ_BIN || "blitz") {
    this.proc = spawn(bin, ["--mcp"], { stdio: ["pipe", "pipe", "ignore"] });
    this.rl = createInterface({ input: this.proc.stdout });
    this.id = 0;
    this.pending = new Map();
    this.rl.on("line", (line) => {
      try {
        const msg = JSON.parse(line);
        const cb = this.pending.get(msg.id);
        if (cb) {
          this.pending.delete(msg.id);
          cb(msg.result?.content?.[0]?.text ?? "");
        }
      } catch {}
    });
  }
  run(cmd) {
    const id = ++this.id;
    return new Promise((resolve) => {
      this.pending.set(id, resolve);
      this.proc.stdin.write(
        JSON.stringify({ jsonrpc: "2.0", id, method: "tools/call", params: { name: "blitz", arguments: { cmd } } }) + "\n"
      );
    });
  }
  sh(cmd) {
    const id = ++this.id;
    return new Promise((resolve) => {
      this.pending.set(id, resolve);
      this.proc.stdin.write(
        JSON.stringify({ jsonrpc: "2.0", id, method: "tools/call", params: { name: "shell", arguments: { cmd } } }) + "\n"
      );
    });
  }
  close() { this.proc.kill(); }
}
