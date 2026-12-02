# Example Connectors

All examples pass `asgend-connector test` and run against a real host in ASGEND's test suite.

| Example | Language | Transport | Shows |
|---|---|---|---|
| `examples/python/hello_panel` | Python | process | tab, `.hello` file handler, `/hello`, status item |
| `examples/python/task_guard` | Python | process | hooks: block (`pre_classify`), rewrite, class override (`post_classify`), sign results (`post_agent`) |
| `examples/python/echo_node` | Python | process | `node.provide` with protocol `connector` |
| `examples/python/word_tools` | Python | process | capability for agents, task source, sink, tab |
| `examples/python/mini_cli` | Python | external | a client: replaces the built-in CLI (`builtin.cli`) |
| `examples/c/hello_panel` | C | process | tab, file handler, command with the C client library |
| `examples/c/upper_node` | C | process | node |
| `examples/c/signature_hook` | C | library | in-process `post_agent` hook through the C ABI |
| `examples/typescript/hello_panel` | TypeScript | process | HTML tab, file handler, command |
| `examples/typescript/prefix_hook` | TypeScript | process | `pre_dispatch` hook |
| `examples/typescript/reverse_node` | TypeScript | process | node |

The repository examples import the SDK from `connector-sdk/<language>/`; a Connector you ship carries its own copy (`asgend-connector new` puts it next to `main`).

C examples are built by CMake into `build/connector-examples/c/<name>/` next to a copy of their manifest. TypeScript runs with `node main.ts` (Node.js 22+ strips the types); `connector-sdk/examples/typescript/tsconfig.json` type-checks them with `tsc`.
