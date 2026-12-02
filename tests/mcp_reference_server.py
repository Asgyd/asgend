#!/usr/bin/env python3
"""Reference MCP server built on the official MCP Python SDK (2026-07-28).

Used by tests/test_mcp_conformance.py to check the ASGEND client against the
reference implementation. Every client primitive is exercised through the
2026-07-28 multi round-trip: a tool returns InputRequiredResult and reads the
client's inputResponses when the request is retried.

  python3 mcp_reference_server.py stdio --marker-dir DIR
  python3 mcp_reference_server.py http --port PORT --marker-dir DIR
"""
from __future__ import annotations

import argparse
import asyncio
from pathlib import Path

from mcp.server.mcpserver import Context, MCPServer
from mcp_types import (CreateMessageRequest, CreateMessageRequestParams, ElicitRequest, ElicitRequestFormParams,
                       InputRequiredResult, ListRootsRequest, SamplingMessage, TextContent)

parser = argparse.ArgumentParser()
parser.add_argument("transport", choices=("stdio", "http"))
parser.add_argument("--port", type=int, default=0)
parser.add_argument("--marker-dir", required=True)
args = parser.parse_args()
markers = Path(args.marker_dir)
markers.mkdir(parents=True, exist_ok=True)

app = MCPServer("reference", instructions="Reference server for ASGEND conformance tests.")


@app.tool(description="Return the text unchanged.")
def echo(text: str) -> str:
    return f"ref-echo:{text}"


@app.tool(description="Ask the user for a color (elicitation).")
async def ask(ctx: Context) -> str | InputRequiredResult:
    got = (ctx.input_responses or {}).get("color")
    if got is None:
        return InputRequiredResult(
            input_requests={"color": ElicitRequest(params=ElicitRequestFormParams(
                message="Pick a color",
                requested_schema={"type": "object", "properties": {"color": {"type": "string", "enum": ["red", "blue"]}},
                                  "required": ["color"]}))},
            request_state="ask-1")
    return f"elicited:{got.action}:{(got.content or {}).get('color')}:{ctx.request_state}"


@app.tool(description="Ask the client's model to answer (sampling).")
async def sample(ctx: Context) -> str | InputRequiredResult:
    got = (ctx.input_responses or {}).get("llm")
    if got is None:
        return InputRequiredResult(input_requests={"llm": CreateMessageRequest(params=CreateMessageRequestParams(
            messages=[SamplingMessage(role="user", content=TextContent(type="text", text="say hi"))], max_tokens=50))})
    return f"sampled:{got.model}:{got.content.text}"


@app.tool(description="List the client's roots.")
async def roots(ctx: Context) -> str | InputRequiredResult:
    got = (ctx.input_responses or {}).get("roots")
    if got is None:
        return InputRequiredResult(input_requests={"roots": ListRootsRequest()})
    return "roots:" + ",".join(str(r.uri) for r in got.roots)


@app.tool(description="Report progress, then finish.")
async def progress(ctx: Context) -> str:
    for step in (1, 2):
        await ctx.report_progress(step, 2, f"step {step}")
    return "progress:done"


@app.tool(description="Run until cancelled.")
async def slow(ctx: Context) -> str:
    try:
        await asyncio.sleep(30)
        return "slow:finished"
    except asyncio.CancelledError:
        (markers / "cancelled").write_text("cancelled", encoding="utf-8")
        raise


@app.tool(description="Register a new function and announce the list change.")
async def grow(ctx: Context) -> str:
    def late(text: str) -> str:
        return f"late:{text}"
    app.add_tool(late, name="late", description="Added after start.")
    await ctx.notify_tools_changed()
    await ctx.notify_resource_updated("file:///data/notes.txt")
    return "grown"


@app.resource("file:///data/notes.txt", description="Notes for the conformance test.")
def notes() -> str:
    return "reference notes"


@app.resource("file:///data/item/{item}", description="An item by name.")
def item(item: str) -> str:
    return f"item {item}"


@app.prompt(description="Greet someone.")
def greet(name: str) -> str:
    return f"Hello, {name}!"


if __name__ == "__main__":
    if args.transport == "stdio":
        app.run("stdio")
    else:
        app.run("streamable-http", host="127.0.0.1", port=args.port)
