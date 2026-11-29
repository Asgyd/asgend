# ASGEND — перечень функций

Полный справочник возможностей ASGEND `1.0.0`: ядро-оркестратор, веб-панель, CLI/TUI, индекс памяти проекта, удалённый Control Plane, Execution Node, голосовой шлюз и клиенты. Подробности протоколов — в [docs/](docs/README.md).

Содержание:

1. [Ядро `agent-orchestrator`](#1-ядро-agent-orchestrator)
2. [RPC-протокол ядра (TCP / Unix-сокет)](#2-rpc-протокол-ядра)
3. [Веб-панель (GUI агента)](#3-веб-панель-gui-агента)
4. [HTTP API веб-панели](#4-http-api-веб-панели)
5. [Консольный клиент `asgend-cli` (TUI и строковый режим)](#5-консольный-клиент-asgend-cli)
6. [Индекс памяти проекта `asgend-memory`](#6-индекс-памяти-проекта-asgend-memory)
7. [Модели, узлы и агенты](#7-модели-узлы-и-агенты)
8. [Инструменты, MCP и LSP](#8-инструменты-mcp-и-lsp)
9. [Безопасность и изоляция](#9-безопасность-и-изоляция)
10. [Control Plane (`server/`)](#10-control-plane-server)
11. [Execution Node (`node_agent/`)](#11-execution-node-node_agent)
12. [Голосовой шлюз Cowork (`voice_gateway/`)](#12-голосовой-шлюз-cowork-voice_gateway)
13. [Клиенты Qt, Flutter, Android](#13-клиенты-qt-flutter-android)
14. [Сборка, установка, тесты, скрипты](#14-сборка-установка-тесты-скрипты)

---

## 1. Ядро `agent-orchestrator`

Исполняемый файл на C11 (`src/`), запускается как `agent-orchestrator -c config/config.json`.

| Функция | Описание |
|---|---|
| Запуск сервера | `-c PATH` — конфигурация, `--check-config` — только проверить конфиг и выйти, `--version` — версия. |
| Транспорты | TCP JSON-line API (`server.host:port`, по умолчанию `127.0.0.1:8765`) и Unix-сокет `0600` с проверкой UID peer (`server.unix_socket`). Опциональный общий секрет `server.auth_token`. |
| Устойчивая очередь | SQLite/WAL: задача фиксируется до подтверждения, атомарно выдаётся worker-потоку, переживает рестарт. |
| Приоритеты | Целые `0..9` (9 — срочный), aging (`runtime.priority_aging_seconds`) защищает низкие приоритеты от голодания. |
| Идемпотентность | `idempotency_key` уникален в базе: повторная отправка возвращает ту же задачу (`duplicate: true`). |
| Повторы | Экспоненциальный backoff 1/2/4/8/16/30 с; `runtime.max_retries`. Исчерпавшие попытки задачи попадают в dead letters и возвращаются в очередь вручную (`retry_task`). |
| Отмена | Задача в очереди отменяется сразу; выполняемая получает `cancel_requested`. Активные HTTP-запросы к LLM и MCP прерываются через progress callback, MCP stdio проверяет отмену при ожидании. |
| Оркестрация | Выбор агента → анализ задачи → трёхэтапная декомпозиция с проверкой качества → формализация этапов с критериями приёмки → исполнение этапов → сбор результата. Заголовок задачи генерирует модель (иначе — безопасный короткий вариант из текста). |
| Уточняющие вопросы | Агент/оркестратор может перевести задачу в `waiting_input` с одним или несколькими вопросами (с вариантами ответа). Ответ — операция `answer`, после чего выполнение продолжается. |
| Сессии | `session_id` связывает задачи; задача-продолжение получает контекст предыдущих задач сессии. |
| События задачи | Упорядоченный журнал событий (статусы LLM, стриминг ответа, размышления как прогресс без текста, вызовы инструментов, этапы, ошибки) с курсором `after_id`. |
| Рабочая папка задачи | Изолированный каталог `$ASGEND_TASKS/<task_id>`: просмотр, чтение/запись текстовых файлов до 1 МиБ, потоковое чтение больших файлов, бинарное чтение, перечень артефактов с SHA-256 и MIME. |
| План (To-do / Goals) | Общие и привязанные к задаче списки дел и целей; long-poll уведомления об изменениях (`plan_wait`). |
| Выбор ресурсов | Локальная синхронизация `skills/`, `system_prompts/`, `tools/`, `knowledge/` в `.asgend_mem/resources.sqlite3` (hash-sync + FTS5/BM25) и подбор релевантных документов для каждого этапа. Allow-list агента не расширяется. |
| Память проекта в контексте | Автоматический BM25 (или гибридный, если настроены embeddings) поиск по проекту и подмешивание найденных фрагментов в контекст модели. |
| Управление моделями | Реестр LLM и decision-моделей, запуск/остановка управляемых процессов, включение/выключение, запуск по требованию и при старте, health-check, выгрузка после использования. |
| Конфигурация на лету | Чтение/сохранение `config.json`, `models.json`, `agents/*.json` с валидацией; безопасное частичное обновление allow-listed настроек; признак `restart_required`. |
| Graceful shutdown | Активные задачи завершают текущий шаг, невыданные возвращаются в очередь без расхода попытки; управляемые модели и MCP-процессы останавливаются. |

Статусы задачи: `queued`, `running`, `waiting_input`, `completed`, `completed_without_model`, `failed`, `cancelled`.

## 2. RPC-протокол ядра

Один JSON-объект на соединение, завершённый `\n`; ответ — один объект с `ok`. Полный контракт: [docs/PROTOCOL.md](docs/PROTOCOL.md).

| Группа | Операции |
|---|---|
| Служебные | `ping`, `health` |
| Задачи | `submit`, `list_tasks`, `status`, `events`, `answer`, `cancel`, `dead_letters`, `retry_task` |
| Агенты и ресурсы | `list_agents`, `resources`, `mcp_status`, `lsp_diagnostics` |
| Модели | `models`, `model_enable`, `model_disable`, `model_start`, `model_stop` |
| Конфигурация | `config_get`, `config_save`, `config_update_settings` |
| План | `plan_list`, `plan_add`, `plan_update`, `plan_delete`, `plan_wait` |
| Рабочая папка | `workspace_list`, `workspace_read`, `workspace_write`, `workspace_read_chunk`, `workspace_read_bytes`, `artifact_list` |

## 3. Веб-панель (GUI агента)

Каталог `ui/` (`index.html`, `app.js`, `style.css`, PWA-манифест, service worker). Включается `ui.enabled: true`, слушает только loopback (`ui.port`, по умолчанию `8766`), требует токен `ui.auth_token`. Без сборки и внешних зависимостей; тёмная и светлая темы; адаптивная вёрстка до ширины телефона; устанавливается как PWA.

**Рабочее пространство** (вкладка по умолчанию) — три колонки:

- Список задач с поиском по названию/ID и статусами; кнопка «+» — новая задача.
- Чат задачи: сообщения пользователя и агента (Markdown), потоковый вывод ответа модели, сворачиваемые шаги оркестратора, вызовы инструментов, прогресс размышлений модели без раскрытия их текста, ошибки. Дубли «стрим + итоговое сообщение» не показываются.
- Заголовок задачи: название, ID, статус, рабочая папка; кнопки «Отменить» (активные), «Повторить» (failed), «Закрыть».
- Форма быстрого создания задачи (когда задача не выбрана) и форма продолжения в той же сессии (Ctrl+Enter — отправка).
- Диалог уточняющих вопросов: несколько вопросов сразу, варианты ответа кнопками и свободный текст; кнопка «Ответить на вопрос» для задач в `waiting_input`.
- Панель «Файлы»: навигация по рабочей папке, создание файла, редактор с индикатором «Сохранено / Не сохранено», Ctrl+S, защита от потери несохранённых правок (при смене файла, папки, задачи, отправке задачи, закрытии вкладки), корректная обработка правок, сделанных во время сохранения.
- Панель «План»: To-do и цели текущей задачи (или общие), отметка выполнения, удаление.

**Очередь задач:**

- Метрики: в очереди, выполняются, ждут ответа, завершены, ошибки, число worker-потоков.
- Форма новой задачи: описание, сессия, приоритет 0–9, выбор агента (или автовыбор).
- Таблица последних 100 задач с фильтром по статусу, эффективным приоритетом, попытками; действия «Отменить» и «Повторить».
- Dead letters: задачи с исчерпанными попытками, последняя ошибка, «Вернуть в очередь».

**Cowork** (голосовой посредник):

- Диалог с посредником через шлюз `127.0.0.1:8788`: текст, запись голоса из браузера, вложения (аудио/изображения/видео до 24 МиБ), передача выделенного текста/кода.
- Версионированный отчёт (Markdown) с озвученным ответом; задача попадает в очередь только после явного подтверждения ревизии.
- Файлы проекта текущей задачи: список артефактов, предпросмотр текста/HTML (в изолированном iframe), изображений, видео, аудио, PDF; редактирование и сохранение текстовых файлов; передача фрагмента в отчёт.

**Настройки** (черновик в браузере → «Сохранить конфигурацию» записывает файлы `config/`):

- Модели: карточки LLM и decision-моделей с runtime-состоянием, ошибкой и путём к логу; включение/выключение, запуск/остановка управляемых процессов, удаление; форма добавления модели со всеми полями профиля и валидацией (модальности, роль, HTTPS для интернет-узлов).
- Узлы: локальный/LAN/интернет-узлы, привязанные модели, включение/выключение, удаление, форма добавления (ключ API — только через имя переменной окружения).
- Агенты: список профилей и форма редактирования (название, описание, модель, system prompt, инструменты, skills), добавление и удаление.
- JSON: прямое редактирование `config.json`, `models.json` и массива агентов с проверкой синтаксиса.
- Ресурсы: пути индексов и каталогов, файлы skills / system prompts / tools / knowledge / инструкций.
- Индикатор «Синхронизировано / Черновик не сохранён / Нужен перезапуск»; «Перечитать с диска».

**Общее:** индикатор подключения, ручное обновление, автообновление (очередь и чат — 2,5 с, модели и план — 10 с, пауза в фоновой вкладке), смена токена, запоминание вкладок и открытой задачи в пределах сессии браузера.

## 4. HTTP API веб-панели

Все `/api/*` требуют заголовок `X-AO-Token`; проверяется `Host` (защита от DNS rebinding); строгий CSP; статические файлы отдаются с `Cache-Control: no-store`.

| Метод и путь | Назначение |
|---|---|
| `GET /`, `/assets/app.js`, `/assets/style.css`, `/manifest.webmanifest`, `/sw.js`, `/icon-*.png` | Статика панели (без токена) |
| `GET /api/health` | Счётчики задач и состояние ядра |
| `GET /api/agents` | Профили агентов |
| `GET /api/tasks?status=` | Последние 100 задач |
| `POST /api/tasks` | Создать задачу (`task`, `priority`, `session_id`, `agent`, `idempotency_key`) |
| `GET /api/tasks/<id>` | Статус и результат задачи |
| `GET /api/tasks/<id>/events?after_id=&limit=` | События задачи |
| `POST /api/tasks/<id>/answer` | Ответ на уточнение |
| `POST /api/tasks/<id>/cancel` | Отмена |
| `POST /api/tasks/<id>/retry` | Повтор failed-задачи |
| `POST /api/tasks/<id>/files` | Файлы: `action` = `list`, `read`, `write`, `read_bytes`, `artifact_list` |
| `GET /api/dead_letters` | Задачи с исчерпанными попытками |
| `GET /api/plan?scope_id=&kind=`, `POST /api/plan` | План: `action` = `add`, `update`, `delete` |
| `GET /api/configs`, `PUT /api/configs` | Чтение и сохранение конфигурации |
| `GET /api/models` | Runtime-статус моделей и узлов |
| `POST /api/models/{llm\|decision}/<id>/{start\|stop\|enable\|disable}` | Управление моделью |
| `GET /api/resources` | Каталог ресурсов |

## 5. Консольный клиент `asgend-cli`

`asgend-cli [--host HOST] [--port PORT] [--token TOKEN] [--no-tui]`; токен лучше передавать через `ASGEND_TOKEN` или скрытый ввод.

- **Полноэкранный TUI** (на терминале): панели задач, ленты событий и файлов/целей; навигация стрелками/`j`,`k`, `Tab`, мышь (клик, выделение, колесо, горизонтальная прокрутка); `n` — новая задача, `o` — открыть по ID, `s` или `/session` — выбрать задачу, `c` — отмена, `r` — обновить, `t`/`g` — добавить To-do/Goal, `d` — отметить пункт, `p` — переключить Files/Goals, `b` — родительский каталог, `e` — редактировать файл во внешнем `$VISUAL`/`$EDITOR` (до 1 МиБ), `1`/`2` — раскрыть/свернуть плитки, `3` — динамика, `h` — состояние ядра, `m` — модели, `q` — выход. Потоковый просмотр больших файлов, живые уведомления плана у нескольких клиентов одновременно.
- **Строковый режим** (`--no-tui` или не-TTY): меню — список задач, создать задачу и открыть чат, чат по ID, состояние ядра, модели и узлы, отмена; в чате — ответы на вопросы, `/cancel`, спиннер прогресса.

## 6. Индекс памяти проекта `asgend-memory`

Библиотека `asgend_memory` и CLI. База — `<ROOT>/.asgend_mem/index.sqlite3`; исходные файлы не изменяются, symlink и другие ФС по умолчанию не обходятся. Подробно: [docs/MEMORY_INDEX.md](docs/MEMORY_INDEX.md).

| Команда | Назначение |
|---|---|
| `scan ROOT [--verify] [--max-file-size B]` | Инкрементальное индексирование: SHA-256, снимки, события add/modify/delete/rename |
| `verify ROOT` | Принудительный пересчёт хешей |
| `extract ROOT` | Извлечение текста: UTF-8, Markdown с OKF frontmatter, PDF (FlateDecode), DOCX/XLSX/PPTX (с защитой от zip-bomb) |
| `enrich ROOT` | Заголовки/описания/метаданные документов через decision- и generation-модели (возобновляемо, параллельно) |
| `embed ROOT [--chunks]` | Векторные представления документов и фрагментов через OpenAI-совместимый endpoint |
| `chunk ROOT` | Фрагменты с точными byte/line координатами |
| `query ROOT QUERY …` | Гибридный поиск (BM25 + cosine), фильтры `--type/--tag/--path-prefix/--metadata`, бюджет контекста, `--lexical-only`, `--exact-vectors`, экспериментальные `--plan` и `--rerank` |
| `graph ROOT` | Граф ссылок между документами (Markdown/wiki-ссылки, include) |
| `ann-index ROOT` | ANN-индекс LSH16 для больших корпусов (≥5000 векторов) |
| `status`, `stats`, `events`, `gc [--vacuum]` | Состояние, детальная статистика, журнал изменений, сборка мусора |

Оценка качества: `scripts/evaluate_memory_retrieval.py` (Precision/Recall/MRR/nDCG, сравнение с `--plan`), `scripts/benchmark_memory_vectors.py`, `scripts/benchmark_memory_ann_quality.py`.

## 7. Модели, узлы и агенты

- **Реестр моделей** (`config/models.json`): списки `models` (LLM) и `decision_models`, `nodes`, `defaults` (`model_id`, `decision_model_id`, `analysis_model_id`).
- **Профиль модели:** API (`openai_compatible` со стримингом SSE или `systemone`), `base_url`, `model_name`, роль (`general`, `multimodal`, `voice_interpreter`), модальности входа/выхода, tier, оценки RAM/VRAM, тайм-ауты (запуск, остановка, запрос, первый токен, простой потока, общий лимит), temperature, API-ключ из переменной окружения (`api_key_env`).
- **Управляемые процессы:** `executable`, `model_path`, `args`, `working_directory`, `port`, `health_url`, лог; адаптер `llama_server_openai_compatible` (llama-server) с автоматическими аргументами; `auto_start`, `start_at_boot`.
- **Узлы:** `local`, `lan`, `internet` (только HTTPS), общий endpoint и health URL, включение/выключение узла блокирует привязанные модели.
- **SSE-устойчивость:** watchdog первого токена и простоя, восстановление после частичного обрыва, корректная обработка HTTP-ошибок, некорректного JSON и отсутствия `[DONE]`; ошибки провайдера не раскрывают секреты.
- **Агенты** (`config/agents/*.json`): `id`, `name`, `description`, `system_prompt`, `model_id`, allow-list `tools`, список `skills`. Профиль по умолчанию — `generalist`.

## 8. Инструменты, MCP и LSP

- Встроенные инструменты: `echo`, `current_time`, `knowledge_search`, `lsp_diagnostics`.
- **MCP:** stdio (`initialize`, `tools/list`, `tools/call`) и Streamable HTTP; алиасы `mcp__<server>__<tool>`; supervisor перезапускает упавший stdio-процесс с backoff 1–30 с; плейсхолдеры `$PROJECT_ROOT`, `$ASGEND_TASKS` в аргументах и путях записи.
- **MCP `artifact_workspace`** (`tools/artifact_workspace/server.py`): `list_workspace_files`, `read_workspace_file`, `write_workspace_file`, `create_office_file` (DOCX/XLSX/PPTX/PDF из JSON-спецификации), `render_and_inspect` (скриншот PDF/Office/HTML/кода в режимах desktop/tablet/mobile для визуальной самопроверки агента).
- **Проверка безопасности команд** и детектор зацикливания агента (события `command_safety_check`, `agent_loop_detected`).
- **LSP:** диагностика файлов проекта через настроенный языковой сервер (JSON-RPC).

## 9. Безопасность и изоляция

- Unix-сокет `0600`, проверка UID peer и прав каталога; токены сравниваются за постоянное время.
- Веб-панель: только loopback, отдельный токен, проверка `Host`, CSP `script-src 'self'`, `X-Frame-Options: DENY`, `no-referrer`, токен хранится только в `sessionStorage`.
- MCP-процессы: лимиты CPU/RAM/размера файлов/дескрипторов, сброс root до `nobody`, `no_new_privs`, seccomp-запрет сети (включая `io_uring`), Landlock (чтение — системные пути и явно указанные, запись — временный каталог), отдельный рабочий каталог, очищенное окружение.
- Файловые операции рабочей папки: только относительные пути, запрет `..`, симлинков (`O_NOFOLLOW` на каждом компоненте), спецфайлов, лимиты размера.
- Строгий JSON-парсинг запросов, лимиты размера и числа соединений, тайм-ауты.

## 10. Control Plane (`server/`)

Python-сервис (`python -m asgend_cp`) для удалённой работы через HTTPS; PostgreSQL или SQLite; Docker Compose с NGINX TLS. Подробно: [docs/REMOTE_CONTROL_PLANE.md](docs/REMOTE_CONTROL_PLANE.md), [server/DEPLOYMENT.md](server/DEPLOYMENT.md).

- CLI: `serve`, `migrate [--status] [--target N]`, `admin create-workspace|create-user|issue-token|add-member|list|revoke-token`, `cleanup`, `backup --out`, `restore --from [--verify-only] [--force]`, `verify-artifacts`, `healthcheck [--ready]`.
- Пользовательский API `/v1`: `health`, `ready`, `metrics` (Prometheus), `me`, `auth/logout`, pairing-коды и их погашение, узлы (список, enrollment, revoke), задачи (создание, список, статус, события, ответ, отмена, повтор, команды, артефакты), события workspace (long-poll), артефакты и одноразовые download-тикеты (Range), участники и роли (RBAC), аудит.
- API узлов: `enroll`, `heartbeat`, `token/rotate`, `commands/lease` + `ack`, `events`, `tasks/<id>/snapshot`, резюмируемая загрузка артефактов с проверкой SHA-256.
- Надёжность: версионированные миграции, outbox команд с lease/redelivery/TTL, дедупликация событий по `seq` с обнаружением разрывов, квоты и retention, rate limiting, редактирование секретов в логах, скрипты `backup.sh`, `restore.sh`, `compose_drill.sh`.

## 11. Execution Node (`node_agent/`)

`asgend-node enroll --server URL --code … --name …` и `asgend-node run [--once]`: регистрирует машину с локальным ядром в Control Plane, получает команды (submit/answer/cancel/retry) с локальной дедупликацией, пересылает события ядра с `seq` и офлайн-буфером, загружает артефакты рабочей папки (`artifact_list` + `workspace_read_bytes`) с проверкой SHA-256, ротирует токен.

## 12. Голосовой шлюз Cowork (`voice_gateway/`)

HTTP-сервис на `127.0.0.1:8788` между веб-панелью и мультимодальной моделью (LFM3-Omni через llama-server): `GET /health`, `POST /v1/sessions`, `POST /v1/sessions/<id>/turn` (текст, выделения, аудио/изображения/видео → версионированный отчёт и, при наличии, озвучка WAV), `POST /v1/sessions/<id>/confirm` (отправка подтверждённой ревизии в очередь ядра). Подробно: [docs/COWORK_VOICE_MODE.md](docs/COWORK_VOICE_MODE.md).

## 13. Клиенты Qt, Flutter, Android

Подробно: [docs/CLIENTS.md](docs/CLIENTS.md).

- **Qt 6 (Linux)** `clients/asgend_qt/`: профили подключения (локальный сокет, loopback TCP, удалённый HTTPS с pairing), хранилище учётных данных, задачи и события, ответы на вопросы, cancel/retry, dead letters, загрузка артефактов с проверкой SHA-256; пакеты TGZ/DEB/RPM.
- **Flutter (Android/Linux)** `clients/asgend_flutter/`: задачи и чат, вопросы с вариантами, продолжение сессии, узлы и модели (enable/disable/start/stop), профили агентов, рабочее пространство, Cowork, режим Control Plane (pairing-код или QR `asgend-pair://`), загрузка артефактов.
- **Нативный Android (Kotlin)** `clients/asgend_android/`: локальный и удалённый режимы, задачи, события, вопросы, артефакты.

## 14. Сборка, установка, тесты, скрипты

- Сборка: `cmake -S . -B build && cmake --build build` или `make`; опция `-DENABLE_SANITIZERS=ON` (ASan/UBSan).
- Установка: `install.sh` (бинарники, конфиги, UI; обновляет файлы UI, сохраняя пользовательские).
- Тесты: `ctest --test-dir build` — интеграционный сценарий ядра и веб-панели (включая браузерную регрессию через Playwright, если доступны Chromium и Python-пакет `playwright`), контракты RPC и HTTP, атомарность и fault-injection БД, MCP-изоляция, SSE, CLI/TUI, память проекта, голосовой шлюз, Control Plane + Execution Node e2e, smoke-бенчмарки.
- Контракты API: `contracts/v1/` (OpenAPI 3.1, JSON Schema, примеры, машина состояний), проверка — `tests/contracts/`.
- Релизные гейты: `release/*.json`, `scripts/check_release_readiness.py`.
- Скрипты производительности: `scripts/benchmark_*.py`, `scripts/audit_performance_inventory.py`, `scripts/smoke_control_plane_load.py`.
