// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Run: node --test chrome/browser/resources/dashboard/agent/stuck_detector_test.mjs
// The modules under test are browser ES modules with a .js extension, so copy
// them to temp .mjs files before importing them.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import {fileURLToPath, pathToFileURL} from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'stuck-'));
const load = async (name) => {
  const tmp = path.join(dir, name.replace(/\.js$/, '.mjs'));
  fs.copyFileSync(path.join(here, name), tmp);
  return import(pathToFileURL(tmp).href);
};
const d = await load('stuck_detector.js');
const p = await load('nudge_policy.js');

// Commands in the shape normalizeAgentCommandForExecution produces.
const act = (action, params = {}) => ({command: 'call_action', payload: {action, params}});
const click = (x, y) => act('click', {coordinates: {x, y}, humanOffset: false});
const unchanged = (url = 'https://a.test/x') => ({ok: true, url, context_status: 'UNCHANGED'});
const changed = (url) => ({ok: true, url, context_status: 'DELTA'});
const fail = (error) => ({ok: false, error});

test('fingerprints look inside call_action', () => {
  const keys = [click(10, 20), act('click', {target_id: 4}),
    act('scroll', {direction: 'down', distance: 600}),
    act('type', {target_id: 3, text: 'hi'})].map(d.actionFingerprint);
  assert.equal(new Set(keys).size, 4, keys.join('\n'));
});

test('near clicks are the same target, far ones are not', () => {
  const a = d.describeAction(click(100, 100));
  assert.ok(d.sameTarget(a, d.describeAction(click(108, 95))));
  assert.ok(!d.sameTarget(a, d.describeAction(click(140, 100))));
  assert.ok(!d.sameTarget(a, d.describeAction(act('scroll', {direction: 'down', distance: 1}))));
});

test('a click that "works" but changes nothing becomes stuck', () => {
  const det = d.createStuckDetector();
  let r;
  for (let i = 0; i < 2; i += 1) r = det.observe({command: click(100, 100 + i), result: unchanged()});
  assert.equal(r.stuck, false, 'two turns is not enough');
  r = det.observe({command: click(101, 100), result: unchanged()});
  assert.equal(r.stuck, true);
  assert.equal(r.type, d.STUCK_TYPES.NO_CHANGE);
});

test('progress clears pressure', () => {
  const det = d.createStuckDetector();
  det.observe({command: click(100, 100), result: unchanged()});
  det.observe({command: click(100, 100), result: unchanged()});
  const r = det.observe({command: click(100, 100), result: changed('https://a.test/next')});
  assert.equal(r.progress, true);
  assert.equal(r.pressure, 0);
  assert.equal(r.lastGoodUrl, 'https://a.test/next');
});

test('different failing actions are not mistaken for a repeat', () => {
  const det = d.createStuckDetector();
  const r1 = det.observe({command: click(10, 10), result: fail('boom 1')});
  const r2 = det.observe({command: act('scroll', {direction: 'down', distance: 600}), result: fail('other')});
  const r3 = det.observe({command: act('type', {target_id: 2, text: 'x'}), result: fail('third')});
  for (const r of [r1, r2, r3]) assert.ok(!r.signals.includes('repeat'));
  assert.equal(r3.stuck, false);
});

test('the same error repeating builds pressure, ignoring numbers', () => {
  const det = d.createStuckDetector();
  let r;
  for (const ms of [1500, 1503, 1499, 1501]) {
    r = det.observe({command: act('click', {target_id: 7}), result: fail(`Wait timeout after ${ms}ms`)});
  }
  assert.equal(r.stuck, true);
  assert.equal(r.type, d.STUCK_TYPES.SAME_ERROR);
});

test('A B A B is a cycle', () => {
  assert.ok(d.hasCycle(['a', 'b', 'a', 'b']));
  assert.ok(d.hasCycle(['x', 'a', 'b', 'c', 'a', 'b', 'c']));
  assert.ok(!d.hasCycle(['a', 'a', 'a', 'a']));
  assert.ok(!d.hasCycle(['a', 'b', 'c', 'd']));
  const det = d.createStuckDetector();
  let r;
  for (let i = 0; i < 4; i += 1) {
    r = det.observe({
      command: i % 2 ? act('scroll', {direction: 'down', distance: 600}) : act('scroll', {direction: 'up', distance: 600}),
      result: unchanged(),
    });
  }
  assert.ok(r.signals.includes('cycle'));
  assert.equal(r.stuck, true);
});

test('human or busy turns are neutral: no pressure, no progress', () => {
  const det = d.createStuckDetector();
  det.observe({command: click(1, 1), result: unchanged()});
  det.observe({command: click(1, 1), result: unchanged()});
  const h = det.observe({command: click(1, 1), result: unchanged(), human: [{kind: 'click'}]});
  assert.equal(h.neutral, 'human');
  assert.equal(h.stuck, false);
  const b = det.observe({command: click(1, 1), result: fail('Page is still loading')});
  assert.equal(b.neutral, 'page_busy');
  assert.equal(b.pressure, h.pressure);
});

