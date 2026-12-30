// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

/**
 * Picks a nudge when the agent loop is stuck, and learns which nudges work.
 *
 * A nudge is a hint added to the agent's next prompt, and sometimes a forced
 * action run in place of the next model call. Every forced action is an
 * ordinary agent action (scroll, wait, Escape, navigate) that runs through the
 * normal executor. Nothing is injected into the page.
 *
 * Choosing: each kind of stuck (see stuck_detector.js) and each heal category
 * (see heal_playbooks.js) starts from a hand-written order of nudges. Results
 * are recorded per context, and nudges are sampled by their success odds
 * (Thompson sampling), so the order changes as evidence comes in.
 *
 * Judging waits: a nudge counts as working if the page makes progress within
 * the next couple of turns, and as failing if it doesn't. If a human acts in
 * between, or the run is canceled, nothing is learned.
 *
 * When a human steps in while the agent is stuck, what they did is a strong
 * hint about which nudge would have worked, but only if it worked. The action
 * is held until the run ends, then credited to the nudge classifyHumanAction
 * maps it to: in full if the run solved the objective, partly if the agent at
 * least made progress again within a couple of turns, and not at all if
 * nothing moved. Actions with no matching nudge are still logged by kind, so
 * new nudges can be found later.
 * Only the kind of action is used; typed text and page content are never
 * stored.
 */

export const NUDGES = Object.freeze({
  rethink: {
    hint: 'Your last few actions did not move things forward. Stop repeating ' +
        'them. Re-read the latest result and choose a different approach.',
  },
  refresh_context: {
    hint: 'The target ids you are using may be stale. Investigate the page ' +
        'again and use fresh ids before acting.',
  },
  dismiss_overlay: {
    hint: 'Something may be covering the target: a cookie or consent banner, ' +
        'a modal, or a sticky header. Find its close, accept or dismiss ' +
        'control and use that first.',
  },
  escape: {
    hint: 'Pressed Escape to close any open dialog or menu. Check the page ' +
        'again before continuing.',
    force: {action: 'key_press', key: 'Escape'},
  },
  scroll_into_view: {
    hint: 'Scrolled down. The target may have been off screen. Look again.',
    force: {action: 'scroll', direction: 'down', distance: 600},
  },
  wait_settle: {
    hint: 'Waited for the page to settle. It may still have been loading.',
    force: {action: 'wait', timeout: 1},
  },
  other_locator: {
    hint: 'Stop using this target. Find the element another way: by its ' +
        'visible text, a nearby label, or its position.',
  },
  check_prerequisites: {
    hint: 'An earlier step may be missing: an empty required field, an ' +
        'unchecked box, or a choice that must be made first. Check for that.',
  },
  return_to_last_good: {
    hint: 'Went back to the last page where things worked. Start again from there.',
    // force is filled in with the URL at choice time.
  },
  give_up: {
    hint: '',
    force: {
      action: 'complete',
      status: 'blocked',
      summary: 'Stopped: the agent stayed stuck after several different nudges.',
    },
  },
});

/** Hand-written starting order for each kind of stuck. */
const BASE_ORDER = Object.freeze({
  no_change: ['dismiss_overlay', 'scroll_into_view', 'refresh_context',
              'other_locator', 'escape', 'wait_settle', 'rethink'],
  repeat: ['other_locator', 'refresh_context', 'scroll_into_view',
           'dismiss_overlay', 'rethink'],
  cycle: ['rethink', 'return_to_last_good', 'check_prerequisites',
          'other_locator'],
  same_error: ['refresh_context', 'other_locator', 'wait_settle',
               'check_prerequisites', 'rethink'],
  failed: ['refresh_context', 'wait_settle', 'other_locator', 'rethink'],
});

/** Heal categories that change which nudge should come first. */
const CATEGORY_FIRST = Object.freeze({
  not_interactable: ['dismiss_overlay', 'escape', 'scroll_into_view'],
  locator_not_found: ['refresh_context', 'other_locator', 'scroll_into_view'],
  wait_timeout: ['wait_settle', 'refresh_context'],
  navigation_timeout: ['wait_settle', 'return_to_last_good'],
  context_mismatch: ['return_to_last_good', 'check_prerequisites'],
  invalid_input: ['check_prerequisites', 'other_locator'],
});

