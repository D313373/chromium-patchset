// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

/**
 * Notices when the agent loop is stuck, from its own action history.
 *
 * Every turn the loop reports the command it ran and the slimmed result.
 * Several cheap signals add "stuck pressure"; real progress clears it:
 *
 *   no_change   an action that should change the page left it UNCHANGED
 *   repeat      the same target as one of the last few actions
 *   cycle       a short repeating pattern (A B A B, A B C A B C)
 *   same_error  the same error text as the turn before
 *   failed      the action reported failure
 *
 * No single signal decides. Weak signals that agree add up, so one odd turn
 * does not trigger a nudge but a run of them does.
 *
 * Some turns must teach nothing (they are "neutral"): a human acted since the
 * last turn, or the page said it was still busy. Neutral turns neither add
 * pressure nor count as progress. All functions are pure and never touch the
 * DOM.
 */

export const STUCK_TYPES = Object.freeze({
  NO_CHANGE: 'no_change',
  REPEAT: 'repeat',
  CYCLE: 'cycle',
  SAME_ERROR: 'same_error',
  FAILED: 'failed',
});

const WEIGHTS = Object.freeze({
  no_change: 0.35,
  repeat: 0.3,
  cycle: 0.5,
  same_error: 0.35,
  failed: 0.15,
});

/** Pressure at which the loop counts as stuck. */
export const STUCK_THRESHOLD = 1.2;

/** Clicks closer than this many pixels count as the same target. */
const NEAR_PX = 12;

/** Actions that are expected to change what the page shows. */
const CHANGING_KINDS = new Set([
  'click', 'type', 'key_press', 'scroll', 'navigate', 'select', 'hover',
  'drag', 'submit', 'check',
]);

/** Commands that inspect or edit scripts. They never change the page. */
const READ_ONLY_COMMANDS = new Set([
  'dashboard_get_script_json', 'dashboard_get_script_step',
  'dashboard_list_scripts', 'dashboard_list_collections', 'read_memento',
  'store_memento', 'request_screenshot', 'request_more_context',
  'request_more_controls', 'request_primary_options', 'inspect_element',
]);

const BUSY_RE =
    /still loading|navigation (?:is )?in progress|page (?:is )?not ready|busy, retry|net::ERR_IO_PENDING/i;

function str(v) {
  return v === undefined || v === null ? '' : String(v);
}

function payloadOf(command) {
  return (command && command.payload && typeof command.payload === 'object') ?
      command.payload : {};
}

function paramsOf(command) {
  const p = payloadOf(command);
  return (p.params && typeof p.params === 'object') ? p.params : p;
}

/**
 * The kind of action a command performs. call_action wraps a script action
 * ({action, params}); other commands are their own kind.
 */
export function commandKind(command) {
  const name = str(command && command.command);
  if (name === 'call_action') {
    return str(payloadOf(command).action).toLowerCase() || 'call_action';
  }
  return name;
}

function pointOf(params) {
  const p = params.coordinates || params.coordinate;
  if (!p || typeof p !== 'object') return null;
  const x = Number(p.x);
  const y = Number(p.y);
  return Number.isFinite(x) && Number.isFinite(y) ? {x, y} : null;
}

/**
 * What the command acts on: the target id, the locators, the URL, the key...
 * Coordinates are kept apart so near misses can still match.
 */
export function describeAction(command) {
  const kind = commandKind(command);
  const params = paramsOf(command);
  const payload = payloadOf(command);
  const target = params.target_id ?? params.targetId ??
      (params.locators ? JSON.stringify(params.locators).slice(0, 200) : '');
  const parts = [
    kind,
    str(target),
    str(params.url || payload.url),
    str(params.key),
    str(params.direction),
    str(payload.script_id ?? payload.scriptId),
    str(payload.step_index ?? payload.stepIndex),
    // Typing a different value is a different attempt, but the text itself
    // may be private, so only its length goes into the key.
    params.text !== undefined ? `t${str(params.text).length}` : '',
  ];
  return {kind, key: parts.join('|'), point: pointOf(params)};
}

/**
 * Fingerprint for exact repeats. Unlike the old one, it looks inside
 * call_action, so a click and a scroll are different actions.
 */
export function actionFingerprint(command) {
  const {key, point} = describeAction(command);
  return point ? `${key}|${Math.round(point.x)},${Math.round(point.y)}` : key;
}

/** Same kind and the same target, or clicks within NEAR_PX of each other. */
export function sameTarget(a, b) {
  if (!a || !b || a.key !== b.key) return false;
  if (!a.point && !b.point) return true;
  if (!a.point || !b.point) return false;
  return Math.abs(a.point.x - b.point.x) <= NEAR_PX &&
      Math.abs(a.point.y - b.point.y) <= NEAR_PX;
}

