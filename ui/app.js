'use strict';
/*
 * ASGEND Web UI.
 * Single-file vanilla JS application served by the C core at /assets/app.js.
 * CSP: script-src 'self'; style-src 'self' — no inline scripts or style attributes.
 *
 * Sections:
 *   1. Utilities (DOM, formatting, storage, toast)
 *   2. API client and access token
 *   3. Views and navigation
 *   4. Tasks: list, metrics, queue table, dead letters
 *   5. Task chat: event stream rendering, questions, follow-ups
 *   6. Workspace files: browser and editor with unsaved-changes guard
 *   7. Plan: To-do and goals
 *   8. Cowork voice gateway
 *   9. Settings: models, nodes, agents, JSON, resources
 *  10. Boot and polling
 */

/* ===================================================================== */
/* 1. Utilities                                                          */
/* ===================================================================== */
const $ = (id) => document.getElementById(id);
const UI_VERSION = '2026.11.29.2';
const TERMINAL_STATUSES = new Set(['completed', 'completed_without_model', 'failed', 'cancelled']);
const ACTIVE_STATUSES = new Set(['queued', 'running', 'waiting_input']);
const STATUS_LABELS = {
  queued: 'В очереди', running: 'Выполняется', waiting_input: 'Ждёт ответа', completed: 'Завершена',
  completed_without_model: 'Завершена без LLM', failed: 'Ошибка', cancelled: 'Отменена'
};

const store = {
  get(kind, key) { try { return window[kind].getItem(key); } catch { return null; } },
  set(kind, key, value) { try { window[kind].setItem(key, value); } catch { /* storage unavailable */ } },
  remove(kind, key) { try { window[kind].removeItem(key); } catch { /* storage unavailable */ } }
};

