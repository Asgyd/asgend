# Ход реализации по фазам

Фазы — §20 спецификации [`docs/spec/ASGEND_PROMPT.md`](spec/ASGEND_PROMPT.md). Отметка «есть основа» означает, что существующий код покрывает часть требований фазы; фаза считается завершённой только при выполнении её приёмки и критериев §0.5.

| # | Фаза | Состояние | Что уже есть | Главные пробелы |
|---|---|---|---|---|
| 1 | Каркас, CMake, конфиг, протокол, очередь, mock-LLM | **выполнена** (отчёт ниже) | TOML, JSON-RPC 2.0 + поток событий, mock-LLM, `-Werror`, санитайзеры | горячая перезагрузка → фаза 2 |
| 2 | Nodes, рантайм, планировщик памяти (UMA) | есть основа | реестр моделей и нод, запуск/остановка процессов, снимок RAM/VRAM | расчёт KV по GGUF, UMA-пул, LRU, авто-ctx/parallel по тирам |
| 3 | Оркестратор: 4 инструкции параллельно, классификация, гибкий агент | есть основа | классификация тира, локальный BM25-выбор ресурсов | классы low/medium/high и типы, 4 параллельных вызова decision model с `{{FILES}}`, удаление «tools» (D-009), удаление предсозданных агентов |
| 4 | Decomposition + Formalization, понижение мощности, `asgend.dispatch` | есть основа | 3-этапная декомпозиция с вопросами | пропуск loops для low, formalization как отдельный loop, check_downscale, dispatch |
| 5 | MCP полностью | частично | stdio + Streamable HTTP клиент, tools/resources/prompts, перезапуск | sampling/roots/elicitation, subscribe, OAuth, сервер `asgend-mcp`, conformance |
| 6 | Connector runtime + SDK + документация | нет | — | всё |
| 6b | `asgend-mcp-ui` | нет | — | всё |
| 7 | Песочница + чекпоинты/откаты | частично | изоляция MCP (seccomp, Landlock, rlimits) | чекпоинты CoW/git, журнал действий, откаты |
| 8 | libtui (+GPU) + CLI | частично | libtui с дифф-рендером, плитки, вопросы, /session | без рамок, Catppuccin, GPU-бэкенд, правая панель вкладок |
| 9 | Дефекты и регрессии §16.2 | частично | тесты таймаута первого токена, нескольких вопросов | полный набор §16.2 |
| 10 | asgend-mem | в основном есть | инкрементальный индекс, BM25+векторы+граф, ANN | metadata через decision model параллельно — есть; доработки по §12 |
| 11 | Skills + skillcheck | нет | 3 skills | каталог §8.2, валидатор |
| 12 | Унифицированный сервер relay/local/both | частично | Control Plane (relay) + Execution Node | режимы в одном образе, local с песочницей |
| 13 | WebUI, Flutter, Android, Cowork, Connector'ы | частично | WebUI, Flutter, Android, голосовой шлюз | Connector'ы office/web/… на SDK, GenerativeUI, дерево процессов |
| 13b | Бенчмарки §16.3 | частично | бенчмарки памяти, RPC, SQLite | каталог `bench/`, базовые линии, CI-пороги |
| 14 | Qt → legacy, drawio, аудит | нет | — | — |

---

## Отчёт: фаза 1

**Сделано.** TOML-конфигурация в `~/.config/asgend` (`src/toml.c`, `--init-config`, D-003/D-004); JSON-RPC 2.0 с постоянными соединениями, пакетами, аутентификацией сессии и потоком событий `events.subscribe` (D-005); встроенный mock-LLM через настоящий парсер SSE (D-006); `-Werror` и санитайзеры в Debug; документы DECISIONS, PHASES, PROTOCOL.

**Проверено.**
- `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build` — без предупреждений при `-Werror`.
- `ctest --test-dir build` — все тесты, включая новые `toml_config_unit` и `jsonrpc_protocol_mock_acceptance` (приёмка: JSON-RPC `task.submit` по TCP → mock-агент → `task.status = completed`, события thinking/текст/завершение в потоке, переподключение по курсору, два вопроса за раз через Unix-сокет, совместимость `{"op": …}`).
- `cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug` + тесты ядра — ASan/UBSan/LSan без ошибок.
- `agent-orchestrator --init-config DIR && agent-orchestrator --check-config -c DIR/config.toml`.

**Отклонения.** json-c, libcurl, OpenSSL, zlib сохранены (D-002). Горячая перезагрузка `config.toml` (SIGHUP/inotify) перенесена в фазу 2 вместе с нодами: каталоги ресурсов уже синхронизируются по хэшу без перезапуска. WebSocket и stdio-транспорт — фаза 6 (Connector API).

**Следующий шаг.** Фаза 2: ноды из `nodes/*.toml`, расчёт памяти весов и KV по метаданным GGUF, UMA-пул, планировщик (LRU, авто-контекст и parallel по тирам), горячая перезагрузка конфигурации.
