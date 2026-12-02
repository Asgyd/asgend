/**
 * ASGEND Connector SDK for TypeScript (Node.js 22+, no dependencies).
 *
 * Runs directly with `node main.ts` (type stripping) and type-checks with
 * `tsc --noEmit`. The connection is the process's stdin/stdout when the host
 * started the Connector (ASGEND_CONNECTOR_TRANSPORT=stdio), otherwise the Unix
 * socket in ASGEND_SOCKET (or TCP ASGEND_HOST/ASGEND_PORT) with the token in
 * ASGEND_CONNECTOR_TOKEN.
 *
 *   const conn = new Connector("example.ts-hello");
 *   conn.on("ui.command.run", (params) => ({ text: `Hello, ${params.args}!` }));
 *   await conn.start();
 *   await conn.call("ui.command.register", { command: "/tshello", description: "Say hello" });
 *   await conn.wait();
 */
import * as net from "node:net";
import * as readline from "node:readline";
import type { Readable, Writable } from "node:stream";

export const SDK_VERSION = "1.0";

export type JsonObject = { [key: string]: unknown };
export type HookAnswer = { action: "continue" | "modify" | "block"; patch?: JsonObject; reason?: string };
export type Handler = (params: any) => unknown | Promise<unknown>;
export type HookFn = (taskId: string, payload: any) => HookAnswer | null | undefined | Promise<HookAnswer | null | undefined>;

export class ConnectorError extends Error {
  code: number;
  data: unknown;
  constructor(code: number, message: string, data?: unknown) {
    super(`${code}: ${message}`);
    this.code = code;
    this.data = data;
  }
}

export interface ConnectorOptions {
  token?: string;
  socketPath?: string;
  host?: string;
  port?: number;
}

type Pending = { resolve: (value: unknown) => void; reject: (error: Error) => void; timer: NodeJS.Timeout };

export class Connector {
  readonly id: string;
  granted: string[] = [];
  sessionId = "";
  private options: ConnectorOptions;
  private input: Readable | null = null;
  private output: Writable | null = null;
  private socket: net.Socket | null = null;
  private nextId = 1;
  private pending = new Map<string, Pending>();
  private handlers = new Map<string, Handler>();
  private hooks = new Map<string, { fn: HookFn; priority: number; timeoutMs?: number }>();
  private eventHandlers: Array<(event: JsonObject) => void> = [];
  private stopped: Promise<void>;
  private markStopped: () => void = () => {};

  constructor(id: string, options: ConnectorOptions = {}) {
    this.id = id;
    this.options = options;
    this.stopped = new Promise((resolve) => { this.markStopped = resolve; });
    this.on("connector.ping", () => ({}));
    this.on("connector.shutdown", () => { setImmediate(() => this.close()); return {}; });
    this.on("hook.invoke", async (params) => {
      const entry = this.hooks.get(params.hook);
      if (!entry) return { action: "continue" };
      const answer = await entry.fn(params.task_id ?? "", params.payload ?? {});
      return answer ?? { action: "continue" };
    });
  }

  /** Handle a host request (file.open, ui.command.run, node.complete, ...). */
  on(method: string, handler: Handler): this {
    this.handlers.set(method, handler);
    return this;
  }

  /** An orchestrator hook, registered by start(). */
  hook(name: string, fn: HookFn, options: { priority?: number; timeoutMs?: number } = {}): this {
    this.hooks.set(name, { fn, priority: options.priority ?? 0, timeoutMs: options.timeoutMs });
    return this;
  }

  /** events.event notifications (needs events.subscribe). */
  onEvent(fn: (event: JsonObject) => void): this {
    this.eventHandlers.push(fn);
    return this;
  }

