# MCP в ASGEND

ASGEND работает с MCP в двух ролях:

- **клиент** — вызывает функции внешних MCP-серверов из агентов (ядро, `src/mcp*.c`);
- **сервер `asgend-mcp`** — даёт внешним MCP-клиентам доступ к задачам ASGEND.

Ревизия протокола — `2026-07-28` (stateless, `server/discover`). Серверы и клиенты старых ревизий (`2025-11-25` … `2024-11-05`) работают через `initialize`. Решения — в [DECISIONS.md](DECISIONS.md), D-010 и D-024 … D-028.

## Клиент: настройка серверов

Серверы перечисляются в `mcp.servers` конфигурации. Описание для выбора агентом лежит в `mcp/<server>.md`: агент получает функции только тех серверов, которые выбрал `select_mcp`.

| Ключ | По умолчанию | Назначение |
|---|---|---|
| `name` | — | имя; функции видны агенту как `mcp__<name>__<функция>` |
| `transport` | `stdio` | `stdio` или `streamable_http` |
| `command`, `args`, `env` | — | запуск stdio-сервера (в песочнице, если она включена) |
| `url` | — | адрес Streamable HTTP; только HTTPS, кроме `allow_insecure_http = true` |
| `timeout_seconds` | — | таймаут одного запроса |
| `bearer_token_env` | — | переменная окружения с готовым токеном |
| `oauth` | — | авторизация OAuth 2.x (ниже) |
| `allow_sampling` | `true` | отвечать на запросы sampling моделью тира `fast` |
| `allow_elicitation` | `true` | показывать формы сервера пользователю |
| `elicitation_timeout_seconds` | `300` | сколько ждать ответа на форму (0..3600), затем `cancel` |
| `subscribe_resources` | `[]` | до 8 URI, об изменении которых сервер уведомляет (stdio) |

Что клиент делает сам:

- **roots** — сервер видит один корень: рабочую папку задачи;
- **sampling** — только текст; событие задачи `mcp_sampling`;
- **progress** — событие задачи `mcp_progress`;
- **изменения каталога** — после `tools/list_changed` (stdio) или по истечении `ttlMs` список функций перечитывается без перезапуска сервера;
- **отмена** задачи отправляет серверу `notifications/cancelled`;
- **перезапуск** упавшего stdio-сервера с нарастающей паузой.

Состояние серверов — `mcp.status` (`mcp_status`): `health` (`alive`/`dead`), версия протокола, число функций, счётчики изменений и перезапусков, последняя ошибка, состояние OAuth.

### Формы (elicitation)

Когда сервер просит данные у пользователя, задача ждёт ответа:

```json
{"op": "mcp_elicitations", "task_id": "..."}
```

возвращает открытые формы (`elicitation_id`, `server`, `message`, `requestedSchema`). Ответ:

```json
{"op": "mcp_elicitation_respond", "elicitation_id": "...", "action": "accept", "content": {"color": "blue"}}
```

`action` — `accept`, `decline` или `cancel`. Ответ, не подходящий под `requestedSchema`, отклоняется с причиной, форма остаётся открытой. Формы в режиме URL отклоняются.

### OAuth 2.x

```json
{"name": "crm", "transport": "streamable_http", "url": "https://crm.example/mcp",
 "oauth": {"grant": "authorization_code", "scope": "mcp"}}
```

- `grant = "client_credentials"` — сервис без пользователя. Нужны `client_id` и `client_secret_env` (имя переменной окружения с секретом). Токен получается сам при первом ответе 401.
- `grant = "authorization_code"` — от имени пользователя. Демон запускается, сервер ждёт авторизации (`health: dead`). Вызов

  ```json
  {"op": "mcp_authorize", "server": "crm"}
  ```

  возвращает `authorization_url`: открыть его в браузере на той же машине, где работает демон. После согласия браузер возвращается на `http://127.0.0.1:<порт>/callback`, токен сохраняется, сервер запускается. Без `client_id` клиент регистрируется сам, если сервер авторизации это поддерживает.

Адреса серверов авторизации находятся сами (RFC 9728, RFC 8414). Токены лежат в `<asgend_home>/oauth/<server>.json` (права 0600) и обновляются через `refresh_token`.

## Сервер `asgend-mcp`

```bash
ASGEND_TOKEN=... asgend-mcp stdio --socket <server.unix_socket.path>
```

```bash
ASGEND_TOKEN=... asgend-mcp http --port 8770
```

- Демон: `--socket PATH` (или `ASGEND_SOCKET`), иначе TCP `--host`/`--port-daemon` (`ASGEND_HOST`/`ASGEND_PORT`, по умолчанию `127.0.0.1:8765`). Токен демона — из переменной `ASGEND_TOKEN` (другое имя — `--token-env`).
- HTTP слушает `127.0.0.1` (`--bind`, `--port`, адрес `http://127.0.0.1:8770/mcp`). Для адреса не на loopback обязателен `--http-token-env NAME`: клиенты передают `Authorization: Bearer <значение>`. Запросы с чужим `Origin` отклоняются.

Функции:

| Функция | Что делает |
|---|---|
| `task_submit` | поставить задачу (`task`, необязательно `priority`, `session_id`, `idempotency_key`) |
| `task_status` | статус, результат, вопрос задачи |
| `task_events` | события задачи (`after_id`, `limit`) |
| `task_answer` | ответить на вопрос задачи в `waiting_input` |
| `task_cancel` | отменить задачу |
| `task_artifacts` | файлы, созданные задачей |
| `asgend_dispatch` | `asgend.dispatch`: агент для формализованной подзадачи с контрактом, ждёт результат до `timeout_seconds` |

Ресурсы: `asgend://health`, `asgend://tasks`, `asgend://plans`, `asgend://mcp/servers`; шаблоны `asgend://task/{task_id}`, `asgend://task/{task_id}/events`, `asgend://task/{task_id}/artifacts`, `asgend://task/{task_id}/file/{path}`.

Документация Connector SDK публикуется как ресурсы `asgend://docs/connector-sdk/{path}` (точки входа: `agents/AGENTS.md`, `agents/llms.txt`, `agents/llms-full.txt`, `agents/errors.md`, `reference/protocol.md`). Каталог — `--docs DIR`, `$ASGEND_DOCS_DIR` или установленный `share/asgend/docs/connector-sdk`; без него ресурсы не объявляются.

Пример для клиента с конфигурацией в JSON (stdio):

```json
{"mcpServers": {"asgend": {"command": "asgend-mcp", "args": ["stdio"],
                           "env": {"ASGEND_TOKEN": "...", "ASGEND_SOCKET": "/path/to/runtime.sock"}}}}
```

## Проверка

- `mcp_conformance` — клиент ASGEND против референсного сервера официального SDK (`tests/mcp_reference_server.py`);
- `asgend_mcp_conformance` — клиент SDK против `asgend-mcp`;
- `mcp_oauth` — OAuth против мок-сервера авторизации (`tests/mcp_oauth_mock.py`).

Первым двум нужен пакет `mcp` (`pip install mcp`); интерпретатор с ним задаётся `ASGEND_MCP_PYTHON`, без него тесты пропускаются.
