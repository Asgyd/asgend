# legacy/

Код и файлы, выведенные из активной сборки по правилу §0.6 спецификации: ничего не удаляется без переноса сюда. Файлы не компилируются, не загружаются и не поддерживаются; они нужны для справки и истории.

| Путь | Что было | Почему убрано |
|---|---|---|
| `config/agents/` | профили заранее созданных агентов | агенты собираются под задачу (spec §6, D-018) |
| `src/agents.c` | загрузка профилей агентов и выбор по ключевым словам | D-018 |
| `src/orchestrator_routing.c` | маршрутизация задачи к агенту, эвристика тира | заменено `classify.c` и `profile.c` (D-014, D-015) |
| `src/llm_systemone_route.c` | System One: выбор агента typed choice | D-018 |
| `src/llm_mock_routing.c` | mock-ответ маршрутизации | D-018 |
| `src/config_editor_agents.c` | чтение/запись профилей агентов в редакторе конфигурации | D-018 |
| `src/resources.c` | постоянный индекс ресурсов `.asgend_mem/resources.sqlite3` и BM25-выбор | заменён каталогами и параллельными выборками (D-014) |
| `src/tools.c` | встроенные функции `echo`, `current_time`, `knowledge_search`, `lsp_diagnostics` | удалено понятие «tools» (D-016) |
| `tools/` | описания встроенных функций | D-016 |
| `instructions/select_tools.md`, `select_system_prompts.md` | инструкции выбора прежнего формата | заменены `select_mcp.md`, `select_system_prompt.md` |
| `ui/agents_editor.*` | список и редактор агентов веб-панели | D-018 |
| `src/asgend_tui_ansi.c` (→ `legacy/src/asgend_tui_ansi.c`) | прежний ANSI-рендерер CLI (построчная перерисовка, sleep-поллинг) | заменён представлением на libtui (фаза 8, docs/LIBTUI.md) |
