// Browser driver for the §16.2 WebUI regressions (Node + Playwright).
//
//   node webui.js URL TOKEN MODE TASK_TEXT [SCREENSHOT]
//
// MODE "dialog":    log in, create a task from the quick form, wait for the
//                   answer in the task chat.
// MODE "questions": same, but the task asks a batch of questions; every
//                   question gets its own answer in one dialog.
// Prints one JSON line with the observations; exit code 77 if Playwright is
// missing, 1 on a failed check.
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log(JSON.stringify({ skip: String(e.message || e) })); process.exit(77); }

const [url, token, mode, taskText, screenshot] = process.argv.slice(2);
const fail = (message, extra) => { console.log(JSON.stringify({ ok: false, message, ...extra })); process.exit(1); };

(async () => {
  let browser;
  try { browser = await chromium.launch(); } catch (e) { console.log(JSON.stringify({ skip: 'chromium: ' + e.message })); process.exit(77); }
  const page = await browser.newPage({ viewport: { width: 1280, height: 860 } });
  const errors = [];
  page.on('pageerror', (e) => errors.push(String(e)));
  page.on('console', (m) => { if (m.type() === 'error') errors.push(m.text()); });
  const out = { ok: true, mode, errors };
  try {
    const started = Date.now();
    await page.goto(url, { waitUntil: 'domcontentloaded' });
    await page.waitForSelector('#tokenDialog[open]', { timeout: 10000 });
    await page.fill('#tokenInput', token);
    await page.click('#tokenDialog button[type=submit]');
    await page.waitForFunction(() => /Подключено/.test(document.querySelector('#connection')?.textContent || ''), null, { timeout: 10000 });
    out.connected_ms = Date.now() - started;

    await page.fill('#quickTaskText', taskText);
    await page.click('#quickTaskSubmit');

    if (mode === 'questions') {
      await page.waitForFunction(() => document.querySelector('#questionDialog')?.open, null, { timeout: 30000 });
      const items = page.locator('#questionList .q-item');
      out.question_count = await items.count();
      out.title = await page.textContent('#questionTitle');
      out.legends = await page.$$eval('#questionList .q-item legend', (ls) => ls.map((l) => l.textContent));
      // Answer every question: the first by an option button, the rest by text.
      out.answers = [];
      for (let i = 0; i < out.question_count; ++i) {
        const item = items.nth(i);
        const option = item.locator('.options button').first();
        if (i === 0 && await option.count()) { await option.click(); }
        else { await item.locator('.q-answer').fill(`Ответ номер ${i + 1}`); }
        out.answers.push(await item.locator('.q-answer').inputValue());
      }
      await page.click('#answerSubmit');
      await page.waitForFunction(() => !document.querySelector('#questionDialog')?.open, null, { timeout: 10000 });
    }

    await page.waitForFunction(() => /Завершена|Ошибка/.test(document.querySelector('#taskChatStatus')?.textContent || ''), null, { timeout: 60000 });
    out.status = (await page.textContent('#taskChatStatus')).trim();
    out.chat = (await page.innerText('#taskChatEvents')).slice(-4000);
    out.total_ms = Date.now() - started;
    if (screenshot) await page.screenshot({ path: screenshot, fullPage: false });
  } catch (e) {
    if (screenshot) { try { await page.screenshot({ path: screenshot }); } catch (_) { /* ignore */ } }
    await browser.close();
    fail(String(e.message || e), { errors, partial: out });
  }
  await browser.close();
  console.log(JSON.stringify(out));
})();