function esc(value) {
  return String(value ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}
function statusLabel(status) { return STATUS_LABELS[status] || status || '—'; }
function fmtDate(value) {
  if (!value) return '—';
  const d = new Date(value);
  return Number.isNaN(d.valueOf()) ? String(value) : d.toLocaleString();
}
function fmtTime(value) {
  if (!value) return '';
  const d = new Date(value);
  return Number.isNaN(d.valueOf()) ? '' : d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
}
function fmtSize(value) {
  const n = Number(value) || 0;
  if (n < 1024) return `${n} Б`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} КиБ`;
  return `${(n / 1024 / 1024).toFixed(1)} МиБ`;
}
function newId() {
  if (window.crypto && typeof crypto.randomUUID === 'function') return crypto.randomUUID();
  return `ui-${Date.now()}-${Math.random().toString(16).slice(2)}`;
}
function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined && text !== null) node.textContent = text;
  return node;
}
function lines(value) { return String(value || '').split(/\r?\n/).map((x) => x.trim()).filter(Boolean); }

let toastTimer = null;
function toast(message, isError = false) {
  const node = $('toast');
  node.textContent = String(message || '');
  node.classList.toggle('error', !!isError);
  node.classList.add('show');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => node.classList.remove('show'), 3500);
}
const fail = (error) => toast(error && error.message ? error.message : String(error), true);

/* Minimal, escape-first Markdown renderer: headings, lists, code fences, inline code/bold/italic. */
function inlineMd(text) {
  return text
    .replace(/`([^`]+)`/g, '<code>$1</code>')
    .replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>')
    .replace(/(^|[^*])\*([^*\n]+)\*/g, '$1<em>$2</em>');
}
function markdownHtml(raw) {
  const src = esc(String(raw ?? '')).split('\n');
  let html = '', para = [], list = null, code = null;
  const flushPara = () => { if (para.length) { html += `<p>${inlineMd(para.join('<br>'))}</p>`; para = []; } };
  const flushList = () => { if (list) { html += `<${list.tag}>${list.items.map((x) => `<li>${inlineMd(x)}</li>`).join('')}</${list.tag}>`; list = null; } };
  for (const line of src) {
    if (code !== null) {
      if (/^\s*```/.test(line)) { html += `<pre><code>${code.join('\n')}</code></pre>`; code = null; } else code.push(line);
      continue;
    }
    if (/^\s*```/.test(line)) { flushPara(); flushList(); code = []; continue; }
    const bullet = line.match(/^\s*[-*+]\s+(.+)$/);
    const numbered = line.match(/^\s*\d+[.)]\s+(.+)$/);
    if (bullet || numbered) {
      flushPara();
      const tag = bullet ? 'ul' : 'ol';
      if (!list || list.tag !== tag) { flushList(); list = { tag, items: [] }; }
      list.items.push((bullet || numbered)[1]);
      continue;
    }
    flushList();
    const heading = line.match(/^(#{1,3})\s+(.+)$/);
    if (heading) { flushPara(); const level = heading[1].length + 2; html += `<h${level}>${inlineMd(heading[2])}</h${level}>`; continue; }
    if (!line.trim()) { flushPara(); continue; }
    para.push(line);
  }
  if (code !== null) html += `<pre><code>${code.join('\n')}</code></pre>`;
  flushPara(); flushList();
  return html || '<p class="small">Нет текста.</p>';
}

/* Human-readable rendering of structured model/orchestrator payloads. */
const KEY_LABELS = {
  content: 'Сообщение', summary: 'Итог', answer: 'Ответ', question: 'Вопрос', status: 'Статус', reason: 'Причина',
  assumptions: 'Допущения', constraints: 'Ограничения', issues: 'Замечания', changes: 'Изменения', score: 'Оценка',
  output: 'Результат', error: 'Ошибка', tool: 'Инструмент', skills: 'Навыки', system_prompts: 'Инструкции',
  tools: 'Инструменты', knowledge: 'Знания', model: 'Модель', title: 'Этап', acceptance_criteria: 'Критерии готовности',
  instruction: 'Инструкция', risk: 'Риск', category: 'Категория', likely_cause: 'Вероятная причина',
  recommended_action: 'Рекомендация', elapsed_ms: 'Время, мс'
};
const HIDDEN_KEYS = new Set(['id', 'object', 'index', 'finish_reason', 'stream_id', 'delta', 'delta_bytes', 'stream_kind', 'call_key']);
function humanLabel(key) { return KEY_LABELS[key] || String(key).replace(/_/g, ' ').replace(/^./, (x) => x.toUpperCase()); }
function humanize(value, depth = 0) {
  if (value === null || value === undefined) return '';
  if (typeof value === 'string') {
    const text = value.trim();
    if (depth < 3 && (text.startsWith('{') || text.startsWith('['))) { try { return humanize(JSON.parse(text), depth + 1); } catch { /* plain text */ } }
    return value;
  }
  if (typeof value === 'boolean') return value ? 'Да' : 'Нет';
  if (typeof value === 'number') return String(value);
  if (depth > 5) return '…';
  if (Array.isArray(value)) return value.map((v) => humanize(v, depth + 1)).filter(Boolean).map((x) => `• ${x}`).join('\n');
  if (typeof value === 'object') {
    const entries = Object.entries(value).filter(([k, v]) => !HIDDEN_KEYS.has(k) && v !== null && v !== undefined && v !== '');
    if (entries.length === 1 && entries[0][0] === 'content') return humanize(entries[0][1], depth + 1);
    return entries.map(([k, v]) => { const t = humanize(v, depth + 1); return t ? `${humanLabel(k)}: ${t}` : ''; }).filter(Boolean).join('\n');
  }
  return String(value);
}
function readable(raw) {
  if (raw === null || raw === undefined) return '';
  if (typeof raw !== 'string') return humanize(raw);
  const text = raw.trim();
  if (text.startsWith('{') || text.startsWith('[')) {
    try {
      const parsed = JSON.parse(text);
      if (parsed && typeof parsed === 'object' && (parsed.type === 'question' || parsed.need_user_input === true)) return '';
      return humanize(parsed);
    } catch { /* not JSON */ }
  }
  return raw;
}

/* ===================================================================== */
/* 2. API client and access token                                        */
/* ===================================================================== */
let token = store.get('sessionStorage', 'ao_ui_token') || '';
let tokenRequest = null;

function askToken() {
  if (tokenRequest) return tokenRequest;
  const dialog = $('tokenDialog');
  tokenRequest = new Promise((resolve) => {
    const input = $('tokenInput');
    input.value = '';
    const done = () => {
      dialog.removeEventListener('close', done);
      const value = input.value.trim();
      if (value) { token = value; store.set('sessionStorage', 'ao_ui_token', value); }
      tokenRequest = null;
      resolve(token);
    };
    dialog.addEventListener('close', done);
    if (typeof dialog.showModal === 'function') dialog.showModal();
    else { input.value = window.prompt('Токен доступа (ui.auth_token)') || ''; done(); }
  });
  return tokenRequest;
}
function forgetToken() { token = ''; store.remove('sessionStorage', 'ao_ui_token'); }

async function api(path, options = {}) {
  if (!token) await askToken();
  if (!token) throw new Error('Токен доступа не задан');
  const headers = { ...(options.headers || {}), 'X-AO-Token': token };
  if (options.body !== undefined) headers['Content-Type'] = 'application/json';
  const response = await fetch(path, { ...options, headers, cache: 'no-store' });
  const data = await response.json().catch(() => ({ ok: false, error: `Некорректный ответ сервера (HTTP ${response.status})` }));
  if (response.status === 401) { forgetToken(); setConnection('bad', 'Неверный токен'); throw new Error('Неверный токен доступа — введите его заново.'); }
  if (!response.ok || data.ok === false) throw new Error(data.error || `HTTP ${response.status}`);
  return data;
}
const postJson = (path, body = {}) => api(path, { method: 'POST', body: JSON.stringify(body) });
const taskPath = (id, suffix = '') => `/api/tasks/${encodeURIComponent(id)}${suffix}`;

function setConnection(kind, text) {
  const node = $('connection');
  node.textContent = text;
  node.className = `conn ${kind}`;
}

/* ===================================================================== */
/* 3. Views and navigation                                               */
/* ===================================================================== */
const VIEWS = ['chat', 'dashboard', 'cowork', 'settings'];
function activateView(name, loadChat = true) {
  if (!VIEWS.includes(name)) name = 'chat';
  document.querySelectorAll('.view').forEach((v) => v.classList.toggle('active', v.id === `view-${name}`));
  document.querySelectorAll('[data-view-target]').forEach((b) => b.classList.toggle('active', b.dataset.viewTarget === name));
  store.set('sessionStorage', 'ao_active_view', name);
  if (name === 'chat' && state.taskId && loadChat) loadTaskChat(false);
  if (name === 'cowork') loadCoworkFiles().catch(() => {});
  if (name === 'dashboard') loadDeadLetters().catch(() => {});
}
function activateSide(name) {
  document.querySelectorAll('[data-side-target]').forEach((b) => b.classList.toggle('active', b.dataset.sideTarget === name));
  document.querySelectorAll('.side-view').forEach((v) => v.classList.toggle('active', v.id === `side-${name}`));
  store.set('sessionStorage', 'ao_side_view', name);
}
function activateSettings(name) {
  if (name === 'json') renderJsonEditors();
  document.querySelectorAll('[data-settings-target]').forEach((b) => b.classList.toggle('active', b.dataset.settingsTarget === name));
  document.querySelectorAll('.settings-view').forEach((v) => v.classList.toggle('active', v.id === `settings-${name}`));
  store.set('sessionStorage', 'ao_settings_view', name);
}
/* Right-hand files/plan panel: open by default on wide screens, remembered per tab. */
function panelWanted() {
  const saved = store.get('sessionStorage', 'ao_panel');
  return saved ? saved === 'open' : window.matchMedia('(min-width: 1181px)').matches;
}
function setPanel(open) {
  store.set('sessionStorage', 'ao_panel', open ? 'open' : 'closed');
  $('sidePanel').classList.toggle('hidden', !open || !state.taskId);
}
function autoGrow(textarea) {
  textarea.style.height = 'auto';
  textarea.style.height = `${Math.min(textarea.scrollHeight, 260)}px`;
}
function setTheme(theme) {
  const selected = theme === 'light' ? 'light' : 'dark';
  document.body.dataset.theme = selected;
  store.set('localStorage', 'ao_ui_theme', selected);
  $('themeButton').title = selected === 'light' ? 'Тёмная тема' : 'Светлая тема';
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', selected === 'light' ? '#faf9f5' : '#262624');
}

/* ===================================================================== */
/* 4. Tasks: list, metrics, queue table, dead letters                    */
/* ===================================================================== */
const state = {
  tasks: [],
  agents: [],
  taskId: null,
  task: null,
  // chat stream
  lastEventId: 0,
  questionEventId: -1,
  hasAssistantMessage: false,
  streams: new Map(),        // stream_id -> {bubble, text}
  lastStreamText: '',
  live: new Map(),           // key -> activity {el, head, body, bytes, text}
  chatLoading: false,
  // files
  filePath: '',
  fileEntries: [],
  fileSelected: '',
  fileOriginal: '',
  fileDirty: false,
  fileSaving: false,
  pendingQuestions: [],
  // plan
  planItems: []
};

async function loadHealth() {
  const data = await api('/api/health');
  const counts = data.tasks_by_status || {};
  $('m-queued').textContent = counts.queued || 0;
  $('m-running').textContent = counts.running || 0;
  $('m-waiting').textContent = counts.waiting_input || 0;
  $('m-completed').textContent = (counts.completed || 0) + (counts.completed_without_model || 0);
  $('m-failed').textContent = counts.failed || 0;
  $('m-workers').textContent = data.workers ?? '—';
}

async function loadAgents() {
  const data = await api('/api/agents');
  state.agents = Array.isArray(data.agents) ? data.agents : [];
  for (const select of [$('agentSelect'), $('quickAgent')]) {
    const current = select.value;
    select.replaceChildren(new Option('Автовыбор агента', ''));
    for (const a of state.agents) select.appendChild(new Option(a.name || a.id, a.id));
    select.value = state.agents.some((a) => a.id === current) ? current : '';
  }
}

async function loadTasks() {
  const status = $('statusFilter').value;
  const data = await api('/api/tasks' + (status ? `?status=${encodeURIComponent(status)}` : ''));
  state.tasks = Array.isArray(data.tasks) ? data.tasks : [];
  renderTaskSidebar();
  renderTaskTable();
}

function renderTaskSidebar() {
  const host = $('workspaceTaskList');
  const query = $('workspaceTaskSearch').value.trim().toLowerCase();
  const tasks = state.tasks.filter((t) => !query || String(t.title || t.task || '').toLowerCase().includes(query) || String(t.task_id).toLowerCase().includes(query));
  if (!tasks.length) { host.innerHTML = `<p class="muted pad small">${query ? 'Ничего не найдено' : 'Задач пока нет'}</p>`; return; }
  host.innerHTML = tasks.map((t) => {
    const dot = ['running', 'queued', 'waiting_input', 'failed'].includes(t.status) ? `<span class="dot ${esc(t.status)}" title="${esc(statusLabel(t.status))}"></span>` : '';
    return `<button type="button" class="recent${t.task_id === state.taskId ? ' active' : ''}" data-workspace-task="${esc(t.task_id)}" title="${esc(t.title || t.task || t.task_id)}"><span class="recent-title">${esc(t.title || t.task || t.task_id)}</span>${dot}</button>`;
  }).join('');
}

function renderTaskTable() {
  const body = $('tasksBody');
  if (!state.tasks.length) { body.innerHTML = '<tr><td colspan="6" class="muted">Задач пока нет</td></tr>'; return; }
  body.innerHTML = state.tasks.map((t) => {
    const prio = Number(t.priority ?? 0), eff = Number(t.effective_priority ?? prio);
    const actions = [
      ACTIVE_STATUSES.has(t.status) ? `<button type="button" class="text-btn danger" data-cancel="${esc(t.task_id)}">Отменить</button>` : '',
      t.status === 'failed' ? `<button type="button" class="text-btn" data-retry="${esc(t.task_id)}">Повторить</button>` : ''
    ].join('');
    return `<tr>
      <td><button type="button" class="link" data-detail="${esc(t.task_id)}">${esc(t.title || t.task || t.task_id)}</button>
        <span class="sub">${esc(t.task_id)}${t.session_id ? ` · ${esc(t.session_id)}` : ''}</span></td>
      <td><span class="status ${esc(t.status)}">${esc(statusLabel(t.status))}</span></td>
      <td>${prio}${eff !== prio ? ` <small>→ ${eff}</small>` : ''}</td>
      <td>${Number(t.attempts || 0)}/${Number(t.max_attempts || 0)}</td>
      <td>${esc(fmtDate(t.created_at))}</td>
      <td class="actions">${actions}</td></tr>`;
  }).join('');
}

async function loadDeadLetters() {
  const data = await api('/api/dead_letters');
  const rows = Array.isArray(data.dead_letters) ? data.dead_letters : [];
  $('deadLettersBody').innerHTML = rows.length ? rows.map((t) => `<tr>
      <td><button type="button" class="link" data-detail="${esc(t.task_id)}">${esc(t.title || t.task_id)}</button><span class="sub">${esc(t.task_id)}</span></td>
      <td><span class="error-text">${esc(t.error || t.last_error || '—')}</span></td>
      <td>${Number(t.attempts || 0)}/${Number(t.max_attempts || 0)}</td>
      <td class="actions"><button type="button" class="text-btn" data-retry="${esc(t.task_id)}">Вернуть в очередь</button></td></tr>`).join('')
    : '<tr><td class="muted">Нет</td></tr>';
}

async function submitTask({ task, priority = 5, session, agent }) {
  const payload = { task, priority, idempotency_key: newId() };
  if (session) payload.session_id = session;
  if (agent) payload.agent = agent;
  return postJson('/api/tasks', payload);
}

async function cancelTask(id) {
  if (!window.confirm(`Запросить отмену задачи ${id}?`)) return;
  try { await postJson(taskPath(id, '/cancel')); toast('Отмена запрошена'); await refresh(); } catch (e) { fail(e); }
}
async function retryTask(id) {
  try { await postJson(taskPath(id, '/retry')); toast(`Задача ${id} возвращена в очередь`); await refresh(); await loadDeadLetters(); } catch (e) { fail(e); }
}

/* ===================================================================== */
/* 5. Task chat                                                          */
/* ===================================================================== */
const EVENT_TITLES = {
  orchestration_started: 'Оркестратор запущен', agent_selected: 'Выбран профиль исполнения', analysis_started: 'Анализ задачи',
  orchestrator_waiting_input: 'Ожидание вашего ответа', decomposition_completed: 'План работ проверен', subtask_started: 'Этап работы',
  resources_selected: 'Ресурсы подобраны', resource_snapshot: 'Снимок ресурсов', agent_started: 'Выполнение этапа',
  agent_completed: 'Этап завершён', task_resumed: 'Продолжение после ответа', model_selected: 'Выбрана модель',
  agent_llm_request: 'Запрос к модели', tool_started: 'Вызов инструмента', tool_completed: 'Инструмент завершён',
  model_released: 'Модель выгружена', model_release_warning: 'Не удалось выгрузить модель', task_completed: 'Задача завершена',
  task_failed: 'Ошибка выполнения', task_cancel_requested: 'Запрошена отмена', task_cancelled: 'Задача отменена',
  task_title_updated: 'Название задачи', task_workspace_created: 'Рабочая папка создана', task_workspace_active: 'Рабочая папка подключена',
  task_tier_selected: 'Выбран уровень модели', task_retry_scheduled: 'Повтор запланирован', task_redriven: 'Задача возвращена в очередь',
  command_safety_check: 'Проверка безопасности команды', agent_loop_check: 'Проверка повторяющихся действий',
  agent_loop_detected: 'Обнаружен цикл агента', timeout_diagnostic: 'Диагностика тайм-аута', problem_classification: 'Классификация проблемы'
};

const chatLog = () => $('taskChatEvents');
function scrollChat() { const log = chatLog(); log.scrollTop = log.scrollHeight; }

function addBubble(kind, title, time, content) {
  if (!content) return null;
  const node = el('article', `bubble ${kind}`);
  const head = el('div', 'bubble-head');
  head.append(el('strong', '', title), el('time', '', fmtTime(time)));
  const body = el('div', 'bubble-body');
  body.innerHTML = markdownHtml(content);
  node.append(head, body);
  chatLog().appendChild(node);
  if (kind === 'assistant') state.hasAssistantMessage = true;
  return node;
}
function stepsWord(n) {
  const m10 = n % 10, m100 = n % 100;
  const word = m10 === 1 && m100 !== 11 ? 'шаг' : m10 >= 2 && m10 <= 4 && (m100 < 12 || m100 > 14) ? 'шага' : 'шагов';
  return `${n} ${word}`;
}
/* Consecutive orchestrator steps collapse into one quiet, expandable group. */
function stepGroup() {
  const last = chatLog().lastElementChild;
  if (last && last.classList.contains('steps')) return last;
  const group = el('details', 'steps');
  const summary = el('summary', '', '');
  group.append(summary, el('div', 'steps-body'));
  chatLog().appendChild(group);
  return group;
}
function refreshGroup(group) {
  const items = group.querySelectorAll('.steps-body > .activity');
  const live = group.querySelector('.steps-body > .activity.live');
  group.classList.toggle('live', !!live);
  group.querySelector('summary').textContent = live ? live.querySelector('summary strong').textContent : stepsWord(items.length);
}
function addActivity(title, message, time, extraClass = '') {
  const node = el('details', `activity ${extraClass}`.trim());
  const summary = el('summary');
  const head = el('strong', '', title);
  summary.append(head, el('time', '', fmtTime(time)));
  node.appendChild(summary);
  const body = el('div', 'activity-body', message || '');
  if (message) node.appendChild(body);
  if (extraClass.includes('error')) {
    node.open = true;
    chatLog().appendChild(node);
    return { el: node, head, body, group: null };
  }
  const group = stepGroup();
  group.querySelector('.steps-body').appendChild(node);
  refreshGroup(group);
  return { el: node, head, body, group };
}
function liveActivity(key, title, time) {
  let item = state.live.get(key);
  if (item) return item;
  item = addActivity(title, '', time, 'live');
  item.el.open = true;
  item.el.appendChild(item.body);
  item.bytes = 0; item.text = '';
  if (item.group) { item.group.open = true; refreshGroup(item.group); }
  state.live.set(key, item);
  return item;
}
function setLiveTitle(item, title) {
  item.head.textContent = title;
  if (item.group) refreshGroup(item.group);
}
function finishLive(key, title) {
  const item = state.live.get(key);
  if (!item) return;
  item.el.classList.remove('live');
  item.el.open = false;
  if (title) item.head.textContent = title;
  state.live.delete(key);
  if (item.group) {
    refreshGroup(item.group);
    if (!item.group.classList.contains('live')) item.group.open = false;
  }
}
function finishStream(streamId) {
  for (const key of [...state.live.keys()]) if (key === `think:${streamId}` || key === `orch:${streamId}` || key.startsWith(`call:${streamId}:`) || key === `status:${streamId}`) {
    const item = state.live.get(key);
    const title = key.startsWith('think:') ? `Модель размышляла · ${item.bytes} байт` :
      key.startsWith('orch:') ? 'Внутренний шаг оркестратора · завершён' :
      key.startsWith('call:') ? `${item.head.textContent} · сформирован` : 'Ответ модели получен';
    finishLive(key, title);
  }
  const stream = state.streams.get(streamId);
  if (stream) { state.lastStreamText = stream.text; state.streams.delete(streamId); }
}

function questionsFrom(payload) {
  if (!payload || typeof payload !== 'object') return [];
  if (Array.isArray(payload.questions)) return payload.questions.filter((q) => q && typeof q.question === 'string');
  const q = payload.question && typeof payload.question === 'object' ? payload.question : payload;
  return typeof q.question === 'string' ? [q] : [];
}

function renderEvent(event) {
  const type = String(event.type || 'event');
  const payload = event.payload && typeof event.payload === 'object' ? event.payload : {};
  const time = event.created_at || '';
  const streamId = String(payload.stream_id || '');

  switch (type) {
    case 'task_created':
      addBubble('user', 'Вы', time, event.message || 'Новая задача'); return;
    case 'user_answer':
      addBubble('user', 'Вы', time, readable(payload.answer || event.message)); return;
    case 'assistant_delta': {
      const delta = typeof payload.delta === 'string' ? payload.delta : '';
      if (!delta) return;
      let stream = state.streams.get(streamId);
      if (!stream) { stream = { text: '', bubble: null }; state.streams.set(streamId, stream); }
      stream.text += delta;
      if (!stream.bubble) stream.bubble = addBubble('assistant', 'ASGEND', time, stream.text);
      else stream.bubble.querySelector('.bubble-body').innerHTML = markdownHtml(stream.text);
      finishLive(`status:${streamId}`, 'Модель отвечает');
      return;
    }
    case 'agent_message': {
      const content = readable(typeof payload.content === 'string' ? payload.content : event.message);
      // The full reply is also delivered as a stream; do not show it twice.
      const streamed = state.lastStreamText.trim();
      if (content && streamed && (streamed === content.trim() || streamed.startsWith(content.trim()))) { state.lastStreamText = ''; state.hasAssistantMessage = true; return; }
      if (content) addBubble('assistant', event.actor === 'orchestrator' ? 'Оркестратор' : 'ASGEND', time, content);
      return;
    }
    case 'agent_question':
    case 'question': {
      const qs = questionsFrom(payload);
      addBubble('question', 'Нужно уточнение', time, qs.map((q, i) => `${i + 1}. ${q.question}`).join('\n') || event.message || 'Нужно уточнение');
      if (qs.length) showQuestions(event.event_id, qs);
      return;
    }
    case 'orchestrator_waiting_input': {
      const qs = questionsFrom(payload);
      addActivity(EVENT_TITLES[type], `${qs.length || 1} вопрос(ов) перед продолжением`, time);
      if (qs.length) showQuestions(event.event_id, qs);
      return;
    }
    case 'llm_status': {
      const status = String(payload.status || '');
      const orchestrator = payload.stream_kind === 'orchestrator';
      if (status === 'connecting' || status === 'waiting-first-token') {
        const key = orchestrator ? `orch:${streamId}` : `status:${streamId}`;
        const item = liveActivity(key, orchestrator ? 'Оркестратор выполняет внутренний шаг' : 'Ожидание ответа модели', time);
        item.body.textContent = status === 'connecting' ? 'Подключение к модели…' : 'Соединение установлено, ожидается первый токен…';
        return;
      }
      if (status === 'completed') {
        finishStream(streamId);
        const tokens = Number(payload.completion_tokens);
        if (!orchestrator && Number.isFinite(tokens) && tokens > 0) addActivity('Ответ модели получен', `${tokens} токенов`, time);
        return;
      }
      if (status === 'stalled' || status === 'HTTP-error') {
        finishStream(streamId);
        addActivity(status === 'stalled' ? 'Поток модели остановился' : 'Ошибка модели', event.message || '', time, 'error');
      }
      return;
    }
    case 'llm_thinking_delta': {
      const item = liveActivity(`think:${streamId}`, 'Модель размышляет', time);
      const delta = typeof payload.delta === 'string' ? payload.delta : '';
      item.bytes += Number(payload.delta_bytes) || new TextEncoder().encode(delta).length;
      setLiveTitle(item, `Модель размышляет · ${item.bytes} байт`);
      // Reasoning text is private model state: show progress only.
      item.body.textContent = 'Содержимое рассуждений скрыто.';
      return;
    }
    case 'orchestrator_model_delta': {
      const item = liveActivity(`orch:${streamId}`, 'Оркестратор выполняет внутренний шаг', time);
      const delta = typeof payload.delta === 'string' ? payload.delta : '';
      if (delta) { item.text = (item.text + delta).slice(-60000); item.body.textContent = item.text; }
      return;
    }
    case 'tool_call_stream_delta': {
      const name = String(payload.tool_name || '');
      const item = liveActivity(`call:${streamId}:${payload.index || 0}`, 'Модель формирует вызов инструмента', time);
      if (name) setLiveTitle(item, `Вызов инструмента: ${name}`);
      item.body.textContent = 'Формируются аргументы…';
      return;
    }
    case 'tool_started':
      addActivity(`Инструмент: ${payload.tool || '?'} · запуск`, readable(payload.arguments) || event.message || '', time); return;
    case 'tool_completed': {
      const output = payload.error ? `Ошибка: ${payload.error}` : readable(payload.output) || event.message || 'Готово';
      addActivity(`Инструмент: ${payload.tool || '?'} · ${payload.error ? 'ошибка' : 'завершён'}`, output, time, payload.error ? 'error' : '');
      return;
    }
    case 'task_title_updated':
      if (payload.title) { $('chatTaskTitle').textContent = payload.title; const t = state.tasks.find((x) => x.task_id === state.taskId); if (t) { t.title = payload.title; renderTaskSidebar(); } }
      addActivity(EVENT_TITLES[type], String(payload.title || event.message || ''), time); return;
    case 'task_workspace_created':
    case 'task_workspace_active':
      if (payload.workspace_path) $('workspacePath').textContent = payload.workspace_path;
      addActivity(EVENT_TITLES[type], String(payload.workspace_path || event.message || ''), time); return;
    case 'resources_selected': {
      const count = (k) => (Array.isArray(payload[k]) ? payload[k].length : 0);
      const text = [['skills', 'навыков'], ['system_prompts', 'инструкций'], ['tools', 'инструментов'], ['knowledge', 'источников']]
        .filter(([k]) => count(k)).map(([k, n]) => `${count(k)} ${n}`).join(' · ');
      addActivity(EVENT_TITLES[type], text || event.message || '', time); return;
    }
    case 'decomposition_completed': {
      const score = Number(payload.score);
      addActivity(EVENT_TITLES[type], Number.isFinite(score) && score > 0 ? `Оценка качества: ${score}/10` : event.message || '', time); return;
    }
    case 'command_safety_check':
      addActivity(`${EVENT_TITLES[type]} · ${payload.allowed === true ? 'разрешено' : 'заблокировано'}`,
        [payload.tool, payload.risk && `риск: ${payload.risk}`, payload.reason || event.message].filter(Boolean).join(' · '), time,
        payload.allowed === true ? '' : 'error');
      return;
    case 'task_failed':
      addActivity(EVENT_TITLES[type], event.message || readable(payload), time, 'error'); return;
    default: {
      const details = [event.message, humanize(payload)].filter(Boolean);
      const unique = details.length === 2 && details[1].includes(details[0]) ? [details[1]] : details;
      addActivity(EVENT_TITLES[type] || type.replace(/_/g, ' '), unique.join('\n'), time);
    }
  }
}

function resetChat() {
  state.lastEventId = 0;
  state.questionEventId = -1;
  state.hasAssistantMessage = false;
  state.streams.clear();
  state.live.clear();
  state.lastStreamText = '';
  state.pendingQuestions = [];
  chatLog().replaceChildren();
}

function renderTaskHeader(task) {
  const id = task ? (task.task_id || state.taskId || '') : '';
  $('chatTaskTitle').textContent = task ? (task.title || task.task || task.original_task || 'Задача') : '';
  $('detailId').textContent = id;
  const status = $('taskChatStatus');
  status.textContent = task ? statusLabel(task.status) : '';
  status.className = `status ${task ? esc(task.status) : ''}`;
  $('workspacePath').textContent = task && task.workspace_path ? task.workspace_path : '';
  $('panelToggle').classList.toggle('hidden', !task);
  $('sidePanel').classList.toggle('hidden', !task || !panelWanted());
  $('cancelChatTask').classList.toggle('hidden', !task || !ACTIVE_STATUSES.has(task.status));
  $('retryChatTask').classList.toggle('hidden', !task || task.status !== 'failed');
  $('closeDetail').classList.toggle('hidden', !task);
  $('answerOpen').classList.toggle('hidden', !task || task.status !== 'waiting_input');
  const summaries = {
    waiting_input: 'Задача приостановлена и ждёт вашего ответа.',
    queued: 'Задача в очереди.'
  };
  $('taskChatSummary').textContent = task ? (summaries[task.status] || '') : '';
  $('chatEmpty').classList.toggle('hidden', !!task);
  chatLog().classList.toggle('hidden', !task);
  $('taskFollowupForm').classList.toggle('hidden', !task);
  $('planScopeLabel').textContent = task ? `План задачи ${id}` : 'Общий план';
}

function fallbackResult(result, time) {
  if (!result || typeof result !== 'object') return;
  let output = '';
  for (const item of (Array.isArray(result.agent_results) ? result.agent_results : [])) {
    if (item && item.output !== undefined) { output = readable(item.output); if (output) break; }
  }
  if (!output && typeof result.summary === 'string') output = result.summary;
  if (!output && result.error) output = String(result.error);
  if (output) addBubble('assistant', 'Результат задачи', time, output);
}

async function loadTaskChat(reset = false) {
  const id = state.taskId;
  if (!id || (state.chatLoading && !reset)) return;
  state.chatLoading = true;
  try {
    const task = await api(taskPath(id));
    if (id !== state.taskId) return;
    state.task = task;
    renderTaskHeader(task);
    if (reset) {
      resetChat();
      await Promise.allSettled([loadWorkspaceFiles('', true), loadPlan()]);
      if (id !== state.taskId) return;
    }
    for (let page = 0; page < 20; ++page) {
      const data = await api(`${taskPath(id, '/events')}?after_id=${state.lastEventId}&limit=200`);
      if (id !== state.taskId) return;
      const events = Array.isArray(data.events) ? data.events : [];
      for (const event of events) { state.lastEventId = Math.max(state.lastEventId, Number(event.event_id) || 0); renderEvent(event); }
      if (events.length < 200) break;
    }
    // Questions stored in the task result are shown once per task; event-based ones by event id.
    if (task.status === 'waiting_input' && state.questionEventId === -1 && task.result && (task.result.questions || task.result.question)) {
      showQuestions(-4, questionsFrom(task.result));
    }
    if (TERMINAL_STATUSES.has(task.status) && !state.hasAssistantMessage) {
      fallbackResult(task.result, task.updated_at || task.created_at);
      if (task.error && task.status === 'failed') addActivity('Ошибка выполнения', task.error, task.updated_at, 'error');
      state.hasAssistantMessage = true;
    }
    if (!chatLog().children.length) addActivity('Чат создан', 'Ожидаются первые события оркестратора.', task.created_at);
    if (reset || isNearBottom()) scrollChat();
  } catch (e) {
    if (id === state.taskId) fail(e);
  } finally {
    state.chatLoading = false;
  }
}
function isNearBottom() { const log = chatLog(); return log.scrollHeight - log.scrollTop - log.clientHeight < 160; }

async function showDetails(id) {
  if (state.fileSaving) { toast('Дождитесь завершения сохранения файла'); return; }
  if (state.taskId === id) { activateView('chat', false); await loadTaskChat(false); return; }
  if (!confirmDiscard('открыть другую задачу')) return;
  clearEditor();
  state.taskId = id;
  state.task = null;
  store.set('sessionStorage', 'ao_current_task', id);
  renderTaskSidebar();
  activateView('chat', false);
  await loadTaskChat(true);
}
function closeTask() {
  if (!confirmDiscard('закрыть задачу')) return;
  clearEditor();
  state.taskId = null; state.task = null;
  store.remove('sessionStorage', 'ao_current_task');
  resetChat();
  renderTaskHeader(null);
  renderTaskSidebar();
  renderFiles({ path: '', entries: [] }, 'Выберите задачу.');
  loadPlan().catch(() => {});
}

/* Clarification questions */
function showQuestions(eventId, questions) {
  const valid = (questions || []).filter((q) => q && typeof q.question === 'string');
  const dialog = $('questionDialog');
  const id = Number(eventId);
  if (!state.taskId || !valid.length || dialog.open || (id >= 0 && state.questionEventId === id)) return;
  state.questionEventId = Number.isFinite(id) ? id : -1;
  state.pendingQuestions = valid;
  $('questionTitle').textContent = valid.length > 1 ? `Нужно уточнить ${valid.length} вопроса` : 'Уточнение по задаче';
  $('questionContext').textContent = `Задача ${state.taskId}. После ответа оркестратор продолжит работу.`;
  const host = $('questionList');
  host.replaceChildren();
  valid.forEach((q, index) => {
    const box = el('fieldset', 'q-item');
    box.appendChild(el('legend', '', `${index + 1}. ${q.question}`));
    const answer = el('textarea', 'q-answer');
    answer.rows = 2; answer.maxLength = 10000; answer.placeholder = 'Ваш ответ…';
    answer.setAttribute('aria-label', `Ответ на вопрос ${index + 1}`);
    const options = Array.isArray(q.options) ? q.options : [];
    if (options.length) {
      const row = el('div', 'options');
      for (const option of options) {
        const label = typeof option === 'string' ? option : (option.label || option.id || 'Вариант');
        const button = el('button', '', label);
        button.type = 'button';
        button.addEventListener('click', () => { row.querySelectorAll('button').forEach((b) => b.classList.toggle('selected', b === button)); answer.value = label; });
        row.appendChild(button);
      }
      box.appendChild(row);
    }
    box.appendChild(answer);
    host.appendChild(box);
  });
  if (typeof dialog.showModal === 'function') dialog.showModal();
}
async function submitAnswers(event) {
  event.preventDefault();
  if (!state.taskId) return;
  const boxes = [...$('questionList').querySelectorAll('.q-item')];
  const answers = boxes.map((box, i) => ({ question: box.querySelector('legend')?.textContent || `Вопрос ${i + 1}`, answer: box.querySelector('.q-answer')?.value.trim() || '' }));
  if (!answers.length || answers.some((a) => !a.answer)) { toast('Ответьте на каждый вопрос', true); return; }
  const answer = answers.length === 1 ? answers[0].answer : 'Ответы на уточняющие вопросы:\n' + answers.map((a) => `${a.question} — ${a.answer}`).join('\n');
  const button = $('answerSubmit');
  button.disabled = true;
  try {
    await postJson(taskPath(state.taskId, '/answer'), { answer });
    $('questionDialog').close();
    state.questionEventId = -1;
    toast('Ответ принят, задача продолжится');
    await refresh();
  } catch (e) { fail(e); } finally { button.disabled = false; }
}

/* ===================================================================== */
/* 6. Workspace files                                                    */
/* ===================================================================== */
function updateEditorState() {
  const badge = $('workspaceEditorState');
  badge.textContent = state.fileDirty ? 'Не сохранено' : state.fileSelected ? 'Сохранено' : 'Не выбран';
  badge.className = `state ${state.fileDirty ? 'warn' : state.fileSelected ? 'ok' : 'muted'}`;
  $('workspaceSaveFile').disabled = !state.taskId || !state.fileSelected || !state.fileDirty || state.fileSaving;
}
function clearEditor() {
  state.fileSelected = ''; state.fileOriginal = ''; state.fileDirty = false;
  $('workspaceFileEditor').value = '';
  $('workspaceEditorName').textContent = 'Файл не выбран';
  $('workspaceEditorPanel').classList.add('hidden');
  $('workspaceFileMessage').textContent = '';
  updateEditorState();
}
function confirmDiscard(action = 'продолжить') {
  if (state.fileSaving) { toast('Дождитесь завершения сохранения файла'); return false; }
  if (!state.fileDirty) return true;
  return window.confirm(`Есть несохранённые изменения в файле. Отбросить их и ${action}?`);
}
function workspaceRequest(action, fields = {}, taskId = state.taskId) {
  if (!taskId) return Promise.reject(new Error('Сначала выберите задачу'));
  return postJson(taskPath(taskId, '/files'), { action, ...fields });
}
const ICON_DIR = '<svg viewBox="0 0 20 20" aria-hidden="true"><path d="M3 6a1 1 0 0 1 1-1h4l2 2h6a1 1 0 0 1 1 1v7a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1z"/></svg>';
const ICON_FILE = '<svg viewBox="0 0 20 20" aria-hidden="true"><path d="M6 3h6l3 3v11H6z"/><path d="M12 3v3h3"/></svg>';
const parentPath = (path) => String(path || '').split('/').filter(Boolean).slice(0, -1).join('/');
const joinPath = (...parts) => parts.filter(Boolean).join('/');

function renderFiles(data, emptyText = 'Папка пуста.') {
  state.fileEntries = Array.isArray(data.entries) ? data.entries : [];
  $('workspaceFilePath').textContent = data.path ? `/${data.path}` : '/';
  $('workspaceFolderUp').disabled = !data.path;
  const host = $('workspaceFiles');
  const entries = state.fileEntries.slice().sort((a, b) => (a.kind === 'directory' ? 0 : 1) - (b.kind === 'directory' ? 0 : 1) || String(a.name).localeCompare(String(b.name)));
  if (!entries.length) { host.innerHTML = `<p class="muted pad small">${esc(emptyText)}</p>`; return; }
  host.innerHTML = entries.map((item) => {
    const path = joinPath(data.path, item.name);
    const dir = item.kind === 'directory';
    return `<button type="button" class="file-item${state.fileSelected === path ? ' active' : ''}" data-workspace-${dir ? 'dir' : 'file'}="${esc(path)}">
      ${dir ? ICON_DIR : ICON_FILE}<span title="${esc(item.name)}">${esc(item.name)}</span><span class="size">${dir ? '' : esc(fmtSize(item.size))}</span></button>`;
  }).join('') + (data.truncated ? '<p class="muted small pad">Показаны первые записи каталога.</p>' : '');
}

async function loadWorkspaceFiles(path = state.filePath, force = false) {
  const taskId = state.taskId;
  if (!taskId) { renderFiles({ path: '', entries: [] }, 'Выберите задачу.'); return; }
  const target = String(path || '');
  const leaving = target !== state.filePath;
  if (!force && leaving && state.fileSaving) { toast('Дождитесь завершения сохранения файла'); return; }
  try {
    const data = await workspaceRequest('list', { path: target }, taskId);
    if (taskId !== state.taskId) return;
    state.filePath = data.path || '';
    renderFiles(data);
  } catch (e) {
    if (taskId !== state.taskId) return;
    state.fileEntries = [];
    $('workspaceFiles').innerHTML = `<p class="muted pad small">${esc(e.message)}</p>`;
  }
}

async function openWorkspaceFile(path) {
  if (path === state.fileSelected) return;
  if (!confirmDiscard('открыть другой файл')) return;
  const taskId = state.taskId;
  const editor = $('workspaceFileEditor');
  // Block typing into the previous buffer while the next file is loading.
  editor.readOnly = true;
  try {
    const data = await workspaceRequest('read', { path }, taskId);
    if (taskId !== state.taskId) return;
    state.fileSelected = path;
    state.fileOriginal = data.content || '';
    state.fileDirty = false;
    $('workspaceEditorPanel').classList.remove('hidden');
    $('workspaceEditorName').textContent = path.split('/').pop();
    $('workspaceEditorName').title = path;
    $('workspaceFileEditor').value = state.fileOriginal;
    $('workspaceFileMessage').textContent = `${fmtSize(data.size)} · UTF-8`;
    updateEditorState();
    renderFiles({ path: state.filePath, entries: state.fileEntries });
  } catch (e) { fail(e); } finally { editor.readOnly = false; }
}

async function saveWorkspaceFile() {
  if (!state.fileSelected || !state.taskId || state.fileSaving) return;
  const taskId = state.taskId, path = state.fileSelected, content = $('workspaceFileEditor').value;
  state.fileSaving = true;
  updateEditorState();
  $('workspaceFileMessage').textContent = 'Сохраняем…';
  try {
    const data = await workspaceRequest('write', { path, content }, taskId);
    if (taskId !== state.taskId || path !== state.fileSelected) return;
    state.fileOriginal = content;
    // Edits typed while the request was in flight stay dirty.
    state.fileDirty = $('workspaceFileEditor').value !== content;
    $('workspaceFileMessage').textContent = `Сохранено · ${fmtSize(data.size)}`;
    toast('Файл сохранён');
  } catch (e) {
    if (taskId === state.taskId && path === state.fileSelected) { $('workspaceFileMessage').textContent = e.message; fail(e); }
  } finally {
    state.fileSaving = false;
    if (taskId === state.taskId) { updateEditorState(); if (!state.fileDirty) loadWorkspaceFiles(state.filePath).catch(() => {}); }
  }
}

async function createWorkspaceFile() {
  const name = $('workspaceNewFileName').value.trim();
  if (!state.taskId) { toast('Сначала выберите задачу', true); return; }
  if (!name || name === '.' || name === '..' || /[\\/]/.test(name) || /[\x00-\x1f]/.test(name)) { toast('Введите имя файла без пути', true); return; }
  if (state.fileEntries.some((x) => x.name === name)) { toast('Файл или папка с таким именем уже существует', true); return; }
  if (!confirmDiscard('создать новый файл')) return;
  const taskId = state.taskId, path = joinPath(state.filePath, name);
  try {
    await workspaceRequest('write', { path, content: '' }, taskId);
    if (taskId !== state.taskId) return;
    clearEditor();
    $('workspaceNewFileName').value = '';
    await loadWorkspaceFiles(state.filePath);
    await openWorkspaceFile(path);
    toast('Файл создан');
  } catch (e) { fail(e); }
}

/* ===================================================================== */
/* 7. Plan                                                               */
/* ===================================================================== */
const planScope = () => state.taskId || 'global';
async function loadPlan() {
  const scope = planScope();
  const data = await api(`/api/plan?scope_id=${encodeURIComponent(scope)}`);
  if (scope !== planScope()) return;
  state.planItems = Array.isArray(data.items) ? data.items : [];
  renderPlan('todo', 'todoItems');
  renderPlan('goal', 'goalItems');
}
function renderPlan(kind, hostId) {
  const items = state.planItems.filter((x) => x.kind === kind);
  $(hostId).innerHTML = items.length ? items.map((item) => `
    <div class="plan-item${item.status === 'done' ? ' done' : ''}">
      <input type="checkbox" data-plan-toggle="${Number(item.item_id)}" ${item.status === 'done' ? 'checked' : ''} aria-label="Выполнено">
      <span>${esc(item.title)}</span>
      <button type="button" data-plan-delete="${Number(item.item_id)}" title="Удалить" aria-label="Удалить">×</button>
    </div>`).join('') : '<p class="small">Пока пусто</p>';
}
async function mutatePlan(action, body) {
  await postJson('/api/plan', { action, scope_id: planScope(), ...body });
  await loadPlan();
}
function bindPlanList(hostId) {
  $(hostId).addEventListener('change', (e) => {
    const box = e.target.closest('[data-plan-toggle]');
    if (box) mutatePlan('update', { item_id: Number(box.dataset.planToggle), status: box.checked ? 'done' : 'open' }).catch(fail);
  });
  $(hostId).addEventListener('click', (e) => {
    const button = e.target.closest('[data-plan-delete]');
    if (button) mutatePlan('delete', { item_id: Number(button.dataset.planDelete) }).catch(fail);
  });
}
function bindPlanForm(formId, inputId, kind) {
  $(formId).addEventListener('submit', async (e) => {
    e.preventDefault();
    const title = $(inputId).value.trim();
    if (!title) return;
    try { await mutatePlan('add', { kind, title }); $(inputId).value = ''; } catch (err) { fail(err); }
  });
}

/* ===================================================================== */
/* 8. Cowork voice gateway                                               */
/* ===================================================================== */
const COWORK_GATEWAY = 'http://127.0.0.1:8788';
const TEXT_EXT = /\.(md|txt|json|js|mjs|ts|tsx|jsx|css|html?|xml|ya?ml|toml|ini|cfg|py|c|h|cc|cpp|hpp|rs|go|java|kt|dart|sh|sql|svg|csv)$/i;
const cowork = { sessionId: '', revision: 0, selections: [], media: [], recorder: null, stream: null, chunks: [], files: [], selected: '', original: '', objectUrl: null };

async function coworkFetch(path, body) {
  if (!token) await askToken();
  if (!token) throw new Error('Сначала введите токен доступа');
  const response = await fetch(COWORK_GATEWAY + path, { method: 'POST', headers: { 'Content-Type': 'application/json', 'X-AO-Token': token }, body: JSON.stringify(body), cache: 'no-store' });
  const data = await response.json().catch(() => ({ ok: false, error: 'Голосовой шлюз вернул некорректный ответ' }));
  if (!response.ok || data.ok === false) throw new Error(data.error || `Voice gateway HTTP ${response.status}`);
  return data;
}
function coworkMessage(who, text) {
  const host = $('coworkDialogue');
  const node = el('div', `bubble ${who === 'Вы' ? 'user' : 'assistant'}`);
  const head = el('div', 'bubble-head');
  head.append(el('strong', '', who), el('time', '', fmtTime(new Date().toISOString())));
  node.append(head, el('div', '', text));
  host.appendChild(node);
  host.scrollTop = host.scrollHeight;
}
async function coworkProjectState() {
  const parts = [];
  if (state.taskId) {
    parts.push(`ASGEND task ID: ${state.taskId}`);
    try {
      const task = await api(taskPath(state.taskId));
      parts.push(`Статус задачи: ${task.status}`);
      if (task.title || task.task) parts.push(`Задача: ${task.title || task.task}`);
      if (task.workspace_path) parts.push(`Рабочая папка: ${task.workspace_path}`);
      if (task.error) parts.push(`Последняя ошибка: ${task.error}`);
    } catch (e) { parts.push(`Состояние задачи недоступно: ${e.message}`); }
    if (cowork.files.length) parts.push('Файлы рабочей папки:\n' + cowork.files.slice(0, 120).map((x) => `${x.path} (${x.mime || 'file'}, ${fmtSize(x.size)})`).join('\n'));
  }
  if (state.fileSelected) {
    parts.push(`Открытый файл ${state.fileSelected}${state.fileDirty ? ' (есть несохранённые правки)' : ''}:\n${$('workspaceFileEditor').value.slice(0, 30000)}`);
  }
  if (cowork.selected && !$('coworkProjectEditor').classList.contains('hidden')) {
    parts.push(`Файл проекта ${cowork.selected}:\n${$('coworkProjectEditor').value.slice(0, 30000)}`);
  }
  return parts.join('\n\n').slice(0, 100000);
}
async function coworkEnsureSession() {
  if (cowork.sessionId) return cowork.sessionId;
  const data = await coworkFetch('/v1/sessions', { project_state: await coworkProjectState() });
  cowork.sessionId = data.session_id;
  $('coworkSessionState').textContent = 'Сессия активна';
  $('coworkSessionState').className = 'state ok';
  return cowork.sessionId;
}
async function fileToAttachment(file) {
  if (file.size > 24 * 1024 * 1024) throw new Error(`${file.name}: больше 24 МиБ`);
  const dataUrl = await new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(String(reader.result));
    reader.onerror = () => reject(new Error(`Не удалось прочитать ${file.name}`));
    reader.readAsDataURL(file);
  });
  return { name: file.name, mime_type: file.type || 'application/octet-stream', data_base64: dataUrl.split(',', 2)[1] || '' };
}
function captureSelection() {
  const active = document.activeElement;
  if (active && typeof active.selectionStart === 'number' && active.selectionEnd > active.selectionStart) {
    const text = active.value.slice(active.selectionStart, active.selectionEnd);
    const label = active.id === 'workspaceFileEditor' ? (state.fileSelected || 'редактор') : active.id === 'coworkProjectEditor' ? (cowork.selected || 'файл проекта') : (active.getAttribute('aria-label') || 'текстовое поле');
    return { kind: TEXT_EXT.test(label) && !/\.(md|txt)$/i.test(label) ? 'code' : 'text', label, text };
  }
  const selection = window.getSelection();
  const text = selection ? String(selection).trim() : '';
  if (!text) return null;
  const node = selection.anchorNode && selection.anchorNode.parentElement;
  return { kind: node && node.closest('pre,code') ? 'code' : 'text', label: 'выделенный фрагмент', text };
}
function refreshSelectionStatus() {
  const candidate = captureSelection();
  $('coworkSelectionStatus').textContent = candidate ? `Выделено: ${candidate.label} · ${candidate.text.length} симв.`
    : cowork.selections.length ? `Ожидают отправки выделений: ${cowork.selections.length}` : 'Ничего не выделено.';
}
function addSelection(override) {
  const selected = captureSelection();
  if (!selected) { toast('Выделите текст или код', true); return; }
  if (cowork.selections.length >= 32) { toast('Не больше 32 выделений за ход', true); return; }
  cowork.selections.push({ ...selected, ...(override || {}) });
  refreshSelectionStatus();
  toast('Выделение добавлено к следующему ходу');
}
async function toggleRecording() {
  if (cowork.recorder && cowork.recorder.state === 'recording') { cowork.recorder.stop(); $('coworkRecord').textContent = 'Начать запись'; return; }
  if (!navigator.mediaDevices?.getUserMedia || !window.MediaRecorder) { toast('Запись не поддерживается браузером — прикрепите аудиофайл', true); return; }
  try {
    cowork.stream = await navigator.mediaDevices.getUserMedia({ audio: true });
    const mime = ['audio/webm;codecs=opus', 'audio/mp4', 'audio/webm'].find((x) => MediaRecorder.isTypeSupported?.(x));
    cowork.recorder = new MediaRecorder(cowork.stream, mime ? { mimeType: mime } : undefined);
    cowork.chunks = [];
    cowork.recorder.ondataavailable = (e) => { if (e.data && e.data.size) cowork.chunks.push(e.data); };
    cowork.recorder.onstop = async () => {
      try {
        const blob = new Blob(cowork.chunks, { type: cowork.recorder.mimeType || 'audio/webm' });
        const ext = blob.type.includes('mp4') ? 'm4a' : blob.type.includes('ogg') ? 'ogg' : 'webm';
        cowork.media.push(await fileToAttachment(new File([blob], `cowork-voice-${Date.now()}.${ext}`, { type: blob.type })));
        $('coworkComposeStatus').textContent = `Запись готова (${fmtSize(blob.size)}). Нажмите «Обновить отчёт».`;
      } catch (e) { fail(e); } finally { cowork.stream?.getTracks().forEach((t) => t.stop()); cowork.stream = null; }
    };
    cowork.recorder.start();
    $('coworkRecord').textContent = 'Остановить запись';
    $('coworkComposeStatus').textContent = 'Идёт запись…';
  } catch (e) { toast(`Нет доступа к микрофону: ${e.message}`, true); }
}
async function coworkTurn(event) {
  event.preventDefault();
  const text = $('coworkText').value.trim();
  if (!text && !cowork.selections.length && !cowork.media.length) { toast('Добавьте текст, выделение или вложение', true); return; }
  const button = $('coworkSendTurn');
  button.disabled = true;
  $('coworkComposeStatus').textContent = 'Посредник обновляет отчёт…';
  try {
    const sid = await coworkEnsureSession();
    const data = await coworkFetch(`/v1/sessions/${encodeURIComponent(sid)}/turn`, {
      text, project_state: await coworkProjectState(), selections: cowork.selections.slice(), attachments: cowork.media.slice()
    });
    if (!(data.revision > cowork.revision)) throw new Error('Получена устаревшая ревизия отчёта');
    cowork.revision = data.revision;
    coworkMessage('Вы', text || 'Переданы выделения или вложения');
    $('coworkReport').innerHTML = markdownHtml(data.report);
    $('coworkReportRevision').textContent = `v${data.revision}`;
    $('coworkReportTitle').textContent = 'Отчёт готов к проверке';
    $('coworkReportPanel').classList.remove('hidden');
    $('coworkConfirm').disabled = false;
    $('coworkConfirm').textContent = 'Подтвердить и отправить';
    $('coworkText').value = '';
    cowork.selections = []; cowork.media = [];
    $('coworkComposeStatus').textContent = `Отчёт обновлён: выделений ${data.selection_count ?? 0}, вложений ${data.attachment_count ?? 0}.`;
    refreshSelectionStatus();
    const audio = $('coworkSpeechReply');
    if (data.speech_wav_base64) { audio.src = `data:audio/wav;base64,${data.speech_wav_base64}`; audio.hidden = false; audio.play().catch(() => {}); } else audio.hidden = true;
  } catch (e) { $('coworkComposeStatus').textContent = e.message; fail(e); } finally { button.disabled = false; }
}
async function coworkConfirm() {
  if (!cowork.sessionId || !cowork.revision) return;
  if (!window.confirm(`Отправить отчёт v${cowork.revision} в очередь ASGEND?`)) return;
  const button = $('coworkConfirm');
  button.disabled = true;
  try {
    const result = await coworkFetch(`/v1/sessions/${encodeURIComponent(cowork.sessionId)}/confirm`, { revision: cowork.revision });
    button.textContent = `Создана задача ${result.task_id}`;
    $('coworkSessionState').textContent = 'Отправлено';
    coworkMessage('ASGEND', `Отчёт v${result.revision} принят. Задача ${result.task_id}.`);
    cowork.sessionId = ''; cowork.revision = 0;
    await refresh();
    await showDetails(result.task_id);
  } catch (e) { button.disabled = false; fail(e); }
}
async function loadCoworkFiles() {
  if (!state.taskId) { $('coworkProjectFiles').innerHTML = '<p class="muted pad small">Нет выбранной задачи.</p>'; $('coworkProjectLabel').textContent = 'Выберите задачу в рабочем пространстве.'; return; }
  const taskId = state.taskId;
  try {
    const data = await workspaceRequest('artifact_list', {}, taskId);
    if (taskId !== state.taskId) return;
    cowork.files = Array.isArray(data.artifacts) ? data.artifacts : [];
    $('coworkProjectLabel').textContent = `Задача ${taskId} · файлов: ${cowork.files.length}${data.truncated ? ' (список усечён)' : ''}`;
    $('coworkProjectFiles').innerHTML = cowork.files.length ? cowork.files.map((f) => `<button type="button" class="file-item${f.path === cowork.selected ? ' active' : ''}" data-cowork-file="${esc(f.path)}">
      ${ICON_FILE}<span title="${esc(f.path)}">${esc(f.path)}</span><span class="size">${esc(fmtSize(f.size))}</span></button>`).join('') : '<p class="muted pad small">Рабочая папка пуста.</p>';
  } catch (e) { $('coworkProjectFiles').innerHTML = `<p class="muted pad small">${esc(e.message)}</p>`; }
}
async function readBinary(path, size, mime) {
  const total = Number(size) || 0;
  if (total > 16 * 1024 * 1024) throw new Error('Предпросмотр ограничен 16 МиБ');
  const chunks = [];
  let offset = 0;
  while (offset < total) {
    const data = await workspaceRequest('read_bytes', { path, offset, limit: Math.min(1024 * 1024, total - offset) });
    const raw = atob(data.data_b64 || '');
    const bytes = new Uint8Array(raw.length);
    for (let i = 0; i < raw.length; ++i) bytes[i] = raw.charCodeAt(i);
    chunks.push(bytes);
    const next = Number(data.next_offset);
    if (!Number.isFinite(next) || next <= offset) throw new Error('Некорректный блок файла');
    offset = next;
  }
  return new Blob(chunks, { type: mime || 'application/octet-stream' });
}
function renderTextPreview() {
  const host = $('coworkPreview');
  const content = $('coworkProjectEditor').value;
  if (/\.html?$/i.test(cowork.selected)) {
    const frame = document.createElement('iframe');
    frame.setAttribute('sandbox', '');
    frame.title = 'Изолированный предпросмотр';
    frame.srcdoc = `<!doctype html><meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src data: blob:; style-src 'unsafe-inline'"><meta charset="utf-8">${content}`;
    host.replaceChildren(frame);
  } else {
    host.replaceChildren(el('pre', '', content));
  }
}
async function openCoworkFile(path) {
  const entry = cowork.files.find((x) => x.path === path);
  if (!entry) return;
  cowork.selected = path;
  $('coworkPreviewTitle').textContent = path;
  $('coworkPreviewMeta').textContent = `${entry.mime || 'file'} · ${fmtSize(entry.size)}`;
  if (cowork.objectUrl) { URL.revokeObjectURL(cowork.objectUrl); cowork.objectUrl = null; }
  const editor = $('coworkProjectEditor');
  const mime = entry.mime || '';
  $('coworkSaveProjectFile').disabled = true;
  loadCoworkFiles().catch(() => {});
  if (mime.startsWith('text/') || TEXT_EXT.test(path)) {
    try {
      const data = await workspaceRequest('read', { path });
      cowork.original = data.content || '';
      editor.value = cowork.original;
      editor.classList.remove('hidden');
      $('coworkAttachProjectSelection').disabled = false;
      renderTextPreview();
    } catch (e) { editor.classList.add('hidden'); $('coworkPreview').textContent = e.message; }
    return;
  }
  editor.classList.add('hidden');
  $('coworkAttachProjectSelection').disabled = true;
  const host = $('coworkPreview');
  try {
    const blob = await readBinary(path, entry.size, mime);
    cowork.objectUrl = URL.createObjectURL(blob);
    let node;
    if (mime === 'application/pdf') { node = document.createElement('iframe'); node.title = 'PDF'; node.src = cowork.objectUrl; }
    else if (mime.startsWith('image/')) { node = document.createElement('img'); node.alt = path; node.src = cowork.objectUrl; }
    else if (mime.startsWith('video/')) { node = document.createElement('video'); node.controls = true; node.src = cowork.objectUrl; }
    else if (mime.startsWith('audio/')) { node = document.createElement('audio'); node.controls = true; node.src = cowork.objectUrl; }
    else { node = el('a', '', `Скачать ${path.split('/').pop()}`); node.href = cowork.objectUrl; node.download = path.split('/').pop(); }
    host.replaceChildren(node);
  } catch (e) { host.innerHTML = `<p class="muted pad small">${esc(e.message)}</p>`; }
}
async function saveCoworkFile() {
  if (!state.taskId || !cowork.selected) return;
  try {
    const content = $('coworkProjectEditor').value;
    await workspaceRequest('write', { path: cowork.selected, content });
    cowork.original = content;
    $('coworkSaveProjectFile').disabled = true;
    toast('Файл сохранён');
  } catch (e) { fail(e); }
}

/* ===================================================================== */
/* 9. Settings                                                           */
/* ===================================================================== */
const settings = { draft: null, dirty: false, restartRequired: false, status: null, agentId: '', jsonError: '' };

function setConfigMessage(message, kind = '') { const node = $('configMessage'); node.textContent = message; node.className = `config-message ${kind}`; }
function updateConfigBadge() {
  const badge = $('configState');
  if (settings.dirty) { badge.textContent = 'Есть несохранённые изменения'; badge.className = 'state warn'; }
  else if (settings.restartRequired) { badge.textContent = 'Нужен перезапуск'; badge.className = 'state warn'; }
  else { badge.textContent = ''; badge.className = 'state'; }
  $('modelRestartNote').classList.toggle('hidden', !settings.restartRequired);
}
function markDirty(message) {
  settings.dirty = true;
  updateConfigBadge();
  setConfigMessage(message || 'Изменения пока только в браузере. Нажмите «Сохранить конфигурацию».');
  renderModels(); renderNodes(); renderAgents(); renderJsonEditors();
}
function draftModels() {
  const m = settings.draft.models;
  for (const key of ['models', 'decision_models', 'nodes']) if (!Array.isArray(m[key])) m[key] = [];
  if (!m.defaults || typeof m.defaults !== 'object') m.defaults = {};
  return m;
}

async function loadConfigs() {
  const data = await api('/api/configs');
  settings.draft = { main: data.main || {}, models: data.models || {}, agents: Array.isArray(data.agents) ? data.agents : [] };
  settings.dirty = false;
  settings.restartRequired = !!data.restart_required;
  settings.jsonError = '';
  updateConfigBadge();
  setConfigMessage(settings.restartRequired ? 'Файлы на диске отличаются от активной конфигурации — перезапустите сервер.' : '');
  renderModels(); renderNodes(); renderAgents(); renderJsonEditors();
}

async function saveConfigs() {
  if (!settings.draft) return;
  if (settings.jsonError) { setConfigMessage(settings.jsonError, 'error'); toast(settings.jsonError, true); return; }
  const button = $('saveConfigs');
  button.disabled = true;
  try {
    const result = await api('/api/configs', { method: 'PUT', body: JSON.stringify(settings.draft) });
    settings.dirty = false;
    settings.restartRequired = !!result.restart_required;
    updateConfigBadge();
    setConfigMessage(settings.restartRequired ? 'Сохранено. Перезапустите сервер, чтобы применить изменения.' : 'Сохранено.', 'success');
    toast('Конфигурация сохранена');
    renderModels();
  } catch (e) { setConfigMessage(e.message, 'error'); fail(e); } finally { button.disabled = false; }
}

/* Models */
async function loadModels() {
  settings.status = await api('/api/models');
  renderModels();
  renderNodes();
}
function renderModels() {
  const host = $('modelsList');
  const status = settings.status || {};
  const runtime = new Map([...(status.models || []), ...(status.decision_models || [])].map((m) => [`${m.kind}:${m.id}`, m]));
  const cfg = settings.draft ? draftModels() : { models: status.models || [], decision_models: status.decision_models || [], nodes: status.nodes || [], defaults: {} };
  const defaults = cfg.defaults || {};
  $('modelDefaults').textContent = `По умолчанию: ${status.default_model_id || defaults.model_id || '—'} · decision: ${status.decision_model_id || defaults.decision_model_id || '—'}`;
  const entries = [...cfg.models.map((m) => ['llm', m]), ...cfg.decision_models.map((m) => ['decision', m])];
  if (!entries.length) { host.innerHTML = '<p class="muted pad small">Профили моделей не заданы.</p>'; return; }
  const locked = settings.restartRequired || settings.dirty;
  host.innerHTML = entries.map(([kind, m]) => {
    const rt = runtime.get(`${kind}:${m.id}`);
    const ready = rt && rt.available && (!rt.managed || rt.running);
    const stateText = !rt ? 'Не загружена (нужен перезапуск)' : rt.running ? 'Процесс запущен' : rt.available ? 'Доступна' : 'Не готова';
    const managed = rt ? rt.managed : !!m.executable;
    const actions = [
      rt ? `<button type="button" class="text-btn" data-model-enable="${m.enabled ? 'disable' : 'enable'}" data-model-kind="${kind}" data-model-id="${esc(m.id)}">${m.enabled ? 'Выключить' : 'Включить'}</button>` : '',
      rt && managed ? (rt.running
        ? `<button type="button" class="text-btn" data-model-action="stop" data-model-kind="${kind}" data-model-id="${esc(m.id)}" ${locked ? 'disabled' : ''}>Остановить</button>`
        : `<button type="button" class="text-btn" data-model-action="start" data-model-kind="${kind}" data-model-id="${esc(m.id)}" ${locked || !m.enabled ? 'disabled' : ''}>Запустить</button>`) : '',
      `<button type="button" class="text-btn danger" data-model-remove="${esc(m.id)}" data-model-kind="${kind}">Удалить</button>`
    ].join('');
    const stateClass = ready ? 'ok' : m.enabled ? 'warn' : 'muted';
    const details = [kind === 'decision' ? 'decision' : null, m.model_role && m.model_role !== 'general' ? m.model_role : null,
      (m.input_modalities && m.input_modalities !== 'text') || (m.output_modalities && m.output_modalities !== 'text') ? `${m.input_modalities || 'text'} → ${m.output_modalities || 'text'}` : null,
      m.tier ? `tier ${m.tier}` : null].filter(Boolean).join(' · ');
    return `<article class="item-card">
      <h3>${esc(m.name || m.id)}<span class="state ${stateClass}">${m.enabled ? esc(stateText) : 'выключена'}</span></h3>
      <div class="line"><code>${esc(m.id)}</code> · ${esc(m.model_name || '')}${details ? ` · ${esc(details)}` : ''}</div>
      <div class="line">${esc(m.base_url || '—')}${m.node_id ? ` · узел ${esc(m.node_id)}` : ''}${m.auto_start ? ' · по требованию' : ''}${m.start_at_boot ? ' · при старте' : ''}</div>
      ${rt && rt.last_error ? `<div class="line error">${esc(rt.last_error)}</div>` : ''}
      <div class="row">${actions}</div></article>`;
  }).join('');
}
async function modelEnable(kind, id, enable) {
  if (settings.dirty && !window.confirm('Включение/выключение сразу записывает файл моделей и перечитает черновик. Несохранённые правки будут потеряны. Продолжить?')) return;
  try {
    await postJson(`/api/models/${kind}/${encodeURIComponent(id)}/${enable ? 'enable' : 'disable'}`);
    await Promise.all([loadModels(), loadConfigs()]);
    toast(`${id}: ${enable ? 'включена' : 'выключена'}`);
  } catch (e) { fail(e); }
}
async function modelRun(kind, id, action) {
  if (settings.restartRequired || settings.dirty) { toast('Сначала сохраните конфигурацию и перезапустите сервер', true); return; }
  if (action === 'stop' && !window.confirm(`Остановить ${id}?`)) return;
  try { await postJson(`/api/models/${kind}/${encodeURIComponent(id)}/${action}`); toast(action === 'start' ? `${id}: запущена` : `${id}: остановлена`); }
  catch (e) { fail(e); }
  await loadModels().catch(() => {});
}
function removeModel(kind, id) {
  if (!window.confirm(`Удалить профиль модели ${id} из черновика?`)) return;
  const cfg = draftModels();
  const list = kind === 'decision' ? cfg.decision_models : cfg.models;
  const index = list.findIndex((m) => m.id === id);
  if (index >= 0) list.splice(index, 1);
  markDirty(`Модель ${id} удалена из черновика.`);
}

/* Generic form dialog used for models and nodes */
let formDialogSubmit = null;
function openFormDialog(title, fields, values, onSubmit) {
  $('formDialogTitle').textContent = title;
  const host = $('formDialogFields');
  host.replaceChildren();
  for (const f of fields) {
    const wrap = el('div', `${f.wide ? 'wide' : ''} ${f.type === 'checkbox' ? 'check' : ''}`.trim());
    const id = `form-${f.key}`;
    const label = el('label', '', f.label);
    label.htmlFor = id;
    let input;
    if (f.type === 'textarea') { input = el('textarea'); input.rows = 3; input.value = Array.isArray(values[f.key]) ? values[f.key].join('\n') : String(values[f.key] ?? ''); }
    else if (f.type === 'select') {
      input = el('select');
      for (const [v, t] of (typeof f.options === 'function' ? f.options() : f.options)) input.appendChild(new Option(t, v));
      input.value = String(values[f.key] ?? '');
    } else {
      input = el('input');
      input.type = f.type || 'text';
      if (f.type === 'checkbox') input.checked = !!values[f.key]; else input.value = String(values[f.key] ?? '');
      for (const attr of ['min', 'max', 'step', 'pattern', 'placeholder']) if (f[attr] !== undefined) input.setAttribute(attr, String(f[attr]));
    }
    input.id = id; input.name = f.key;
    if (f.required) input.required = true;
    if (f.type === 'checkbox') wrap.append(input, label); else wrap.append(label, input);
    host.appendChild(wrap);
  }
  formDialogSubmit = () => {
    const out = {};
    for (const f of fields) {
      const input = $(`form-${f.key}`);
      if (f.type === 'checkbox') out[f.key] = input.checked;
      else if (f.type === 'number') out[f.key] = Number(input.value);
      else if (f.type === 'textarea') out[f.key] = lines(input.value);
      else out[f.key] = input.value.trim();
    }
    onSubmit(out);
  };
  $('formDialog').showModal();
}

const MODEL_FIELDS = [
  { key: 'id', label: 'ID', required: true, pattern: '[A-Za-z0-9_-]+' },
  { key: 'name', label: 'Название', required: true },
  { key: 'model_name', label: 'Имя модели в API', required: true },
  { key: 'base_url', label: 'Base URL', type: 'url', required: true, wide: true },
  { key: 'api_type', label: 'Тип API', type: 'select', options: [['openai_compatible', 'OpenAI-compatible'], ['systemone', 'System One']] },
  { key: 'node_id', label: 'Узел', type: 'select', options: () => [['', 'Без узла'], ...draftModels().nodes.map((n) => [n.id, `${n.name || n.id} · ${n.type || 'local'}`])] },
  { key: 'location_type', label: 'Размещение', type: 'select', options: [['local', 'Локально'], ['lan', 'LAN'], ['internet', 'Интернет']] },
  { key: 'model_role', label: 'Роль', type: 'select', options: [['general', 'Основная LLM'], ['multimodal', 'Мультимодальная'], ['voice_interpreter', 'Голосовой посредник']] },
  { key: 'runtime_adapter', label: 'Адаптер', type: 'select', options: [['openai_compatible', 'OpenAI-compatible'], ['llama_server_openai_compatible', 'llama-server (LFM3-Omni)']] },
  { key: 'tier', label: 'Tier' },
  { key: 'input_modalities', label: 'Вход (text,audio,image,video)' },
  { key: 'output_modalities', label: 'Выход (text,audio)' },
  { key: 'health_url', label: 'URL проверки готовности', type: 'url', wide: true },
  { key: 'api_key_env', label: 'Переменная окружения с API-ключом', wide: true, placeholder: 'ASGEND_REMOTE_LLM_API_KEY' },
  { key: 'executable', label: 'Исполняемый файл (для управляемого процесса)', wide: true },
  { key: 'model_path', label: 'Файл модели', wide: true },
  { key: 'working_directory', label: 'Рабочий каталог', wide: true },
  { key: 'args', label: 'Аргументы запуска (по одному на строку)', type: 'textarea', wide: true },
  { key: 'port', label: 'Порт', type: 'number', min: 0, max: 65535 },
  { key: 'temperature', label: 'Temperature', type: 'number', min: 0, max: 2, step: 0.1 },
  { key: 'startup_timeout_seconds', label: 'Тайм-аут запуска, с', type: 'number', min: 1, max: 900 },
  { key: 'request_timeout_seconds', label: 'Тайм-аут запроса, с', type: 'number', min: 1, max: 900 },
  { key: 'first_token_timeout_seconds', label: 'Тайм-аут первого токена, с', type: 'number', min: 1, max: 900 },
  { key: 'stream_idle_timeout_seconds', label: 'Тайм-аут простоя потока, с', type: 'number', min: 1, max: 900 },
  { key: 'enabled', label: 'Включена', type: 'checkbox' },
  { key: 'auto_start', label: 'Запуск по требованию', type: 'checkbox' },
  { key: 'start_at_boot', label: 'Запуск при старте', type: 'checkbox' }
];
const MODALITIES_IN = ['text', 'audio', 'image', 'video'];
const MODALITIES_OUT = ['text', 'audio'];
function validModalities(value, allowed) {
  const parts = String(value || '').split(',').map((x) => x.trim()).filter(Boolean);
  return parts.length > 0 && new Set(parts).size === parts.length && parts.every((x) => allowed.includes(x));
}
function addModel(decision) {
  if (!settings.draft) { toast('Конфигурация ещё не загружена', true); return; }
  const cfg = draftModels();
  const n = cfg.models.length + cfg.decision_models.length;
  const defaults = {
    id: decision ? `decision-${cfg.decision_models.length + 1}` : `llm-${cfg.models.length + 1}`, name: '', model_name: '',
    base_url: `http://127.0.0.1:${8100 + n}/v1`, api_type: decision ? 'systemone' : 'openai_compatible', node_id: '', location_type: 'local',
    model_role: 'general', runtime_adapter: 'openai_compatible', tier: decision ? 'decision' : 'medium', input_modalities: 'text', output_modalities: 'text',
    health_url: '', api_key_env: '', executable: '', model_path: '', working_directory: '.', args: [], port: 8100 + n, temperature: 0.2,
    startup_timeout_seconds: 120, request_timeout_seconds: 180, first_token_timeout_seconds: 180, stream_idle_timeout_seconds: 180,
    enabled: false, auto_start: false, start_at_boot: false
  };
  $('formDialogSave').textContent = 'Добавить в черновик';
  openFormDialog(decision ? 'Новая decision-модель' : 'Новая LLM', MODEL_FIELDS, defaults, (model) => {
    if (!/^[A-Za-z0-9_-]+$/.test(model.id)) throw new Error('ID: латиница, цифры, «-» и «_»');
    if ([...cfg.models, ...cfg.decision_models].some((m) => m.id === model.id)) throw new Error(`Модель ${model.id} уже существует`);
    if (!validModalities(model.input_modalities, MODALITIES_IN) || !validModalities(model.output_modalities, MODALITIES_OUT)) throw new Error('Модальности: вход — text,audio,image,video; выход — text,audio');
    if (model.runtime_adapter === 'llama_server_openai_compatible' && (model.model_role !== 'voice_interpreter' || !model.input_modalities.includes('audio'))) throw new Error('llama-server адаптер требует роль voice_interpreter и audio на входе');
    if (model.location_type === 'internet' && !model.base_url.startsWith('https://')) throw new Error('Для интернет-узла нужен HTTPS');
    const node = cfg.nodes.find((x) => x.id === model.node_id);
    if (node) { model.location_type = node.type || model.location_type; if (node.endpoint) model.base_url = node.endpoint; if (node.health_url && !model.health_url) model.health_url = node.health_url; if (node.api_type) model.api_type = node.api_type; }
    if (!model.node_id) delete model.node_id;
    model.api_key = '';
    model.shutdown_timeout_seconds = 10;
    model.total_timeout_seconds = 0;
    (decision ? cfg.decision_models : cfg.models).push(model);
    markDirty(`Модель ${model.id} добавлена в черновик.`);
  });
}

/* Nodes */
const NODE_FIELDS = [
  { key: 'id', label: 'ID', required: true, pattern: '[A-Za-z0-9_-]+' },
  { key: 'name', label: 'Название', required: true },
  { key: 'type', label: 'Тип', type: 'select', options: [['local', 'Локальное устройство'], ['lan', 'Локальная сеть'], ['internet', 'Интернет']] },
  { key: 'api_type', label: 'Тип API', type: 'select', options: [['openai_compatible', 'OpenAI-compatible'], ['systemone', 'System One']] },
  { key: 'endpoint', label: 'Endpoint (пусто для локальных процессов)', type: 'url', wide: true },
  { key: 'health_url', label: 'URL проверки готовности', type: 'url', wide: true },
  { key: 'api_key_env', label: 'Переменная окружения с API-ключом', wide: true },
  { key: 'description', label: 'Описание', wide: true },
  { key: 'enabled', label: 'Включён', type: 'checkbox' }
];
function renderNodes() {
  const host = $('nodesList');
  const nodes = settings.draft ? draftModels().nodes : (settings.status?.nodes || []);
  const models = settings.draft ? [...draftModels().models, ...draftModels().decision_models] : [];
  const labels = { local: 'Локальное устройство', lan: 'Локальная сеть', internet: 'Интернет' };
  host.innerHTML = nodes.length ? nodes.map((n) => {
    const attached = models.filter((m) => m.node_id === n.id).map((m) => m.name || m.id);
    return `<article class="item-card">
      <h3>${esc(n.name || n.id)}<span class="state ${n.enabled ? 'ok' : 'muted'}">${n.enabled ? 'включён' : 'выключен'}</span></h3>
      <div class="line"><code>${esc(n.id)}</code> · ${esc(labels[n.type] || n.type || '—')}${n.endpoint ? ` · ${esc(n.endpoint)}` : ''}${n.api_key_env ? ` · ключ из $${esc(n.api_key_env)}` : ''}</div>
      <div class="line">Модели: ${attached.length ? esc(attached.join(', ')) : 'нет'}</div>
      <div class="row"><button type="button" class="text-btn" data-node-toggle="${esc(n.id)}">${n.enabled ? 'Выключить' : 'Включить'}</button><button type="button" class="text-btn danger" data-node-remove="${esc(n.id)}">Удалить</button></div>
    </article>`;
  }).join('') : '<p class="muted pad small">Узлы не заданы.</p>';
}
function addNode() {
  if (!settings.draft) { toast('Конфигурация ещё не загружена', true); return; }
  const cfg = draftModels();
  $('formDialogSave').textContent = 'Добавить в черновик';
  openFormDialog('Новый узел', NODE_FIELDS, { id: `node-${cfg.nodes.length + 1}`, name: '', type: 'lan', api_type: 'openai_compatible', endpoint: '', health_url: '', api_key_env: '', description: '', enabled: false }, (node) => {
    if (!/^[A-Za-z0-9_-]+$/.test(node.id) || cfg.nodes.some((n) => n.id === node.id)) throw new Error('Недопустимый или занятый ID узла');
    if (node.type === 'internet' && !node.endpoint.startsWith('https://')) throw new Error('Интернет-узел должен использовать HTTPS');
    node.api_key = '';
    cfg.nodes.push(node);
    markDirty(`Узел ${node.id} добавлен в черновик.`);
  });
}
function toggleNode(id) {
  const node = draftModels().nodes.find((n) => n.id === id);
  if (!node) return;
  if (node.enabled) {
    const linked = [...draftModels().models, ...draftModels().decision_models].filter((m) => m.node_id === id).length;
    if (linked && !window.confirm(`Узел используется моделями (${linked}). После применения они станут недоступны. Продолжить?`)) return;
  }
  node.enabled = !node.enabled;
  markDirty();
}
function removeNode(id) {
  const cfg = draftModels();
  if ([...cfg.models, ...cfg.decision_models].some((m) => m.node_id === id)) { toast('Сначала отвяжите модели от этого узла', true); return; }
  if (!window.confirm(`Удалить узел ${id} из черновика?`)) return;
  cfg.nodes = cfg.nodes.filter((n) => n.id !== id);
  markDirty();
}

/* Agents */
function renderAgents() {
  const host = $('agentsList');
  const agents = settings.draft ? settings.draft.agents : [];
  if (!agents.some((a) => a.id === settings.agentId)) settings.agentId = agents[0]?.id || '';
  host.innerHTML = agents.length ? agents.map((a) => `<button type="button" class="${a.id === settings.agentId ? 'active' : ''}" data-agent="${esc(a.id)}">${esc(a.name || a.id)}<small>${esc(a.id)}</small></button>`).join('') : '<p class="muted pad small">Нет профилей</p>';
  const agent = agents.find((a) => a.id === settings.agentId);
  $('agentForm').classList.toggle('hidden', !agent);
  if (!agent) return;
  if (document.activeElement && $('agentForm').contains(document.activeElement)) return; // do not clobber typing
  $('agentId').value = agent.id;
  $('agentName').value = agent.name || '';
  $('agentDescription').value = agent.description || '';
  $('agentPrompt').value = agent.system_prompt || '';
  $('agentTools').value = (agent.tools || []).join('\n');
  $('agentSkills').value = (agent.skills || []).join('\n');
  const select = $('agentModel');
  const models = settings.draft ? draftModels().models : [];
  select.replaceChildren(new Option('Модель по умолчанию', ''), ...models.map((m) => new Option(`${m.name || m.id} (${m.id})`, m.id)));
  if (agent.model_id && !models.some((m) => m.id === agent.model_id)) select.appendChild(new Option(`${agent.model_id} (нет в реестре)`, agent.model_id));
  select.value = agent.model_id || '';
}
function agentFormChanged() {
  const agent = settings.draft?.agents.find((a) => a.id === settings.agentId);
  if (!agent) return;
  agent.name = $('agentName').value;
  agent.description = $('agentDescription').value;
  agent.system_prompt = $('agentPrompt').value;
  agent.tools = lines($('agentTools').value);
  agent.skills = lines($('agentSkills').value);
  agent.model_id = $('agentModel').value;
  settings.dirty = true;
  updateConfigBadge();
  setConfigMessage('Профиль изменён в черновике. Нажмите «Сохранить конфигурацию».');
  const button = $('agentsList').querySelector(`[data-agent="${CSS.escape(agent.id)}"]`);
  if (button) button.firstChild.textContent = agent.name || agent.id;
}
function addAgent() {
  if (!settings.draft) return;
  $('formDialogSave').textContent = 'Создать';
  openFormDialog('Новый профиль агента', [{ key: 'id', label: 'ID', required: true, pattern: '[A-Za-z0-9_-]+' }, { key: 'name', label: 'Название', required: true }], { id: 'new-agent', name: 'Новый агент' }, (v) => {
    if (!/^[A-Za-z0-9_-]+$/.test(v.id) || settings.draft.agents.some((a) => a.id === v.id)) throw new Error('Недопустимый или занятый ID');
    settings.draft.agents.push({ id: v.id, name: v.name, description: '', system_prompt: 'You are a helpful task execution agent. Follow the task instruction and return a concise, verifiable result.', model_id: '', skills: [], tools: [] });
    settings.agentId = v.id;
    markDirty(`Профиль ${v.id} добавлен в черновик.`);
  });
}
function removeAgent() {
  const agents = settings.draft?.agents || [];
  if (agents.length <= 1) { toast('Нельзя удалить последний профиль', true); return; }
  if (!window.confirm(`Удалить профиль ${settings.agentId}?`)) return;
  settings.draft.agents = agents.filter((a) => a.id !== settings.agentId);
  settings.agentId = '';
  markDirty();
}

/* Raw JSON */
const JSON_EDITORS = [['mainConfigEditor', 'main', 'config.json'], ['modelsConfigEditor', 'models', 'models.json'], ['agentsConfigEditor', 'agents', 'agents']];
function renderJsonEditors() {
  if (!settings.draft || settings.jsonError) return;
  for (const [id, key] of JSON_EDITORS) if (document.activeElement !== $(id)) $(id).value = JSON.stringify(settings.draft[key], null, 2);
}
function jsonEditorChanged(id, key, label) {
  try {
    const value = JSON.parse($(id).value);
    if (key === 'agents' && !Array.isArray(value)) throw new Error('ожидается массив профилей');
    if (key !== 'agents' && (typeof value !== 'object' || Array.isArray(value) || value === null)) throw new Error('ожидается объект');
    settings.draft[key] = value;
    settings.jsonError = '';
    settings.dirty = true;
    updateConfigBadge();
    setConfigMessage('JSON применён к черновику.');
  } catch (e) {
    settings.jsonError = `${label}: некорректный JSON — ${e.message}`;
    setConfigMessage(settings.jsonError, 'error');
  }
}

/* Resources */
async function loadResources() {
  const data = await api('/api/resources');
  $('resourceMode').textContent = data.selection_mode === 'local_bm25' ? 'Выбор ресурсов: локальный BM25 с автоиндексацией' : `Выбор ресурсов: ${data.selection_mode || 'decision-модель'}`;
  const paths = [['Индекс ресурсов', data.resource_index_path], ['Корень памяти проекта', data.project_memory_root], ['Индекс памяти', data.project_memory_index_path], ...Object.entries(data.directories || {})].filter(([, p]) => p);
  $('resourceDirectories').innerHTML = paths.map(([name, p]) => `<div><strong>${esc(name)}</strong><code>${esc(p)}</code></div>`).join('');
  const files = data.files || {};
  const labels = { skills: 'Skills', system_prompts: 'System prompts', tools: 'Tools / MCP', knowledge: 'Knowledge', instructions: 'Инструкции классификатора' };
  $('resourceGroups').innerHTML = Object.entries(labels).map(([key, label]) => {
    const items = files[key] || [];
    return `<article class="item-card"><h3>${esc(label)} · ${items.length}</h3>${items.length ? `<ul>${items.map((f) => `<li><code>${esc(f)}</code></li>`).join('')}</ul>` : '<p class="small">Нет файлов</p>'}</article>`;
  }).join('');
}

/* ===================================================================== */
/* 10. Boot and polling                                                  */
/* ===================================================================== */
async function refresh() {
  try {
    await Promise.all([loadHealth(), loadTasks()]);
    setConnection('ok', 'Подключено');
    if (state.taskId && $('view-chat').classList.contains('active')) await loadTaskChat(false);
  } catch (e) {
    if (token) setConnection('bad', 'Нет соединения');
    throw e;
  }
}

function bind() {
  document.querySelectorAll('[data-view-target]').forEach((b) => b.addEventListener('click', () => activateView(b.dataset.viewTarget)));
  document.querySelectorAll('[data-side-target]').forEach((b) => b.addEventListener('click', () => activateSide(b.dataset.sideTarget)));
  document.querySelectorAll('[data-settings-target]').forEach((b) => b.addEventListener('click', () => activateSettings(b.dataset.settingsTarget)));
  $('themeButton').addEventListener('click', () => setTheme(document.body.dataset.theme === 'dark' ? 'light' : 'dark'));
  const setNav = (open) => { $('app').classList.toggle('nav-open', open); $('scrim').hidden = !open; };
  $('sidebarOpen').addEventListener('click', () => setNav(true));
  $('sidebarClose').addEventListener('click', () => setNav(false));
  $('scrim').addEventListener('click', () => setNav(false));
  $('sidebar').addEventListener('click', (e) => { if (e.target.closest('[data-view-target], [data-workspace-task], #workspaceNewTask')) setNav(false); });
  $('panelToggle').addEventListener('click', () => setPanel($('sidePanel').classList.contains('hidden')));
  $('panelClose').addEventListener('click', () => setPanel(false));
  for (const id of ['quickTaskText', 'taskFollowupText', 'task', 'coworkText']) $(id).addEventListener('input', () => autoGrow($(id)));
  $('tokenButton').addEventListener('click', async () => { forgetToken(); await askToken(); boot(); });

  // tasks
  $('workspaceTaskSearch').addEventListener('input', renderTaskSidebar);
  $('workspaceTaskList').addEventListener('click', (e) => { const b = e.target.closest('[data-workspace-task]'); if (b) showDetails(b.dataset.workspaceTask); });
  $('workspaceRefreshTasks').addEventListener('click', () => loadTasks().catch(fail));
  $('workspaceNewTask').addEventListener('click', () => { closeTask(); activateView('chat', false); $('quickTaskText').focus(); });
  $('statusFilter').addEventListener('change', () => loadTasks().catch(fail));
  const tableClick = (e) => {
    const d = e.target.closest('[data-detail]'), c = e.target.closest('[data-cancel]'), r = e.target.closest('[data-retry]');
    if (d) showDetails(d.dataset.detail); else if (c) cancelTask(c.dataset.cancel); else if (r) retryTask(r.dataset.retry);
  };
  $('tasksBody').addEventListener('click', tableClick);
  $('deadLettersBody').addEventListener('click', tableClick);
  $('refreshDeadLetters').addEventListener('click', () => loadDeadLetters().catch(fail));

  $('submitForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const task = $('task').value.trim();
    if (!task) return;
    if (!confirmDiscard('отправить новую задачу')) return;
    const button = $('submitButton');
    button.disabled = true;
    $('submitMessage').textContent = 'Сохраняем…';
    try {
      const data = await submitTask({ task, priority: Number($('priority').value), session: $('session').value.trim(), agent: $('agentSelect').value });
      $('submitMessage').textContent = `Принята: ${data.task_id}`;
      $('task').value = '';
      clearEditor();
      await refresh();
      await showDetails(data.task_id);
    } catch (err) { $('submitMessage').textContent = err.message; fail(err); } finally { button.disabled = false; }
  });
  $('quickTaskForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const task = $('quickTaskText').value.trim();
    if (!task) return;
    const button = $('quickTaskSubmit');
    button.disabled = true;
    try {
      const data = await submitTask({ task, agent: $('quickAgent').value });
      $('quickTaskText').value = '';
      await refresh();
      await showDetails(data.task_id);
    } catch (err) { fail(err); } finally { button.disabled = false; }
  });
  $('taskFollowupForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const task = $('taskFollowupText').value.trim();
    if (!task || !state.taskId) return;
    if (!confirmDiscard('создать задачу-продолжение')) return;
    const button = $('taskFollowupSubmit');
    button.disabled = true;
    try {
      const current = state.task || await api(taskPath(state.taskId));
      const data = await submitTask({ task, session: current.session_id || state.taskId });
      $('taskFollowupText').value = '';
      autoGrow($('taskFollowupText'));
      clearEditor();
      await refresh();
      await showDetails(data.task_id);
    } catch (err) { fail(err); } finally { button.disabled = false; }
  });
  $('taskFollowupText').addEventListener('keydown', (e) => { if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) $('taskFollowupForm').requestSubmit(); });
  $('quickTaskText').addEventListener('keydown', (e) => { if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) $('quickTaskForm').requestSubmit(); });
  $('cancelChatTask').addEventListener('click', () => state.taskId && cancelTask(state.taskId));
  $('retryChatTask').addEventListener('click', () => state.taskId && retryTask(state.taskId));
  $('closeDetail').addEventListener('click', closeTask);
  $('answerOpen').addEventListener('click', () => {
    const fromResult = state.task?.result ? questionsFrom(state.task.result) : [];
    const questions = state.pendingQuestions.length ? state.pendingQuestions : fromResult.length ? fromResult : [{ question: 'Ответ для агента' }];
    showQuestions(-3, questions); /* negative id: explicit request, never deduplicated */
  });
  $('answerDismiss').addEventListener('click', () => $('questionDialog').close());
  $('questionDialogForm').addEventListener('submit', submitAnswers);

  // files
  $('workspaceFiles').addEventListener('click', (e) => {
    const dir = e.target.closest('[data-workspace-dir]'), file = e.target.closest('[data-workspace-file]');
    if (dir) { if (confirmDiscard('перейти в другую папку')) { clearEditor(); loadWorkspaceFiles(dir.dataset.workspaceDir); } }
    else if (file) openWorkspaceFile(file.dataset.workspaceFile);
  });
  $('workspaceFolderUp').addEventListener('click', () => { if (confirmDiscard('перейти в другую папку')) { clearEditor(); loadWorkspaceFiles(parentPath(state.filePath)); } });
  $('workspaceRefreshFiles').addEventListener('click', () => loadWorkspaceFiles(state.filePath));
  $('workspaceFileEditor').addEventListener('input', () => { state.fileDirty = $('workspaceFileEditor').value !== state.fileOriginal; updateEditorState(); });
  $('workspaceFileEditor').addEventListener('keydown', (e) => { if (e.key === 's' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); saveWorkspaceFile(); } });
  $('workspaceSaveFile').addEventListener('click', saveWorkspaceFile);
  $('workspaceCreateFile').addEventListener('click', createWorkspaceFile);
  $('workspaceNewFileName').addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); createWorkspaceFile(); } });

  // plan
  bindPlanForm('todoForm', 'todoTitle', 'todo');
  bindPlanForm('goalForm', 'goalTitle', 'goal');
  bindPlanList('todoItems');
  bindPlanList('goalItems');
  $('refreshPlan').addEventListener('click', () => loadPlan().catch(fail));

  // cowork
  document.addEventListener('mouseup', refreshSelectionStatus);
  document.addEventListener('keyup', refreshSelectionStatus);
  for (const id of ['coworkAddSelection', 'coworkAttachProjectSelection']) $(id).addEventListener('mousedown', (e) => e.preventDefault());
  $('coworkAddSelection').addEventListener('click', () => addSelection());
  $('coworkAttachProjectSelection').addEventListener('click', () => addSelection({ label: cowork.selected, kind: 'code' }));
  $('coworkMediaFiles').addEventListener('change', async (e) => {
    try { for (const file of Array.from(e.target.files || [])) cowork.media.push(await fileToAttachment(file)); $('coworkComposeStatus').textContent = `Вложений: ${cowork.media.length}`; }
    catch (err) { fail(err); } finally { e.target.value = ''; }
  });
  $('coworkRecord').addEventListener('click', toggleRecording);
  $('coworkForm').addEventListener('submit', coworkTurn);
  $('coworkConfirm').addEventListener('click', coworkConfirm);
  $('coworkRefreshFiles').addEventListener('click', () => loadCoworkFiles().catch(fail));
  $('coworkProjectFiles').addEventListener('click', (e) => { const b = e.target.closest('[data-cowork-file]'); if (b) openCoworkFile(b.dataset.coworkFile).catch(fail); });
  $('coworkProjectEditor').addEventListener('input', () => { $('coworkSaveProjectFile').disabled = $('coworkProjectEditor').value === cowork.original; renderTextPreview(); });
  $('coworkSaveProjectFile').addEventListener('click', saveCoworkFile);

  // settings
  $('saveConfigs').addEventListener('click', saveConfigs);
  $('reloadConfigs').addEventListener('click', () => { if (!settings.dirty || window.confirm('Отбросить черновик и перечитать файлы с диска?')) loadConfigs().catch(fail); });
  $('refreshModels').addEventListener('click', () => loadModels().catch(fail));
  $('addModel').addEventListener('click', () => addModel(false));
  $('addDecisionModel').addEventListener('click', () => addModel(true));
  $('modelsList').addEventListener('click', (e) => {
    const en = e.target.closest('[data-model-enable]'), run = e.target.closest('[data-model-action]'), rm = e.target.closest('[data-model-remove]');
    if (en) modelEnable(en.dataset.modelKind, en.dataset.modelId, en.dataset.modelEnable === 'enable');
    else if (run) modelRun(run.dataset.modelKind, run.dataset.modelId, run.dataset.modelAction);
    else if (rm) removeModel(rm.dataset.modelKind, rm.dataset.modelRemove);
  });
  $('addNode').addEventListener('click', addNode);
  $('nodesList').addEventListener('click', (e) => {
    const t = e.target.closest('[data-node-toggle]'), r = e.target.closest('[data-node-remove]');
    if (t) toggleNode(t.dataset.nodeToggle); else if (r) removeNode(r.dataset.nodeRemove);
  });
  $('addAgent').addEventListener('click', addAgent);
  $('removeAgent').addEventListener('click', removeAgent);
  $('agentsList').addEventListener('click', (e) => { const b = e.target.closest('[data-agent]'); if (b) { settings.agentId = b.dataset.agent; document.activeElement?.blur(); renderAgents(); } });
  for (const id of ['agentName', 'agentDescription', 'agentPrompt', 'agentTools', 'agentSkills']) $(id).addEventListener('input', agentFormChanged);
  $('agentModel').addEventListener('change', agentFormChanged);
  for (const [id, key, label] of JSON_EDITORS) $(id).addEventListener('input', () => jsonEditorChanged(id, key, label));
  $('refreshResources').addEventListener('click', () => loadResources().catch(fail));
  $('formDialogCancel').addEventListener('click', () => $('formDialog').close());
  $('formDialogForm').addEventListener('submit', (e) => {
    e.preventDefault();
    try { if (formDialogSubmit) formDialogSubmit(); $('formDialog').close(); } catch (err) { fail(err); }
  });

  window.addEventListener('beforeunload', (event) => {
    if (state.fileDirty || state.fileSaving || settings.dirty) { event.preventDefault(); event.returnValue = ''; }
  });
}

