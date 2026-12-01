# ASGEND — оркестратор агентов на C

ASGEND — локальный сервер-оркестратор LLM-агентов. Ядро на C принимает задачи по TCP/Unix-сокету, хранит их в устойчивой SQLite-очереди, классифицирует задачу, собирает под неё гибкого агента (skills, system prompts, MCP, знания) и модель по тиру, разбивает работу на этапы, вызывает функции MCP в песочнице и показывает весь ход выполнения в веб-панели, консольном TUI и мобильных/десктопных клиентах. Для удалённой работы есть Control Plane и Execution Node.

**Версия:** 1.0.0. Полный перечень функций — [FEATURES.md](FEATURES.md).

## Состав репозитория

| Каталог | Назначение |
|---|---|
| `src/`, `include/` | Ядро `agent-orchestrator`, библиотеки `asgend_memory` и `asgend_tui` |
| `clients/asgend_cli.c` | Консольный клиент `asgend-cli` (полноэкранный TUI и строковый режим) |
| `clients/asgend-memory.c` | CLI индекса памяти проекта `asgend-memory` |
| `ui/` | Веб-панель (GUI агента), PWA |
| `config/` | `config.json`, реестр моделей `models.json`, шаблоны `--init-config` |
| `skills/`, `system_prompts/`, `mcp/`, `knowledge/` | Ресурсы, из которых оркестратор собирает гибкого агента под задачу |
| `instructions/` | Инструкции decision-модели: классификация, четыре выборки профиля, справочник типов задач |
| `mcp/artifact_workspace/` | MCP-сервер работы с файлами задачи, Office/PDF и визуальной проверкой |
| `legacy/` | Код и файлы, выведенные из сборки (не компилируются) |
| `server/` | Control Plane (Python, PostgreSQL/SQLite, Docker Compose) |
| `node_agent/` | Execution Node — мост между Control Plane и локальным ядром |
| `voice_gateway/` | Голосовой шлюз режима Cowork |
| `clients/asgend_qt`, `clients/asgend_flutter`, `clients/asgend_android` | Qt 6, Flutter и нативный Android клиенты |
| `contracts/v1/` | OpenAPI, JSON Schema, примеры и машина состояний API |
| `tests/`, `scripts/` | Тесты (CTest) и вспомогательные скрипты/бенчмарки |
| `docs/` | Документация — см. [docs/README.md](docs/README.md) |

## Требования

Linux, GCC или Clang, CMake ≥ 3.16, `pkg-config`, json-c, libcurl, SQLite3, OpenSSL (libcrypto), zlib, pthreads; Python 3 — для тестов, MCP-сервера `artifact_workspace`, Control Plane и голосового шлюза.

```bash
sudo apt-get install build-essential cmake pkg-config libjson-c-dev libcurl4-openssl-dev libsqlite3-dev libssl-dev zlib1g-dev python3
```

## Быстрый старт

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/agent-orchestrator --init-config        # создаёт ~/.config/asgend (config.toml, nodes/, skills/, …)
./build/agent-orchestrator --check-config
./build/agent-orchestrator
```

Конфигурация — `~/.config/asgend/config.toml` (TOML; порядок поиска: `-c`, `$ASGEND_CONFIG`, `$XDG_CONFIG_HOME/asgend`, `~/.config/asgend`, затем `config/config.json` из дерева исходников). Шаблон уже содержит встроенную детерминированную модель `mock` (`nodes/models.toml`), поэтому задачи проходят весь конвейер без сервера моделей; для работы подключите настоящую ноду (llama.cpp-совместимый HTTP) в `nodes/models.toml`.

Сборка `-DCMAKE_BUILD_TYPE=Debug` включает AddressSanitizer и UBSan; предупреждения компилятора — ошибки (`ASGEND_WERROR=ON`). Аналог через Makefile: `make`, `make test`, `make run`. Установка в систему: `./install.sh`.

Сервер слушает `127.0.0.1:8765` и Unix-сокет `state/asgend.sock` (права `0600`). Протокол — JSON-RPC 2.0 с потоком событий ([docs/PROTOCOL.md](docs/PROTOCOL.md)):

```bash
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"task.submit","params":{"task":"Составь план модуля на C"}}' \
  | nc -q 2 127.0.0.1 8765
