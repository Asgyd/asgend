/* Removed in phase 3 (spec §6): the web UI agent list and editor.
 * Agents are assembled per task by the orchestrator. Kept for reference;
 * not loaded. Originally in ui/app.js. */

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