  /** Connect, send connector.hello, register hooks. */
  async start(): Promise<JsonObject> {
    const stdio = process.env.ASGEND_CONNECTOR_TRANSPORT === "stdio";
    if (stdio) {
      this.input = process.stdin;
      this.output = process.stdout;
    } else {
      const socketPath = this.options.socketPath ?? process.env.ASGEND_SOCKET;
      const port = this.options.port ?? (process.env.ASGEND_PORT ? Number(process.env.ASGEND_PORT) : undefined);
      if (!socketPath && !port) throw new Error("no transport: run under the host, or set ASGEND_SOCKET or ASGEND_PORT");
      const socket = socketPath ? net.createConnection(socketPath) : net.createConnection(port as number, this.options.host ?? "127.0.0.1");
      await new Promise<void>((resolve, reject) => { socket.once("connect", resolve); socket.once("error", reject); });
      this.socket = socket;
      this.input = socket;
      this.output = socket;
    }
    const lines = readline.createInterface({ input: this.input, crlfDelay: Infinity });
    lines.on("line", (line) => this.receive(line));
    lines.on("close", () => this.close());
    const hello: JsonObject = { id: this.id, sdk_version: SDK_VERSION };
    const token = this.options.token ?? process.env.ASGEND_CONNECTOR_TOKEN;
    if (token && !stdio) hello.token = token;
    const result = (await this.call("connector.hello", hello)) as JsonObject;
    this.granted = (result.granted as string[]) ?? [];
    this.sessionId = (result.session_id as string) ?? "";
    for (const [name, entry] of this.hooks) {
      const params: JsonObject = { hook: name, priority: entry.priority };
      if (entry.timeoutMs !== undefined) params.timeout_ms = entry.timeoutMs;
      await this.call("hooks.register", params);
    }
    return result;
  }

  /** Call a host method; rejects with ConnectorError. */
  call(method: string, params: JsonObject = {}, timeoutMs = 30000): Promise<any> {
    const id = `c${this.nextId++}`;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`${method}: no answer within ${timeoutMs} ms`));
      }, timeoutMs);
      this.pending.set(id, { resolve, reject, timer });
      this.send({ jsonrpc: "2.0", id, method, params });
    });
  }

  log(message: string, level: "debug" | "info" | "warning" | "error" = "info"): Promise<unknown> {
    return this.call("connector.log", { level, message });
  }

  /** Resolves after connector.shutdown or when the connection closes. */
  wait(): Promise<void> {
    return this.stopped;
  }

  close(): void {
    for (const [, waiter] of this.pending) {
      clearTimeout(waiter.timer);
      waiter.reject(new Error("connection closed"));
    }
    this.pending.clear();
    this.socket?.destroy();
    this.markStopped();
    if (process.env.ASGEND_CONNECTOR_TRANSPORT === "stdio") process.stdin.pause();
  }

  private send(message: JsonObject): void {
    this.output?.write(JSON.stringify(message) + "\n");
  }

  private receive(line: string): void {
    let message: JsonObject;
    try {
      message = JSON.parse(line);
    } catch {
      return;
    }
    if (!("method" in message)) {
      const waiter = this.pending.get(String(message.id));
      if (!waiter) return;
      this.pending.delete(String(message.id));
      clearTimeout(waiter.timer);
      const error = message.error as JsonObject | undefined;
      if (error) waiter.reject(new ConnectorError(Number(error.code), String(error.message), error.data));
      else waiter.resolve(message.result);
      return;
    }
    if (message.method === "events.event" && !("id" in message)) {
      for (const fn of this.eventHandlers) fn((message.params as JsonObject) ?? {});
      return;
    }
    void this.serve(message);
  }

  private async serve(message: JsonObject): Promise<void> {
    const method = String(message.method);
    const handler = this.handlers.get(method);
    let response: JsonObject;
    try {
      if (!handler) throw new ConnectorError(-32601, `no handler for ${method}`);
      const result = await handler((message.params as JsonObject) ?? {});
      response = { jsonrpc: "2.0", id: message.id, result: result ?? {} };
    } catch (error) {
      const code = error instanceof ConnectorError ? error.code : -32603;
      const text = error instanceof ConnectorError ? error.message.replace(/^-?\d+: /, "") : String(error);
      response = { jsonrpc: "2.0", id: message.id, error: { code, message: text } };
    }
    if ("id" in message) this.send(response);
  }
}
