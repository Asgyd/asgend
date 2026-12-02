# Документация ASGEND

Начните с [README](../README.md) и [перечня функций](../FEATURES.md).

## Ядро

| Документ | Содержание |
|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | Модули ядра, жизненный цикл задачи, декомпозиция, MCP и безопасность, веб-панель |
| [PROTOCOL.md](PROTOCOL.md) | TCP/Unix JSON-RPC: операции и контракты; HTTP API веб-панели |
| [connector-sdk/README.md](connector-sdk/README.md) | Connector SDK: concepts, quickstart, protocol reference, guides; `connector-sdk/agents/` for LLM agents |
| [MCP-UI.md](MCP-UI.md) | `asgend-mcp-ui`: снимки и семантическое дерево вкладок Connector'ов для моделей |
| [SANDBOX.md](SANDBOX.md) | Песочница: чекпоинты, журнал действий, откаты, review/apply, изоляция команд, режимы сервера |
| [MCP.md](MCP.md) | MCP: настройка серверов, формы, OAuth 2.x; сервер `asgend-mcp` для внешних клиентов |
| [MODELS.md](MODELS.md) | Реестр LLM, decision-модели, узлы, управляемые процессы |
| [MEMORY_INDEX.md](MEMORY_INDEX.md) | Индекс памяти проекта `asgend-memory` |
| [CLI-TUI-ARCHITECTURE.md](CLI-TUI-ARCHITECTURE.md) | Консольный клиент и TUI |
| [ARTIFACT_WORKSPACE.md](ARTIFACT_WORKSPACE.md) | MCP-сервер рабочей папки задачи, Office/PDF, визуальная проверка |
| [COWORK_VOICE_MODE.md](COWORK_VOICE_MODE.md) | Голосовой режим Cowork и шлюз `voice_gateway` |

## Удалённая работа и клиенты

| Документ | Содержание |
|---|---|
| [REMOTE_CONTROL_PLANE.md](REMOTE_CONTROL_PLANE.md) | Control Plane и Execution Node |
| [API_CONTRACT.md](API_CONTRACT.md) | Контракт API v1 (курсоры, lease, версии) |
| [SECURITY_OPERATIONS.md](SECURITY_OPERATIONS.md) | Эксплуатация и безопасность Control Plane |
| [../server/DEPLOYMENT.md](../server/DEPLOYMENT.md) | Развёртывание Docker Compose |
| [CLIENTS.md](CLIENTS.md) | Qt, Flutter и Android клиенты |
| [FLUTTER_AGENT_WORKSPACE.md](FLUTTER_AGENT_WORKSPACE.md), [FLUTTER_NATIVE_COWORK.md](FLUTTER_NATIVE_COWORK.md) | Рабочее пространство и Cowork во Flutter |
| [adr/](adr/) | Архитектурные решения |

## Релиз и планы

| Документ | Содержание |
|---|---|
| [RELEASE_NOTES_1.0.0.md](RELEASE_NOTES_1.0.0.md) | Примечания к выпуску 1.0.0 |
| [RELEASE_CHECKLIST_1.0.md](RELEASE_CHECKLIST_1.0.md), [RELEASE_STATUS.md](RELEASE_STATUS.md) | Критерии и статус релизных гейтов |
| [ROADMAP.md](ROADMAP.md) | Дорожная карта |
| [../TODO.md](../TODO.md) | Открытые задачи |
| [../CHANGELOG.md](../CHANGELOG.md) | Журнал изменений |