test('read-only commands never count as no_change', () => {
  const det = d.createStuckDetector();
  const r = det.observe({command: {command: 'dashboard_get_script_step', payload: {script_id: 's', step_index: 1}},
    result: {ok: true, context_status: 'UNCHANGED'}});
  assert.ok(!r.signals.includes('no_change'));
});

// ---- nudge policy ----

const seq = (...xs) => { let i = 0; return () => xs[i++ % xs.length]; };

test('nudge order puts the heal category first', () => {
  const o = p.nudgeOrder('no_change', 'not_interactable');
  assert.deepEqual(o.slice(0, 2), ['dismiss_overlay', 'escape']);
  assert.equal(p.nudgeOrder('failed', 'locator_not_found')[0], 'refresh_context');
});

test('a nudge is not repeated in one run, and the run gives up after the limit', () => {
  const pol = p.createNudgePolicy({random: seq(0.3, 0.6, 0.9, 0.1)});
  const ctx = {stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'};
  const ids = [];
  for (let i = 0; i < p.MAX_NUDGES_PER_RUN; i += 1) ids.push(pol.choose(ctx).id);
  assert.equal(new Set(ids).size, ids.length);
  const last = pol.choose(ctx);
  assert.equal(last.id, 'give_up');
  assert.equal(last.force.status, 'blocked');
});

test('auth walls and bot checks go to a human, not a nudge', () => {
  const pol = p.createNudgePolicy();
  assert.equal(pol.choose({stuckType: 'failed', healCategory: 'auth_wall'}).id, 'human_only');
  assert.equal(pol.choose({stuckType: 'failed', healCategory: 'blocked_or_challenge'}).id, 'human_only');
});

test('return_to_last_good navigates to the remembered URL, only when it differs', () => {
  for (let i = 0; i < 10; i += 1) {
    const c = p.createNudgePolicy({random: Math.random}).choose({
      stuckType: 'cycle', healCategory: 'context_mismatch',
      lastGoodUrl: 'https://a.test/ok', currentUrl: 'https://a.test/ok'});
    assert.notEqual(c.id, 'return_to_last_good');
  }
  let got = null;
  for (let i = 0; i < 50 && !got; i += 1) {
    const c = p.createNudgePolicy().choose({
      stuckType: 'cycle', healCategory: 'context_mismatch',
      lastGoodUrl: 'https://a.test/ok', currentUrl: 'https://a.test/bad'});
    if (c.id === 'return_to_last_good') got = c;
  }
  assert.ok(got, 'should be chosen sometimes when the URL differs');
  assert.deepEqual(got.force, {action: 'navigate', url: 'https://a.test/ok'});
});

test('verdicts wait: progress credits the nudge, no progress counts against it', () => {
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store, random: () => 0.5});
  const n = pol.choose({stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'});
  pol.observe({progress: false, neutral: null});
  pol.observe({progress: true, neutral: null});
  assert.deepEqual(store.stats(n.ctx)[n.id], {s: 1, f: 0});
  assert.deepEqual(store.stats('no_change|*|*')[n.id], {s: 1, f: 0}, 'rolled up to the stuck type');

  const n2 = pol.choose({stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'});
  pol.observe({progress: false, neutral: null});
  pol.observe({progress: false, neutral: null});
  assert.deepEqual(store.stats(n2.ctx)[n2.id], {s: 0, f: 1});
});

test('a human fix counts only if the run then solves the objective', () => {
  const ctx = {stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'};
  // Solved: the nudge learns nothing, the human's fix counts double.
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store, random: () => 0.5});
  const n = pol.choose(ctx);
  assert.equal(pol.human({kind: 'click', dismissLike: true}), 'dismiss_overlay');
  pol.observe({progress: true, neutral: null});  // too late: already dropped
  assert.equal(store.stats(n.ctx).dismiss_overlay, undefined, 'held until the end');
  pol.finish('solved');
  const row = store.stats(n.ctx);
  if (n.id !== 'dismiss_overlay') assert.equal(row[n.id], undefined);
  assert.equal(row.dismiss_overlay.s, 2);

  // Blocked: the human's attempt didn't lead anywhere, so nothing is learned.
  const store2 = p.createNudgeStore({storage: null});
  const pol2 = p.createNudgePolicy({store: store2, random: () => 0.5});
  pol2.choose(ctx);
  pol2.human({kind: 'wheel'});
  pol2.finish('blocked');
  assert.deepEqual(store2.snapshot().stats, {});
});

test('a human fix that gets the agent moving but not solved earns partial credit', () => {
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store, random: () => 0.5});
  const n = pol.choose({stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'});
  pol.human({kind: 'key', key: 'Escape'});
  pol.observe({neutral: 'human', progress: false});  // the human's own turn
  pol.observe({neutral: null, progress: true});      // the agent moves again
  pol.finish('blocked');
  assert.equal(store.stats(n.ctx).escape.s, 0.5);
  assert.equal(store.snapshot().log.at(-1).verdict, 'unstuck');

  // Progress that comes too late (after the 2-turn watch) earns nothing.
  const store2 = p.createNudgeStore({storage: null});
  const pol2 = p.createNudgePolicy({store: store2, random: () => 0.5});
  pol2.choose({stuckType: 'repeat'});
  pol2.human({kind: 'wheel'});
  pol2.observe({neutral: null, progress: false});
  pol2.observe({neutral: null, progress: false});
  pol2.observe({neutral: null, progress: true});
  pol2.finish('blocked');
  assert.equal(store2.snapshot().log.filter((e) => e.source === 'human').length, 0);

  // A cancel teaches nothing even if the agent had moved.
  const store3 = p.createNudgeStore({storage: null});
  const pol3 = p.createNudgePolicy({store: store3, random: () => 0.5});
  pol3.choose({stuckType: 'repeat'});
  pol3.human({kind: 'wheel'});
  pol3.observe({neutral: null, progress: true});
  pol3.finish('canceled');
  assert.equal(store3.snapshot().log.length, 0);
});

test('a solving human action with no matching nudge is still logged by kind', () => {
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store, random: () => 0.5});
  pol.choose({stuckType: 'repeat'});
  pol.human({kind: 'drag'});
  pol.human({kind: 'drag'});
  pol.finish('solved');
  const unmapped = store.snapshot().log.filter((e) => e.source === 'human' && !e.nudge);
  assert.equal(unmapped.length, 1, 'one entry per kind of fix per run');
  assert.equal(unmapped[0].kind, 'drag');
});