/** Categories where nudging cannot help and a human is needed. */
const HUMAN_ONLY = new Set(['auth_wall', 'blocked_or_challenge']);

/** Nudges that failed this many times in one run end it. */
export const MAX_NUDGES_PER_RUN = 3;

const STORAGE_KEY = 'dashboard.nudge_stats';
const MAX_LOG = 300;
/** Turns after a nudge in which progress counts in its favor. */
const HORIZON = 2;
/** A human's fix counts as this many successes when the run ends solved... */
const HUMAN_WEIGHT = 2;
/**
 * ...and this many when it only got the agent moving again. Kept small:
 * "progress" only means the page changed, which an unhelpful detour also does,
 * so only solved runs can really change the order.
 */
const HUMAN_PARTIAL_WEIGHT = 0.5;

/** The starting order for this kind of stuck in this heal category. */
export function nudgeOrder(stuckType, healCategory) {
  const base = BASE_ORDER[stuckType] || BASE_ORDER.failed;
  const first = (CATEGORY_FIRST[healCategory] || []);
  return [...new Set([...first, ...base])];
}

export function contextKey({stuckType, healCategory, actionKind}) {
  return `${stuckType || 'unknown'}|${healCategory || '*'}|${actionKind || '*'}`;
}

/**
 * Prior belief from the hand-written order: the first choice starts at
 * Beta(3, 2), the next at Beta(2, 2), the rest at Beta(1, 2).
 */
function prior(rank) {
  if (rank === 0) return {a: 3, b: 2};
  if (rank === 1) return {a: 2, b: 2};
  return {a: 1, b: 2};
}

// Beta sampling via two Gamma draws (Marsaglia-Tsang). random() is injectable
// so tests are repeatable.
function gamma(shape, random) {
  if (shape < 1) {
    return gamma(shape + 1, random) * Math.pow(random() || 1e-12, 1 / shape);
  }
  const d = shape - 1 / 3;
  const c = 1 / Math.sqrt(9 * d);
  for (;;) {
    let x;
    let v;
    do {
      // Box-Muller normal.
      const u1 = random() || 1e-12;
      const u2 = random();
      x = Math.sqrt(-2 * Math.log(u1)) * Math.cos(2 * Math.PI * u2);
      v = 1 + c * x;
    } while (v <= 0);
    v = v * v * v;
    const u = random() || 1e-12;
    if (Math.log(u) < 0.5 * x * x + d - d * v + d * Math.log(v)) return d * v;
  }
}

export function sampleBeta(a, b, random = Math.random) {
  const x = gamma(a, random);
  const y = gamma(b, random);
  return x / (x + y);
}

/**
 * What a human's action suggests the agent should have done. Takes only the
 * kind of input (and, for clicks, whether the control looked like a close or
 * accept button); returns a nudge id, 'human_only', or null.
 *
 * @param {{kind: string, key?: string, dismissLike?: boolean,
 *     navigated?: boolean}} evt
 */
export function classifyHumanAction(evt) {
  const kind = String(evt && evt.kind || '').toLowerCase();
  switch (kind) {
    case 'key':
    case 'key_press':
      return /^esc(ape)?$/i.test(String(evt.key || '')) ? 'escape' : null;
    case 'scroll':
    case 'wheel':
      return 'scroll_into_view';
    case 'click':
      if (evt.dismissLike) return 'dismiss_overlay';
      return evt.navigated ? 'return_to_last_good' : 'other_locator';
    case 'navigate':
      return 'return_to_last_good';
    case 'type':
    case 'select':
      return 'check_prerequisites';
    case 'edit_step':
    case 'edit_locator':
      return 'other_locator';
    case 'login':
    case 'captcha':
      return 'human_only';
    default:
      return null;  // cancel, pause, unknown: nothing to learn about nudges
  }
}

