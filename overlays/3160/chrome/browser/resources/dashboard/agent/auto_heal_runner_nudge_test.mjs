// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Run: node --test chrome/browser/resources/dashboard/agent/auto_heal_runner_nudge_test.mjs
// Drives the real auto-heal runner with a scripted model and a fake headless
// page, to check stuck detection, nudges and human actions end to end. The
// dashboard modules are browser ES modules with .js extensions, so the
// directory is copied to a temp folder marked as an ES module package.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import {fileURLToPath, pathToFileURL} from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'heal-runner-'));
for (const sub of ['agent', 'actions']) {
  fs.cpSync(path.join(here, '..', sub), path.join(tmp, sub), {
    recursive: true,
    filter: (f) => !/node_modules|__pycache__/.test(f),
  });
}
fs.writeFileSync(path.join(tmp, 'package.json'), '{"type": "module"}');
const {nudgeOrder} = await import(
    pathToFileURL(path.join(tmp, 'agent', 'nudge_policy.js')).href);
const {createDashboardAutoHealAgentRunner} = await import(
    pathToFileURL(path.join(tmp, 'agent', 'dashboard_auto_heal_agent_runner.js')).href);

/** A chat reply readable whichever provider the settings resolve to. */
const reply = (text) => ({ok: true, body: JSON.stringify({
  message: {content: text},
  choices: [{message: {content: text}}],
  content: [{type: 'text', text}],
  candidates: [{content: {parts: [{text}]}}],
})});

const quiet = console.log;
console.log = () => {};
test.after(() => { console.log = quiet; });

/**
 * A fake page that never changes, and a model that keeps asking for the same
 * click. Returns the runner plus counters.
 */
function harness({onAction} = {}) {
  const calls = {model: 0, actions: []};
  const page = {ok: true, url: 'https://shop.test/cart', title: 'Cart',
    page_text: 'Your cart', target_id: 'T1'};
  const windowRef = {
    chrome: {send: () => {}},
    dashboardAgentExecuteActionsHeadless: async (body) => {
      const step = body.actions[0];
      calls.actions.push(step.action);
      if (onAction) onAction(step, calls);
      return {...page, actions_ok: true};
    },
  };
  const dashboardHandler = {
    getEffectiveSettings: async () => ({settings: {agent: {provider: 'ollama', model: 'test'}}}),
    agentOllamaChat: async () => {
      calls.model += 1;
      return reply('{"action":"click","coordinate":{"x":100,"y":100}}');
    },
  };
  const runner = createDashboardAutoHealAgentRunner({windowRef, dashboardHandler, chromeSend: () => {}});
  return {runner, calls};
}

test('a click that changes nothing gets nudged, and forced nudges skip the model', async () => {
  const {runner, calls} = harness();
  const progress = [];
  const res = await runner.runInvestigatorAssistantHandoff('heal it', {
    diagnoseTurns: 12, applyTurns: 2, healCategory: 'not_interactable',
    onProgress: (p) => progress.push(p),
  });
  const nudges = res.trace.filter((t) => t.nudge).map((t) => t.nudge);
  assert.ok(nudges.length >= 1, JSON.stringify(res.trace.slice(0, 6)));
  // Nudges are sampled, so check what holds for every draw: each nudge suits
  // this failure, none repeats, and after the limit the run is ended by the
  // forced give-up (an agent_finish that no model asked for).
  const allowed = new Set([...nudgeOrder('no_change', 'not_interactable'), 'give_up']);
  for (const n of nudges) assert.ok(allowed.has(n), n);
  assert.equal(new Set(nudges).size, nudges.length, nudges.join());
  // The run ends either by the forced give-up, or by its turn budget (12 at
  // most) if the nudges used it up first.
  const summary = res.diagnose.lastFinish?.summary || '';
  assert.ok(/stayed stuck after several different nudges/.test(summary) ||
      res.diagnose.error === 'diagnose_turn_budget_exceeded', summary || res.diagnose.error);
  assert.ok(nudges.length >= 3, nudges.join());
  assert.ok(calls.model < calls.actions.length + 2, `model ${calls.model}, actions ${calls.actions.length}`);
});