test('a human acting when nothing was stuck teaches nothing', () => {
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store});
  pol.human({kind: 'scroll'});
  assert.deepEqual(store.snapshot().stats, {});
});

test('human actions map to nudges by kind only', () => {
  assert.equal(p.classifyHumanAction({kind: 'key', key: 'Escape'}), 'escape');
  assert.equal(p.classifyHumanAction({kind: 'wheel'}), 'scroll_into_view');
  assert.equal(p.classifyHumanAction({kind: 'click'}), 'other_locator');
  assert.equal(p.classifyHumanAction({kind: 'edit_locator'}), 'other_locator');
  assert.equal(p.classifyHumanAction({kind: 'type'}), 'check_prerequisites');
  assert.equal(p.classifyHumanAction({kind: 'login'}), 'human_only');
  assert.equal(p.classifyHumanAction({kind: 'cancel'}), null);
});

test('learning shifts the choice', () => {
  const store = p.createNudgeStore({storage: null});
  const ctx = {stuckType: 'no_change', healCategory: 'not_interactable', actionKind: 'click'};
  const key = p.contextKey(ctx);
  for (let i = 0; i < 30; i += 1) store.record(key, 'scroll_into_view', true);
  for (let i = 0; i < 30; i += 1) store.record(key, 'dismiss_overlay', false);
  const counts = {};
  for (let i = 0; i < 200; i += 1) {
    const id = p.createNudgePolicy({store}).choose(ctx).id;
    counts[id] = (counts[id] || 0) + 1;
  }
  assert.ok(counts.scroll_into_view > 150, JSON.stringify(counts));
});

test('run end: solved credits, canceled teaches nothing', () => {
  const store = p.createNudgeStore({storage: null});
  const pol = p.createNudgePolicy({store, random: () => 0.5});
  const n = pol.choose({stuckType: 'repeat'});
  pol.finish('canceled');
  assert.equal(store.stats(n.ctx)[n.id], undefined);
  const pol2 = p.createNudgePolicy({store, random: () => 0.5});
  const n2 = pol2.choose({stuckType: 'repeat'});
  pol2.finish('solved');
  assert.equal(store.stats(n2.ctx)[n2.id].s, 1);
});

test('the store saves to and loads from storage', () => {
  const mem = new Map();
  const storage = {getItem: (k) => mem.get(k) ?? null, setItem: (k, v) => mem.set(k, v)};
  p.createNudgeStore({storage}).record('a|*|*', 'rethink', true);
  assert.equal(p.createNudgeStore({storage}).stats('a|*|*').rethink.s, 1);
});

test('sampleBeta stays in range and tracks the mean', () => {
  let sum = 0;
  for (let i = 0; i < 2000; i += 1) {
    const x = p.sampleBeta(8, 2);
    assert.ok(x > 0 && x < 1);
    sum += x;
  }
  assert.ok(Math.abs(sum / 2000 - 0.8) < 0.03);
});
