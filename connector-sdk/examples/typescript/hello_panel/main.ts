// Hello panel in TypeScript: an HTML tab, a handler for .tshello files and a /tshello command.
import { readFileSync } from "node:fs";
import { basename } from "node:path";
import { Connector } from "../../../typescript/asgend_connector.ts";

const conn = new Connector("example.ts-hello-panel");
const escape = (text: string) => text.replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c] as string);

conn.on("file.open", (params: { path: string }) => ({
  title: basename(params.path),
  html: `<h1>TS panel</h1><pre>${escape(readFileSync(params.path, "utf8"))}</pre>`,
}));
conn.on("ui.command.run", (params: { args: string }) => ({ text: `Hello from TypeScript, ${params.args.trim() || "world"}!` }));

await conn.start();
await conn.call("ui.panel.register", { panel_id: "main", title: "TS panel", kind: "html", html: "<p>Open a .tshello file.</p>" });
await conn.call("file.open_handler.register", { handler_id: "tshello", panel_id: "main", extensions: [".tshello"] });
await conn.call("ui.command.register", { command: "/tshello", description: "Say hello from TypeScript" });
await conn.wait();
