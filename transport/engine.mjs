import { spawn } from "node:child_process";
import { createInterface } from "node:readline";

export class Engine {
    constructor(binary, onFailure) {
        this.child = spawn(binary, [], { stdio: ["pipe", "pipe", "inherit"] });
        this.lines = createInterface({ input: this.child.stdout, crlfDelay: Infinity });
        this.lines.on("line", line => {
            const reply = this.reply;
            this.reply = undefined;
            reply?.resolve(line);
        });
        this.child.stdin.on("error", error => this.fail(error));
        this.child.once("error", error => this.fail(error));
        this.closed = new Promise(resolve => this.child.once("close", () => {
            this.fail(new Error("Rust-Prozess beendet"));
            resolve();
        }));
        this.onFailure = onFailure;
    }

    fail(error) {
        if (this.failed) return;
        this.failed = true;
        this.reply?.reject(error);
        this.reply = undefined;
        if (!this.closing) this.onFailure();
    }

    async ask(message) {
        if (this.failed || this.reply) throw new Error("Rust-Prozess nicht bereit");
        const line = await new Promise((resolve, reject) => {
            this.reply = { resolve, reject };
            this.child.stdin.write(message + "\n");
        });
        if (line === "ok") return;
        const rgb = /^rgb (\d{1,3}) (\d{1,3}) (\d{1,3})$/.exec(line)?.slice(1).map(Number);
        if (rgb?.every(channel => channel <= 255)) return { kind: "rgb", value: rgb };
        const match = /^(power|level|temperature) (\d+)$/.exec(line);
        if (!match) throw new Error("Ungültige Antwort des Rust-Prozesses");
        return { kind: match[1], value: Number(match[2]) };
    }

    async close() {
        this.closing = true;
        this.child.stdin.end();
        await this.closed;
    }
}

export async function prompt(message, hidden = false, { onReady, signal } = {}) {
    if (!process.stdin.isTTY || !process.stdout.isTTY) {
        throw new Error("Bitte im Terminal starten.");
    }
    const output = hidden ? undefined : process.stdout;
    const input = createInterface({ input: process.stdin, output, terminal: true });
    const abort = new AbortController();
    const cancel = () => abort.abort();
    input.once("SIGINT", cancel);
    input.once("close", cancel);
    signal?.addEventListener("abort", cancel, { once: true });
    try {
        if (signal?.aborted) throw new Error("Eingabe abgebrochen.");
        if (hidden && !process.stdin.isRaw) {
            throw new Error("Die verdeckte Eingabe konnte nicht aktiviert werden.");
        }
        if (hidden) process.stdout.write(message);
        return await new Promise((resolve, reject) => {
            abort.signal.addEventListener("abort", () => reject(new Error("Eingabe abgebrochen.")), { once: true });
            input.question(hidden ? "" : message, { signal: abort.signal }, resolve);
            onReady?.();
        });
    } finally {
        signal?.removeEventListener("abort", cancel);
        input.close();
        if (hidden) process.stdout.write("\n");
    }
}
