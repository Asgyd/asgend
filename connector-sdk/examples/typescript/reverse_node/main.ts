// Reverse node in TypeScript: node.provide with protocol "connector".
import { Connector } from "../../../typescript/asgend_connector.ts";

type Message = { role: string; content: unknown };
const conn = new Connector("example.ts-reverse-node");

conn.on("node.complete", (params: { model: string; messages: Message[] }) => {
  const users = params.messages.filter((m) => m.role === "user" && typeof m.content === "string");
  const last = users.length ? String(users[users.length - 1].content).split("\n")[0] : "";
  return { content: `reverse-node: ${[...last].reverse().join("")}` };
});

await conn.start();
await conn.call("node.provide", { node_id: "reverse", protocol: "connector", models: [{ id: "connector-reverse", tier: "fast" }] });
await conn.wait();
