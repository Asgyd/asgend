# asgend-mcp-ui — снимки интерфейса Connector'ов

MCP-сервер, через который модель (в том числе агент, пишущий Connector) **видит** вкладки, панели и строку статуса Connector'ов и проверяет вёрстку без человека (спецификация §9.2). Отдельная программа; протокольное ядро общее с `asgend-mcp` (`asgend-mcp/mcp_server.c`): MCP `2026-07-28` и `initialize`, stdio и Streamable HTTP.

## Запуск

```bash
ASGEND_TOKEN=... asgend-mcp-ui stdio --socket <server.unix_socket.path> --allow example.notes --allow "example.*"
```

| Опция | По умолчанию | Назначение |
|---|---|---|
| `--allow ID|ШАБЛОН` | — | какие Connector'ы видны (несколько раз; `*`, `vendor.*`). Без него не видно ничего |
| `--allow-interact` | выкл. | разрешить `ui_interact` |
| `--max-pixels N` | 4 000 000 | предел размера отрисовки |
| `--max-bytes N` | 1 000 000 | предел PNG; больше — изображение уменьшается автоматически |
| `--rate N` | 60 | снимков в минуту |
| `--max-frames N` | 20 | кадров в `ui_capture_sequence` |
| `--audit FILE` | `~/.config/asgend/mcp-ui-audit.jsonl` | журнал каждого снимка (0600) |
| `--connector-tool PATH` | рядом с программой, иначе PATH | `asgend-connector` для `ui_render_headless` |

Демон — как у `asgend-mcp`: `--socket`/`ASGEND_SOCKET` или `--host`/`--port-daemon`, токен из `ASGEND_TOKEN` (`--token-env`). HTTP: `http --port N`, не-loopback адрес требует `--http-token-env`.

## Функции

Результаты — блоки `image` (PNG) и `text` (JSON-сводка, она же `structuredContent`).

| Функция | Что делает |
|---|---|
| `ui_list_surfaces` | поверхности: `panel:<connector>/<panel>` и `status-bar`, владелец, размер, видимость |
| `ui_capture` | снимок поверхности: `viewport {width, height}`, `region {x, y, w, h}`, `scale` 0.25–2, `theme` dark/light, `state` focused/unfocused, `format` png; дерево по умолчанию (`include_tree`) |
| `ui_capture_sequence` | `frames` кадров через `interval_ms`; изображения только для изменившихся кадров |
| `ui_capture_diff` | `before` (snapshot_id) и `after` (snapshot_id или surface_id): подсвеченные изменения, число пикселей и ячеек, строки с изменёнными ячейками (`change`: `text` или `style`, оба текста) |
| `ui_snapshot_tree` | семантическое дерево и текст без изображения — дешёвая проверка |
| `ui_render_headless` | вкладки Connector'а из его каталога без клиента и демона (`connector_dir`, `open_file`, `panel_id`) |
| `ui_interact` | команда (`command`, `args`) или открытие файла (`path`), затем снимок; только с `--allow-interact` |

## Как рисуется

Содержимое вкладки (текст или подмножество HTML: заголовки, абзацы, списки, таблицы, `pre`/`code`, ссылки, изображения как подписи, поля ввода) раскладывается в сетку ячеек, как в терминале; из одной сетки получаются изображение, текст и дерево, поэтому они всегда согласованы. `<script>`, `<style>`, фреймы и обработчики событий удаляются (отмечается в `issues`). Шрифт — растровый DejaVu Sans Mono 9×18, встроен в программу; палитра Catppuccin Mocha / Latte. Рендер детерминирован: одинаковый ввод даёт одинаковые пиксели на любой машине — на этом основаны золотые тесты и сравнение «до/после».

Дерево: узлы `{role, text, x, y, w, h, px}` (роли `tab`, `heading` с `level`, `paragraph`, `list`/`listitem`, `table`/`row`/`cell`/`columnheader`, `code`, `link` с `href`, `image`, `input`, `button`, `separator`, `status_item`), `issues` (порядок заголовков, изображение без `alt`, ссылка без текста, поле без подписи, обрезанное содержимое, удалённые элементы), `masked_cells`.

Вкладки `url` и вкладки с `source: "connector"`: сервер спрашивает Connector — сначала `ui.surface.capture` (готовый PNG; узлы его дерева с `masked: true` закрашиваются), затем `ui.surface.describe` (описание рисуется своим рендером), иначе — заглушка со ссылкой.

## Безопасность и приватность

- Deny by default: без `--allow` поверхности не видны; список, снимки, дерево и headless-рендер проверяют разрешение.
- Маскирование во всех трёх выходах: элементы `data-secret`, поля `type=password`, значения, похожие на ключи и токены (`sk-…`, `ghp_…`, `api_key=…`, `token: …`, `Bearer …`).
- Пределы размера, частоты и числа кадров; изображение уменьшается под предел байт.
- Аудит каждого снимка (инструмент, поверхность, владелец, размер, байты, замаскированные ячейки, итог).
- Снимки живут только в памяти процесса (последние 32, для `ui_capture_diff`) и никуда не записываются.

## Цикл разработки Connector'а агентом

`asgend-connector check` → `ui_render_headless` → прочитать `issues` и посмотреть изображение → исправить → снова `ui_render_headless` → `ui_capture_diff`. Рецепт: [connector-sdk/agents/recipes/visual_check.md](connector-sdk/agents/recipes/visual_check.md).