/** Error text with numbers and ids removed, so "timeout 1503ms" repeats. */
export function normalizeError(text) {
  return str(text).toLowerCase().replace(/[0-9a-f]{8,}/g, '#')
      .replace(/\d+/g, '#').replace(/\s+/g, ' ').trim().slice(0, 160);
}

/**
 * Did the page change? true, false, or null when the result can't tell.
 * Uses the context_status that applyInvestigateContextDiff already computes.
 */
export function pageChanged(result, lastUrl) {
  const status = str(result && result.context_status).toUpperCase();
  if (status === 'UNCHANGED') return false;
  if (status === 'DELTA') return true;
  const url = str(result && result.url);
  if (status === 'FULL') return lastUrl ? url !== lastUrl : true;
  if (url && lastUrl) return url !== lastUrl ? true : null;
  return null;
}

/** A short cycle in the last few action keys: A B A B or A B C A B C. */
export function hasCycle(keys) {
  for (const len of [2, 3]) {
    if (keys.length < len * 2) continue;
    const tail = keys.slice(-len * 2);
    const first = tail.slice(0, len);
    if (new Set(first).size < len) continue;  // A A A A is a repeat, not a cycle
    if (first.every((k, i) => k === tail[i + len])) return true;
  }
  return false;
}

/**
 * @param {{window?: number, threshold?: number}} options
 */
export function createStuckDetector(options = {}) {
  const windowSize = options.window || 6;
  const threshold = options.threshold || STUCK_THRESHOLD;
  let history = [];      // [{key, point, kind}]
  let pressure = 0;
  let contributions = {};  // signal -> summed weight since last progress
  let lastError = '';
  let lastUrl = '';
  let lastGoodUrl = '';

  const clear = () => {
    pressure = 0;
    contributions = {};
  };

  /**
   * @param {{command: Object, result: Object, human?: Array}} turn
   * @return {{stuck: boolean, type: string|null, pressure: number,
   *     signals: string[], neutral: string|null, progress: boolean,
   *     changed: boolean|null, kind: string, lastGoodUrl: string}}
   */
  const observe = ({command, result, human}) => {
    const action = describeAction(command);
    const name = str(command && command.command);
    const ok = !result || result.ok !== false;
    const error = ok ? '' : normalizeError(result && (result.error || result.message));
    const changed = READ_ONLY_COMMANDS.has(name) ? null : pageChanged(result, lastUrl);
    const url = str(result && result.url);
    const signals = [];
    let neutral = null;

    if (Array.isArray(human) && human.length) {
      neutral = 'human';
    } else if (!ok && BUSY_RE.test(str(result && (result.error || result.message)))) {
      neutral = 'page_busy';
    }

    // Progress: the page moved on, or a script step got further.
    const stepAdvanced = !!(result && (result.success === true ||
        (result.status && /^(?:passed|completed|success)$/i.test(str(result.status)))));
    const progress = !neutral && ok && (changed === true || stepAdvanced);

    if (!neutral && !progress) {
      if (ok && changed === false && CHANGING_KINDS.has(action.kind)) {
        signals.push(STUCK_TYPES.NO_CHANGE);
      }
      if (history.slice(-3).some((h) => sameTarget(h, action))) {
        signals.push(STUCK_TYPES.REPEAT);
      }
      if (hasCycle([...history.map((h) => h.key + (h.point ? '@' : '')),
                    action.key + (action.point ? '@' : '')].slice(-windowSize))) {
        signals.push(STUCK_TYPES.CYCLE);
      }
      if (!ok) {
        signals.push(error && error === lastError ?
            STUCK_TYPES.SAME_ERROR : STUCK_TYPES.FAILED);
      }
    }

    if (progress) {
      clear();
      if (url) lastGoodUrl = url;
    } else if (!neutral) {
      for (const s of signals) {
        pressure += WEIGHTS[s];
        contributions[s] = (contributions[s] || 0) + WEIGHTS[s];
      }
    }

    history = [...history, action].slice(-windowSize);
    lastError = error;
    if (url) lastUrl = url;
    if (!lastGoodUrl && url && ok) lastGoodUrl = url;

    const stuck = !neutral && pressure >= threshold;
    let type = null;
    for (const [s, w] of Object.entries(contributions)) {
      if (!type || w > contributions[type]) type = s;
    }
    return {
      stuck,
      type: stuck ? type : null,
      pressure: Math.round(pressure * 100) / 100,
      signals,
      neutral,
      progress,
      changed,
      kind: action.kind,
      lastGoodUrl,
      currentUrl: lastUrl,
    };
  };

  /** Call after a nudge: give the agent a clean slate to show progress. */
  const afterNudge = () => {
    clear();
    history = [];
  };

  return {observe, afterNudge, reset: () => {
    clear();
    history = [];
    lastError = '';
    lastUrl = '';
    lastGoodUrl = '';
  }};
}