/**
 * The learned numbers: {stats: {context: {nudge: {s, f}}}, log: [...]}.
 * storage is any localStorage-like object; null keeps everything in memory.
 */
export function createNudgeStore(options = {}) {
  const storage = options.storage !== undefined ? options.storage :
      (typeof localStorage !== 'undefined' ? localStorage : null);
  let data = {stats: {}, log: [], human_only: {}};
  try {
    const raw = storage && storage.getItem(STORAGE_KEY);
    if (raw) {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === 'object') {
        data = {
          stats: parsed.stats || {},
          log: Array.isArray(parsed.log) ? parsed.log : [],
          human_only: parsed.human_only || {},
        };
      }
    }
  } catch (_) {}

  const save = () => {
    try {
      if (storage) storage.setItem(STORAGE_KEY, JSON.stringify(data));
    } catch (_) {}
  };

  return {
    stats(ctx) {
      return data.stats[ctx] || {};
    },
    /** A human action that preceded a solved run but maps to no nudge yet. */
    recordUnmapped(ctx, kind, verdict = 'worked') {
      data.log.push({t: Date.now(), ctx, nudge: null, kind: String(kind || ''),
        verdict, source: 'human'});
      if (data.log.length > MAX_LOG) data.log = data.log.slice(-MAX_LOG);
      save();
    },
    record(ctx, nudge, success, weight = 1, meta = {}) {
      const row = data.stats[ctx] || (data.stats[ctx] = {});
      const cell = row[nudge] || (row[nudge] = {s: 0, f: 0});
      if (success) cell.s += weight;
      else cell.f += weight;
      data.log.push({
        t: Date.now(),
        ctx,
        nudge,
        verdict: meta.verdict || (success ? 'worked' : 'failed'),
        source: meta.source || 'nudge',
        origin: meta.origin || '',
      });
      if (data.log.length > MAX_LOG) data.log = data.log.slice(-MAX_LOG);
      save();
    },
    recordHumanOnly(ctx) {
      data.human_only[ctx] = (data.human_only[ctx] || 0) + 1;
      save();
    },
    snapshot() {
      return JSON.parse(JSON.stringify(data));
    },
  };
}

/**
 * One policy per agent run. Holds the nudges tried in this run and the
 * verdicts still waiting.
 */
