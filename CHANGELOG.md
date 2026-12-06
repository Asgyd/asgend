# Журнал изменений

## Фаза 9 спецификации v4 — дефекты и регрессии §16.2 (2026-12-06)

### Добавлено
- Набор регрессий `tests/regressions/` (метка ctest `regression`, `tests/regressions/README.md`): WebUI end-to-end в браузере, таймауты при thinking, пакет вопросов во всех клиентах, вывод итогового ответа CLI, профили памяти UMA, задержка ввода TUI под потоком.
- Модуль построчного вывода CLI `clients/cli_text.c` и тест `cli_text_unit` (снимки и свойства на ширинах 1–64).
- `ASGEND_HOST_ROOT`: корень, относительно которого демон читает `/proc`, `/sys`, `/etc`, `/dev` хоста (D-048).

### Исправлено
- Память на UMA (§16.2.5): firmware carve-out APU объёмом 4 ГиБ и больше считался отдельным пулом VRAM; классификация amdgpu теперь по состояниям питания/PCIe и KFD-топологии, дискретная карта на 2 ГиБ больше не считается встроенной (D-047).
- Итоговый ответ в CLI (§16.2.4): спиннер статуса затирал недописанную строку потока; ширина символов зависела от локали (в `C` кириллица рвалась посередине); escape-последовательности, `\t`, `\r` из ответа модели попадали в терминал; блок ответа не переносился и терял отступ; заголовок потока и строка статуса переносились терминалом на узких экранах (D-049).
- Пакет вопросов: плитка ответа в TUI показывает все ответы, а не последний; текст «Ответы отправлены» в CLI.
- Предупреждение `format-truncation` в Debug-сборке `models.c`.

## Фаза 8 спецификации v4 — libtui, CLI и панель вкладок (2026-12-02)

### Добавлено
- Библиотека `libtui/` (C11): буфер ячеек с собственной wcwidth, дифф по изменившимся участкам, асинхронное приложение (поток рендера, поток ввода, очередь событий), разбор клавиш/SGR-мыши/вставки/фокуса, палитры Catppuccin Mocha и Latte, виджеты без рамок (контейнеры, список, поле ввода, вкладки, просмотр текста, плитки).
- Бэкенды `gpu` (OpenGL 3.3 / GLES 3 через GLX или EGL, загрузка `dlopen`, атлас глифов, перерисовка повреждённых ячеек), `term-gfx` (картинки kitty), `term`, `soft`; цепочка отката `gpu → term-gfx → term`; шрифты FreeType + fontconfig (+ HarfBuzz) со встроенным запасным шрифтом.
- `libtui-demo` (`--renderer`, `--gui`, `--headless`, `--bench SEC --json`, `--snapshot`, `--probe`).
- Правая панель вкладок CLI: закреплённая «Goals · MCP» и вкладки файлов с просмотрщиками кода, diff и markdown, поиском, закреплением и закрытием.
- `asgend-cli --gui`, `--renderer`; `/debug`; ключи `[ui] renderer`, `gui_preferred`, `font`, `font_size` (проверяются демоном).
- API представления: `asgend_tui_init_with`, `asgend_tui_wait`, `asgend_tui_wake`, `asgend_tui_set_debug`, `asgend_tui_renderer`, `asgend_tui_frame_stats`, `asgend_tui_flush`.
- Тесты `libtui_unit`, `libtui_bench_soft`, `tui_view_bench`; VT-эмулятор `tests/vt_screen.py`; документация `docs/LIBTUI.md`, решения D-042…D-046.

### Изменено
- Представление CLI (`src/asgend_tui.c`) переписано на libtui; прежний ANSI-рендерер перенесён в `legacy/src/asgend_tui_ansi.c`.
- Циклы CLI ждут ввод или пробуждение от наблюдателей вместо опроса каждые 30 мс.
- Плитки показывают иконку вида и оценку токенов; режим `normal` скрывает плитки оркестратора.
- Тесты экрана (`tui_terminal_layout`, сценарии TUI в `integration`) читают экран через VT-эмулятор.