test('no two user messages in a row reach the model', async () => {
  const seen = [];
  const windowRef = {
    chrome: {send: () => {}},
    dashboardAgentExecuteActionsHeadless: async () => ({ok: true, url: 'https://a.test/', title: 'A', page_text: 'same', target_id: 'T'}),
  };
  const dashboardHandler = {
    getEffectiveSettings: async () => ({settings: {agent: {provider: 'ollama', model: 'test'}}}),
    agentOllamaChat: async (payload) => {
      seen.push(payload.messages.map((m) => m.role));
      return reply('{"action":"click","coordinate":{"x":5,"y":5}}');
    },
  };
  const r = createDashboardAutoHealAgentRunner({windowRef, dashboardHandler, chromeSend: () => {}});
  await r.runInvestigatorAssistantHandoff('x', {diagnoseTurns: 10, applyTurns: 2});
  for (const roles of seen) {
    for (let i = 1; i < roles.length; i += 1) {
      assert.ok(!(roles[i] === 'user' && roles[i - 1] === 'user'), roles.join(','));
    }
  }
  assert.ok(seen.length > 0);
});

test('a human cancel stops the run at the next turn', async () => {
  let runner;
  const h = harness({onAction: (_step, calls) => {
    if (calls.actions.length === 2) runner.reportHumanAction({kind: 'cancel'});
  }});
  runner = h.runner;
  const res = await runner.runInvestigatorAssistantHandoff('x', {diagnoseTurns: 12, applyTurns: 2});
  assert.equal(res.status, 'canceled');
  assert.equal(h.calls.actions.length, 2);
});

test('login walls stop with human_required instead of nudging', async () => {
  const {runner} = harness();
  const res = await runner.runInvestigatorAssistantHandoff('x', {
    diagnoseTurns: 12, applyTurns: 2, healCategory: 'auth_wall'});
  assert.equal(res.status, 'blocked');
  assert.equal(res.diagnose.error, 'human_required');
});

/** A runner whose model clicks until a human presses Escape, then solves. */
function humanFixHarness({solve}) {
  let escaped = false;
  let runner;
  const windowRef = {
    chrome: {send: () => {}},
    dashboardAgentExecuteActionsHeadless: async () => {
      calls += 1;
      if (calls === 4) {
        escaped = true;
        runner.reportHumanAction({kind: 'key', key: 'Escape'});
      }
      return {ok: true, url: 'https://shop.test/cart', title: 'Cart', page_text: 'same', target_id: 'T1'};
    },
  };
  let calls = 0;
  const dashboardHandler = {
    getEffectiveSettings: async () => ({settings: {agent: {provider: 'ollama', model: 'test'}}}),
    agentOllamaChat: async () => reply(escaped && solve ?
        '{"action":"complete","status":"solved","summary":"done"}' :
        '{"action":"click","coordinate":{"x":100,"y":100}}'),
  };
  runner = createDashboardAutoHealAgentRunner({windowRef, dashboardHandler, chromeSend: () => {}});
  return runner;
}

test('a human fix is credited only when the run goes on to solve the objective', async () => {
  for (const solve of [true, false]) {
    const runner = humanFixHarness({solve});
    const res = await runner.runInvestigatorAssistantHandoff('x', {
      diagnoseTurns: 8, applyTurns: 2, healCategory: 'not_interactable'});
    const human = runner.nudgeStats().log.filter((e) => e.source === 'human');
    if (solve) {
      assert.equal(res.status, 'solved');
      assert.equal(human.length, 1, JSON.stringify(runner.nudgeStats().log));
      assert.equal(human[0].nudge, 'escape');
    } else {
      assert.notEqual(res.status, 'solved');
      assert.equal(human.length, 0, JSON.stringify(human));
    }
  }
});