export function createNudgePolicy({store, random = Math.random, origin = ''} = {}) {
  const st = store || createNudgeStore({storage: null});
  const tried = new Set();
  let pending = null;  // {ctx, nudge, turnsLeft}
  // Human actions taken while stuck, judged when the run ends.
  let demos = [];  // [{ctx, kind, nudge, watch, moved}]
  let nudgesThisRun = 0;

  // Record a verdict in its own context, and in the stuck type as a whole so
  // sparse contexts learn faster.
  const settle = (success) => {
    if (!pending) return;
    const {ctx, typeCtx, nudge} = pending;
    pending = null;
    st.record(ctx, nudge, success, 1, {origin});
    if (typeCtx && typeCtx !== ctx) {
      st.record(typeCtx, nudge, success, 1, {origin, source: 'rollup'});
    }
  };

  return {
    /**
     * Choose a nudge for this stuck assessment, or null if a human is needed
     * (the caller should stop and hand off).
     */
    choose({stuckType, healCategory, actionKind, lastGoodUrl, currentUrl}) {
      const ctx = contextKey({stuckType, healCategory, actionKind});
      if (HUMAN_ONLY.has(healCategory)) {
        return {id: 'human_only', ctx, hint: '', force: null};
      }
      if (nudgesThisRun >= MAX_NUDGES_PER_RUN) {
        const g = NUDGES.give_up;
        return {id: 'give_up', ctx, hint: g.hint, force: {...g.force}};
      }
      const order = nudgeOrder(stuckType, healCategory).filter((id) => {
        if (tried.has(id)) return false;
        if (id === 'return_to_last_good') {
          return !!lastGoodUrl && lastGoodUrl !== currentUrl;
        }
        return true;
      });
      if (!order.length) {
        const g = NUDGES.give_up;
        return {id: 'give_up', ctx, hint: g.hint, force: {...g.force}};
      }
      // Learned odds in this exact context; fall back to the stuck type alone
      // when this context has little data.
      let learned = st.stats(ctx);
      const total = Object.values(learned).reduce((n, c) => n + c.s + c.f, 0);
      if (total < 3) {
        learned = st.stats(contextKey({stuckType}));
      }
      let best = null;
      let bestDraw = -1;
      order.forEach((id, rank) => {
        const p = prior(rank);
        const c = learned[id] || {s: 0, f: 0};
        const draw = sampleBeta(p.a + c.s, p.b + c.f, random);
        if (draw > bestDraw) {
          bestDraw = draw;
          best = id;
        }
      });
      const spec = NUDGES[best];
      let force = spec.force ? {...spec.force} : null;
      if (best === 'return_to_last_good') {
        force = {action: 'navigate', url: lastGoodUrl};
      }
      tried.add(best);
      nudgesThisRun += 1;
      // A newer nudge replaces one still waiting: the old one didn't help.
      if (pending) settle(false);
      pending = {ctx, nudge: best, turnsLeft: HORIZON, typeCtx: contextKey({stuckType})};
      return {id: best, ctx, hint: spec.hint, force};
    },

    /** Feed every stuck-detector assessment here to settle waiting verdicts. */
    observe(assessment) {
      if (!assessment) return;
      // Did the agent get moving again after a human stepped in?
      for (const d of demos) {
        if (d.watch <= 0 || assessment.neutral) continue;
        if (assessment.progress) d.moved = true;
        d.watch = d.moved ? 0 : d.watch - 1;
      }
      if (!pending) return;
      if (assessment.neutral === 'human') {
        pending = null;  // a human acted: learn nothing from this nudge
        return;
      }
      if (assessment.neutral) return;  // busy page: wait, don't count the turn
      if (assessment.progress) {
        settle(true);
        return;
      }
      pending.turnsLeft -= 1;
      if (pending.turnsLeft <= 0) settle(false);
    },

    /**
     * A human acted. Any waiting verdict is dropped: the nudge can't be judged
     * any more. If the agent was stuck (a nudge is waiting, or the caller
     * passes the stuck context), the action is held as a possible
     * demonstration until the run ends.
     */
    human(evt, stuckCtx) {
      const ctx = stuckCtx || (pending && pending.ctx) || '';
      pending = null;
      const nudge = classifyHumanAction(evt);
      if (ctx) {
        demos.push({ctx, kind: String(evt && evt.kind || ''), nudge,
          watch: HORIZON, moved: false});
      }
      return nudge;
    },

    /**
     * The run ended. A waiting nudge is judged by the outcome. Human actions
     * taken while stuck count only if the run solved the objective; otherwise
     * they taught nothing (the human may have tried and failed too).
     */
    finish(status) {
      const s = String(status || '').toLowerCase();
      const solved = s === 'solved';
      if (pending) {
        if (solved || s === 'handoff') settle(true);
        else if (s === 'canceled' || s === 'cancelled') pending = null;
        else settle(false);
      }
      const canceled = s === 'canceled' || s === 'cancelled';
      const seen = new Set();
      for (const d of demos) {
        // Full credit if solved; partial if the agent moved again; else none.
        if (canceled || (!solved && !d.moved)) continue;
        const key = `${d.ctx}|${d.nudge || d.kind}`;
        if (seen.has(key)) continue;  // one credit per kind of fix per run
        seen.add(key);
        const verdict = solved ? 'worked' : 'unstuck';
        if (d.nudge === 'human_only') {
          if (solved) st.recordHumanOnly(d.ctx);
        } else if (d.nudge) {
          st.record(d.ctx, d.nudge, true, solved ? HUMAN_WEIGHT : HUMAN_PARTIAL_WEIGHT,
              {origin, source: 'human', verdict});
        } else {
          st.recordUnmapped(d.ctx, d.kind, verdict);
        }
      }
      demos = [];
    },

    /** Human actions held for the end of the run (for tests and debugging). */
    heldDemos: () => demos.map((d) => ({...d})),

    tried: () => [...tried],
  };
}