### Исправлено
- `asgend-mcp-ui`: два обращения к освобождённой памяти (`ui_capture_diff` с поверхностью вместо снимка, отказ `ui_render_headless` для неразрешённого Connector'а), найденные ASan после подключения libtui к санитайзерной сборке.

## Фаза 7 спецификации v4 — песочница, чекпоинты и откаты (2026-12-02)

### Добавлено
- Общая библиотека исполнения `src/sandbox` (`include/asgend_sandbox.h`): чекпоинты (reflink-клоны или объекты по SHA-256 с дедупликацией, выбор по ФС), журнал действий, откат к чекпоинту (отменяемый), откат одного действия с конфликтами, импорт / review с текстовым diff / apply / reject, изолированный запуск команд (user/mount/PID/IPC/UTS/network namespaces, свой `/proc`, Landlock, seccomp, rlimits, cgroup), политика команд и аудит, сборка мусора.
- Программа `asgend-sandbox` (песочница без демона) и бенчмарк `asgend-sandbox bench`.
- Операции демона и JSON-RPC: `sandbox.status`, `checkpoint.create|list|diff|rollback`, `action.revert`, `sandbox.exec`, `changes.import|review|apply|reject`; события `sandbox_*`; `workspace.write` возвращает `action_id`.
- `asgend-cli sandbox …`; разрешения Connector'ов `sandbox.read` и `sandbox.control`.
- Конфигурация: `[server] mode = local|relay|both`; `[sandbox] checkpoint_actions`, `checkpoint_retention`, `exec_timeout_ms`, `max_processes`, `cgroup_parent`, `allow_commands`, `deny_commands`, `read_paths`, `import_roots`.
- Документация `docs/SANDBOX.md`; тесты `sandbox_unit`, `sandbox_acceptance`, `performance_sandbox_checkpoint_smoke`.

### Изменено
- Каждое действие агента (вызов MCP-функции или возможности Connector'а) и каждая запись в рабочую папку задачи чекпоинтятся до и после.
- MCP-лаунчер использует Landlock и seccomp из общей библиотеки.
- В режиме `relay` демон не исполняет команды и не меняет песочницы.

## Фаза 6b спецификации v4 — asgend-mcp-ui (2026-12-02)

### Добавлено
- `asgend-mcp-ui`: снимки вкладок и строки статуса Connector'ов для моделей — `ui_list_surfaces`, `ui_capture`, `ui_capture_sequence`, `ui_capture_diff`, `ui_snapshot_tree`, `ui_render_headless`, `ui_interact`; `--allow`, маскирование, пределы, аудит.
- Offscreen-рендер `src/ui_render` (подмножество HTML, сетка ячеек, Catppuccin, встроенный шрифт DejaVu Sans Mono, PNG, diff, семантическое дерево с проблемами доступности); генератор шрифта `scripts/gen_ui_font.py`.
- Connector SDK: разрешение `ui.surface`, запросы хоста `ui.surface.describe` и `ui.surface.capture`; операция демона `ui_surface` (`ui.surface.get`); `asgend-connector panels`.
- Документация `docs/MCP-UI.md`, рецепт `visual_check.md`; тесты `ui_render_unit`, `asgend_mcp_ui`, `mcp_ui_agent_loop`.

### Изменено
- `asgend-mcp` построен на общем протокольном ядре `asgend-mcp/mcp_server.c`.

## Фаза 6 спецификации v4 — Connector runtime и SDK (2026-12-02)

### Добавлено
- Connector runtime: манифесты в `[connectors] dirs`, одобрение (`connector.list/approve/revoke/reload`, `asgend-cli connector …`), токены, integrity, deny-by-default разрешения, транспорты process/external/library, супервизор с health и перезапуском, журнал `connectors/audit.jsonl`.
- Точки расширения: вкладки (`ui.panel.*`), команды, элементы статуса, обработчики файлов, хуки оркестратора (`pre_classify` … `on_complete`), ноды (`node.provide`, `api_type = "connector"`), функции для агентов (`capability.provide`, `cap__…`), knowledge/skills, источники и приёмники задач.
- Клиентские операции: `ui.panels.list`, `ui.commands.list`, `ui.status.list`, `ui.file.open`, `ui.command.execute`; события `connector.*` под task id `_connectors`; события задач `connector_hook`, `connector_hook_failed`, `task_blocked`, `task_rewritten`.
- Connector SDK: схемы (`connector-sdk/schemas`), библиотеки Python/TypeScript/C, C ABI `asgend_connector.h`, 11 примеров, программа `asgend-connector` (`new`, `check --json`, `test`).
- Документация `docs/connector-sdk/` для людей и `agents/` для LLM-агентов (AGENTS.md, llms.txt, llms-full.txt, 10 рецептов, схемы, errors.md, checklist.md), генератор `scripts/gen_connector_docs.py`, skills `skills/connector_sdk/*`, MCP-ресурсы `asgend://docs/connector-sdk/...` в `asgend-mcp` (`--docs`).
- Секция конфигурации `[connectors]`; валидатор JSON Schema `src/jsonschema.c`.
- Тесты `jsonschema_unit`, `connector_runtime_acceptance`, `connector_sdk_examples`, `connector_tool`, `connector_docs`.

### Изменено
- `asgend-cli` — встроенный Connector `builtin.cli`; его можно отключить и заменить.
- Задача, заблокированная хуком, не повторяется.
- `asgend-mcp`: приоритет `task_submit` — 0..9, как у демона.

## Фаза 5 спецификации v4 — MCP полностью (2026-12-02)

### Добавлено
- Клиент MCP `2026-07-28`: `input_required` (roots, sampling, elicitation с брокером форм; RPC `mcp.elicitations`, `mcp.elicitation.respond`), `progressToken` и событие `mcp_progress`, `subscriptions/listen`, живое обновление каталога функций по `tools/list_changed` и `ttlMs`, подписки `subscribe_resources`, `notifications/cancelled` при отмене (stdio и HTTP).
- OAuth 2.x для Streamable HTTP: `mcp.servers[].oauth` (`client_credentials`, `authorization_code` с PKCE S256 и динамической регистрацией), RPC `mcp.authorize`, refresh, токены в `<asgend_home>/oauth/`.
- Настройки сервера MCP: `allow_sampling`, `allow_elicitation`, `elicitation_timeout_seconds`, `subscribe_resources`, `oauth`.
- `mcp_status`: `health`, `protocol_version`, `stateless`, `listening`, `functions`, `list_changes`, `resource_updates`, `restarts`, `capabilities`, `last_error`, `oauth`.
- Сервер `asgend-mcp` (stdio и Streamable HTTP): функции задач и `asgend_dispatch`, ресурсы `asgend://…`.
- Тесты `mcp_conformance`, `asgend_mcp_conformance` (официальный SDK, пропуск без него) и `mcp_oauth`.

### Исправлено
- Вызов MCP дольше 100 мс внутри задачи завершался ошибкой «Connection timed out».

## Фаза 4 спецификации v4 — пайплайн задачи и `asgend.dispatch` (2026-12-01)

### Добавлено
- Поток по классу: `low` без декомпозиции и формализации (`loops_skipped`), `medium` с формализацией, `high` с плотным опросом (`decompose_dense.md`) и финальной проверкой (`final_verification`).
- Formalization loop (`src/formalize.c`): подзадачи с контрактом `{inputs, outputs, acceptance, constraints}` и зависимостями (`formalize.md`), тир каждой — decision-моделью (`route_agent.md`, параллельно), разбиение интеллектуальных подзадач для слабого тира (`check_downscale.md`, событие `downscale_checked`), гибкий агент на подзадачу (`subtask_profile_selected`), событие `formalization_completed`.
- Результат подзадачи `{solved, result, compaction}`; compaction зависимостей передаётся подзадаче.
- `asgend.dispatch` (JSON-RPC, операция `dispatch`).
- Тест `task_pipeline_acceptance`; unit-тесты контрактов и детерминированной формализации.

### Изменено
- Промпты этапов декомпозиции — файлы `instructions/decompose_*.md`.
- Поле результата `formalization` теперь — подзадачи с контрактами и профилями; запись процесса — `formalization_record`; для `high` — `verification`.
- Эвристика классификации понимает заглавную кириллицу.

## Фаза 3 спецификации v4 — оркестратор и гибкий агент (2026-12-01)

### Добавлено
- Классификация задачи: класс `low`/`medium`/`high`, тип из `instructions/task_types/`, тир — по `classify_task.md` с проверкой JSON и эвристикой; событие `task_classified`.
- Гибкий агент: четыре параллельные выборки decision-модели (`select_skills`, `select_system_prompt`, `select_mcp`, `select_knowledge`) с `{{FILES}}` из живых каталогов, JSON Schema в `{{OUTPUT_SCHEMA}}`, повторами и откатом на BM25; событие `profile_selected`, поля `classification` и `profile` в результате.
- Встроенные шаблоны инструкций (раскладываются в `instructions/` без перезаписи), `agent_base.md`, `check_downscale.md`, `route_agent.md`; секция `[orchestrator]`.
- Описания MCP-серверов `mcp/<server>.md`; MCP-функции выдаются агенту только для серверов, выбранных `select_mcp`.
- Тесты `orchestration_unit` (с бенчмарком каталога) и `flexible_profile_acceptance`.

### Изменено
- Каталог `tools/` → `mcp/` (`mcp/artifact_workspace`), `paths.tools_dir` → `paths.mcp_dir` (старое имя принимается).
- События `tool_started`/`tool_completed`/`tool_call_stream_delta` → `function_call_started`/`function_call_completed`/`function_call_delta` (ключ `function`).
- Модель исполнителя выбирается по тиру классификации; декомпозиция `medium`/`high` — на тире `high`; decision-модель получает 4 параллельных слота.
- История сессии хранит компактную запись результата.

### Удалено (в `legacy/`)
- Заранее созданные агенты: `config/agents`, `src/agents.c`, RPC `list_agents`/`agents.list`, `GET /api/agents`, редактор агентов веб-панели; `paths.agents_dir` игнорируется.
- Встроенные функции `echo`, `current_time`, `knowledge_search`; постоянный индекс ресурсов `.asgend_mem/resources.sqlite3`.

## Фаза 2 спецификации v4 — ноды, рантайм, планировщик памяти (2026-12-01)

### Добавлено
- Модуль планировщика памяти `src/memplan.c` (`include/memplan.h`): KV-cache по формуле `2·layers·kv_heads·head_dim·bytes` с раздельными типами K/V (f32…q4_0), резерв ОС, единый пул UMA (carve-out учитывается один раз, GTT — никогда), потолки parallel по тирам, авто-контекст, выбор плана (parallel → контекст), выбор жертв LRU.
- Определение UMA для Tegra/Jetson; секция `[memory]` (`reserve_mb`, `gpu_mode`, `keep_loaded`, `max_context_tokens`) и `[memory.simulate]` (фиксированный профиль машины); `SIGHUP` перечитывает `[memory]` без перезапуска.
- Модели остаются загруженными после задачи (`keep_loaded = true`); при нехватке памяти простаивающие модели вытесняются по LRU, занятые и `start_at_boot` — никогда. Ручной `model.start` использует то же вытеснение.
- Поля моделей `capabilities` (text, vision, audio, any-to-any, embedding, stt), `loaded_ram_mb`, `loaded_vram_mb`, `last_used_tick`; объект `planner` в снимке ресурсов.
- Тесты: `memplan_unit` (UMA/дискретная GPU, OOM, LRU, смешанная очередь тиров: 6 холодных стартов против 14) и `memory_eviction_e2e` (вытеснение в работающем демоне на симулированных 7000 МБ UMA, закреплённая модель, `SIGHUP`).

### Изменено
- Модель больше не останавливается после каждой задачи (прежнее поведение — `keep_loaded = false`).

### Исправлено
- `asgend-memory`: use-after-scope при записи ошибки хэширования файла в индекс (найдено ASan).
- Debug/ASan-сборка: MCP-серверы не запускались из-за `RLIMIT_AS` в дочернем процессе до `execve`; в ASan-сборке этот лимит не ставится.

## Фаза 1 спецификации v4 — каркас, конфигурация, протокол, mock-LLM (2026-12-01)

### Добавлено
- Спецификация (`docs/spec/ASGEND_PROMPT.md`), нормативная схема (`diagrams/asgend_architecture.drawio`), журнал решений `docs/DECISIONS.md`, карта фаз `docs/PHASES.md`.
- Конфигурация TOML: собственный парсер/сериализатор подмножества TOML 1.0 (`src/toml.c`) с ошибками `строка:столбец`; `~/.config/asgend/config.toml` и `nodes/models.toml`; порядок поиска конфигурации; `agent-orchestrator --init-config [DIR]` создаёт структуру каталогов §3; редактор конфигурации и включение/выключение моделей сохраняют TOML. Ключ `[ui] mode = "normal" | "debug"` (отдаётся в `system.health`).
- Протокол JSON-RPC 2.0 на TCP и Unix-сокете: постоянные соединения, `session.authenticate`, пакеты, уведомления, коды ошибок, `system.methods`; поток событий `events.subscribe` с глобальным курсором `event_id` и фильтром типов. Формат `{"op": …}` оставлен как слой совместимости.
- Встроенная детерминированная модель `api_type = "mock"`: ответ идёт через настоящий парсер SSE (thinking, вызовы, несколько вопросов за раз, этапы декомпозиции).
- Тесты: `toml_config_unit` (C) и `jsonrpc_protocol_mock_acceptance` — приёмка фазы: задача по TCP/UDS → mock-агент → результат и поток событий.
- CMake: `-Werror` по умолчанию, Debug-сборка с ASan/UBSan.


## Не выпущено — очистка и исправления (2026-11-29)

### Исправлено
- Утечки памяти в `orchestrator_execute`: на ряде путей ошибки (сбой агента, ошибка сериализации результата, нехватка памяти) не освобождались сохранённый чекпоинт и объекты стадий декомпозиции.
- Тест безопасности Control Plane не импортировался: `scripts/smoke_control_plane_load.py` находил соседний модуль только при прямом запуске.
- Граничный случай HTTP: запрос с заголовками почти максимального размера и максимальным телом отклонялся как «malformed» вместо 413.
- `GET /api/tasks/<id>/events` игнорировал `after_id` (разбор сдвигался на один символ), поэтому веб-панель при каждом опросе получала и дублировала всю историю событий. Параметры `after_id` и `limit` теперь разбираются по именам; добавлен регрессионный тест.
- Ядро падало при запуске в сборках с `_FORTIFY_SOURCE` (`*** buffer overflow detected ***`): `realpath()` для пути конфигурации писал в буфер размером 1024 байта вместо `PATH_MAX`. Теперь используется `realpath(path, NULL)` с проверкой длины.
- Управляемая модель и LSP-сервер запускались в неверном каталоге, если `working_directory` / `root_dir` недоступен: ошибка `chdir()` игнорировалась. Теперь дочерний процесс завершается с кодом 126 и сообщением в лог.
- `POST /api/tasks/<id>/files` с неизвестным `action` возвращал 404 вместо 400.
- Фильтр `GET /api/tasks?status=` находил подстроку `status=` в любом параметре запроса; теперь параметры разбираются по именам.
- Service worker веб-панели отдавал устаревший интерфейс из кеша после обновления; теперь стратегия network-first с офлайн-откатом.
- CTest ссылался на отсутствующие скрипты `benchmark_memory_extractors.py` и `benchmark_memory_embedding_pipeline.py`.
- Устранены предупреждения компилятора `-Wunused-result`.

### Добавлено
- HTTP API веб-панели: `POST /api/tasks/<id>/retry` и `GET /api/dead_letters`.
- Новая веб-панель (GUI агента) в минималистичном тёплом стиле: боковая панель с недавними задачами, чат по центру с большим полем ввода, свёрнутые шаги оркестратора, выезжающая панель файлов и плана; страницы очереди, Cowork и настроек. Первоначальная переработка: рабочее пространство из трёх колонок с поиском задач, чатом с потоковым выводом и редактором файлов; очередь с dead letters и повтором; Cowork; настройки с визуальными редакторами моделей, узлов и агентов вместо цепочек `prompt()`, отдельной вкладкой JSON; светлая/тёмная темы, адаптивная вёрстка.
- `FEATURES.md` — полный перечень функций; `docs/README.md` — указатель документации.
- Браузерная регрессия интеграционного теста находит Chromium из Playwright (`/opt/pw-browsers`) или по `ASGEND_CHROMIUM`.

### Переработано
- `src/server.c`: HTTP-разбор, маршрутизация (таблицы статики и действий, общие сопоставители путей), слушатели, цикл приёма соединений, воркеры и `server_run` переписаны небольшими функциями с единым путём очистки.
- `src/memory/http.c` — общий HTTP-клиент модуля памяти вместо четырёх копий кода libcurl в эмбеддингах, обогащении, планировщике и реранкере; `graph.c` переписан; единый путь очистки в `embed`, синхронизации чанков, `query` и пометке удалённых файлов.
- `orchestrator_execute` разбит на функции `TaskRun`.
- `Store._tx` узла переписан через `contextlib.contextmanager`.

### Удалено
- Неиспользуемые функции C (`llm_chat`, `model_available`, `server_request_stop`, `asgend_tui_question_active`), прототипы без реализации (`mcp_list_resources`, `mcp_read_resource`, `mcp_list_prompts`, `mcp_get_prompt`, `runtime_signal_stop`), неиспользуемые макросы и поле структуры; внутренние функции сделаны `static`.
- Неиспользуемый код Python: методы `count_commands`, `all_tasks`, `Config.redacted`, `redact_db_url`, `open_for`, `LlamaServerRunner.health`, псевдоним `LFM3OmniRunner`, константы, импорты и переменные; дубликат `_consteq`.
- Исторические отчёты итераций, аудитов и бенчмарков (`IMPLEMENTATION-STATUS-*`, `docs/*AUDIT*`, `docs/PERFORMANCE_*`, логи CTest), каталог `artifacts/` с бинарными результатами бенчмарков, архив `asgend-flutter-native-final.tar.gz` и одноразовые скрипты этапов аудита.

## 1.0.0 — 2026-10-22

Первый стабильный релиз. См. [docs/RELEASE_NOTES_1.0.0.md](docs/RELEASE_NOTES_1.0.0.md).