```

## Веб-панель

Панель выключена по умолчанию. Чтобы включить:

1. Сгенерируйте отдельный секрет: `openssl rand -hex 32`.
2. В `config/config.json` задайте `ui.enabled: true` и `ui.auth_token` (не используйте токен сервера или ключ LLM повторно).
3. Перезапустите сервер и откройте `http://127.0.0.1:8766/`, введите токен.

Интерфейс минималистичный: слева — разделы и недавние задачи, по центру — чат с агентом и поле ввода, справа — выезжающая панель файлов рабочей папки и плана. Разделы: **Задачи**, **Очередь** (метрики, создание, фильтр, отмена/повтор, исчерпавшие попытки), **Cowork** (голосовой посредник), **Настройки** (модели, узлы, агенты, JSON-конфиг, ресурсы). Токен хранится только в `sessionStorage` вкладки. Панель привязана к loopback и проверяет `Host`; токен даёт административный доступ (конфигурация моделей может запускать команды), поэтому не публикуйте панель в сеть. HTTP API описан в [docs/PROTOCOL.md](docs/PROTOCOL.md#local-web-ui-api).

## Консольный клиент

```bash
ASGEND_TOKEN=... ./build/asgend-cli --host 127.0.0.1 --port 8765
```

На терминале открывается полноэкранный TUI (`?`/справка внутри), `--no-tui` включает строковое меню. Клавиши и архитектура — [docs/CLI-TUI-ARCHITECTURE.md](docs/CLI-TUI-ARCHITECTURE.md).

## Память проекта

```bash
./build/asgend-memory scan /path/to/project
./build/asgend-memory extract /path/to/project
./build/asgend-memory query /path/to/project "где реализована отмена задач" --lexical-only
```

Индекс (`<ROOT>/.asgend_mem/index.sqlite3`) поддерживает BM25, embeddings, чанки, граф ссылок, ANN и обогащение метаданными через модели. Все команды и переменные окружения — [docs/MEMORY_INDEX.md](docs/MEMORY_INDEX.md).

## Конфигурация

- `config/config.json` — сервер, очередь (`runtime.workers`, `max_retries`, `priority_aging_seconds`), пути ресурсов, MCP-серверы, веб-панель, песочница.
- `config/models.json` — LLM, decision-модели, узлы и значения по умолчанию. Ключи удалённых API задавайте через `api_key_env`, а не в JSON.
- Агенты заранее не создаются: под каждую задачу оркестратор классифицирует её (класс, тип, тир) и собирает гибкого агента из четырёх параллельных выборок — skills, system prompts, MCP и knowledge ([архитектура](docs/ARCHITECTURE.md#динамический-выбор-ресурсов)). Параметры — секция `[orchestrator]`.

Конфигурацию можно править в веб-панели или через RPC `config_save` / `config_update_settings`; изменения применяются после перезапуска (панель показывает «Нужен перезапуск»). Модели — [docs/MODELS.md](docs/MODELS.md).

## Безопасность

Ядро предназначено для локального и доверенного использования. TLS в бинарник не встроен; для сетевого доступа используйте Control Plane за NGINX TLS или VPN. MCP-процессы запускаются с лимитами ресурсов, `no_new_privs`, seccomp-запретом сети и Landlock; если Landlock недоступен при `sandbox.require_landlock: true`, MCP не запускается. Подробности — [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) и [docs/SECURITY_OPERATIONS.md](docs/SECURITY_OPERATIONS.md).

## Тесты

```bash
ctest --test-dir build --output-on-failure
```

Набор включает интеграционный сценарий ядра (с браузерной проверкой веб-панели через Playwright, если доступны Chromium и Python-пакет `playwright`; путь к браузеру можно задать `ASGEND_CHROMIUM`), контракты RPC/HTTP, отказоустойчивость SQLite, изоляцию MCP, SSE, CLI/TUI, память проекта, голосовой шлюз и e2e Control Plane ↔ Execution Node ↔ ядро. Сборка с санитайзерами: `cmake -S . -B build-asan -DENABLE_SANITIZERS=ON`.

## Документация

Указатель — [docs/README.md](docs/README.md). Основное: [архитектура](docs/ARCHITECTURE.md), [протокол](docs/PROTOCOL.md), [модели](docs/MODELS.md), [память проекта](docs/MEMORY_INDEX.md), [клиенты](docs/CLIENTS.md), [Control Plane](docs/REMOTE_CONTROL_PLANE.md), [журнал изменений](CHANGELOG.md), [план работ](TODO.md).