let pollTimer = null;
let slowTimer = null;
async function boot() {
  try {
    if (!token) await askToken();
    if (!token) { setConnection('muted', 'Требуется токен'); return; }
    await refresh();
    const savedTask = store.get('sessionStorage', 'ao_current_task');
    activateView(store.get('sessionStorage', 'ao_active_view') || 'chat', false);
    if (savedTask && !state.taskId && state.tasks.some((t) => t.task_id === savedTask)) await showDetails(savedTask);
    await Promise.allSettled([loadPlan(), loadAgents(), loadModels(), loadConfigs(), loadResources()]);
  } catch (e) {
    fail(e);
  }
  clearInterval(pollTimer); clearInterval(slowTimer);
  // Fast loop: queue and active chat. Slow loop: model status and plan.
  pollTimer = setInterval(() => { if (!document.hidden && token) refresh().catch(() => {}); }, 2500);
  slowTimer = setInterval(() => { if (!document.hidden && token) { loadModels().catch(() => {}); loadPlan().catch(() => {}); } }, 10000);
}

function init() {
  setTheme(store.get('localStorage', 'ao_ui_theme') || (window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light'));
  bind();
  activateSide(store.get('sessionStorage', 'ao_side_view') || 'files');
  activateSettings(store.get('sessionStorage', 'ao_settings_view') || 'models');
  renderTaskHeader(null);
  updateEditorState();
  if ('serviceWorker' in navigator && location.protocol === 'http:') {
    window.addEventListener('load', () => navigator.serviceWorker.register('/sw.js').catch(() => {}));
  }
  console.info(`ASGEND WebUI ${UI_VERSION}`);
  boot();
}

if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init); else init();
