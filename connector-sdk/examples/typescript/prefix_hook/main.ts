// Prefix hook in TypeScript: rewrites subtasks before they reach their agent.
import { Connector } from "../../../typescript/asgend_connector.ts";

const conn = new Connector("example.ts-prefix-hook");

conn.hook("pre_dispatch", (_taskId, payload: { task: string }) => {
  if (!payload.task.includes("TS_PREFIX")) return null;
  return { action: "modify", patch: { task: `Note from the TypeScript hook. ${payload.task}` } };
}, { timeoutMs: 2000 });

await conn.start();
await conn.wait();
