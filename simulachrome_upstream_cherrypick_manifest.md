# Simulachrome upstream cherry-pick manifest (APC + Glic Actor)

Branch: `simulachrome-upstream-cherrypicks` (from `836f788f2d7db`)

Script: `tools/simulachrome/cherrypick_upstream_actor_apc.sh`

## Why actor felt inconsistent in Simulachrome

Dashboard script actions (`click`, `type`, `listen`, etc.) use **native/CDP failover** only.
There is **no `ActionExecutionPath::kActor`** in the dashboard engine.

Actor is used by the **Glic test client** (`ollama_client.ts`) via:

- `browser.createTask()` → requires `--enable-features=GlicActor` (and policy/sign-in)
- `browser.performActions(protobuf)` → needs stable `task_id`, `tab_id`, and APC `document_id`/node IDs
- `/task/build_action` server bridge to encode timeline actions into actor protobuf

Common failure modes on M144 without the picks below:

1. **Stale APC node IDs** after navigation/DOM change → click/type targets wrong element or miss
2. **Form fill without pre-click** → actor writes into unfocused/hidden fields (`AttemptFormFillingTool`)
3. **Missing on-demand APC refresh** → context snapshot taken before page finished loading
4. **Tab/task binding drift** in task loops (background tab, headless investigate tab)
5. **Policy gates** (`can_act_on_web`, enterprise prefs, account eligibility) silently block task creation
6. **Page stability timeouts** on dynamic SPAs (partially mitigated by `b76c73365396`, already in tree)

Recommended runtime flags for actor testing:

```bash
--enable-features=GlicActor,GlicActorAutofillPreClick
--glic-automation --glic-dev
# optional: --glic-always-open-fre if FRE blocks panel
```

Also enable **Act on web** in Glic settings and confirm `can_act_on_web` is true (see chrome://glic or actor journal).

## Cherry-pick waves (ordered)

### Wave 1 — APC (page map / selector_sidecar quality)

| Commit | Subject | Value for Simulachrome |
|--------|---------|------------------------|
| `6b7247341b28` | Align outer bounding box mapping with visible rect | Better locator geometry in `unified_page_context` / scrape-table |
| `d0035d661509` | Promote OuterBoxMapToAncestorSpace to stable | More accurate iframe/shadow coordinates |
| `7c306242a7c1` | On-demand page content extraction | `RefreshExtractedPageContent…` for fresh APC before actor actions |

Touches: `chrome/browser/page_content_annotations/*`, `third_party/blink/.../content_extraction/*`

### Wave 2 — Actor autofill / form interaction (highest impact for actor viability)

| Commit | Subject | Value for Simulachrome |
|--------|---------|------------------------|
| `a30dbf28342f` | Do not skip user-edited fields during Glic-triggered filling | Login flows with prefilled username |
| `1883243951aeb` | Add Autofill Dialog Events to Glic API | Reliable autofill suggestion dialog handling |
| `c32b2366db54` | **Enqueue click before attempt form filling** | Fixes stale-form fill failures (`GlicActorAutofillPreClick`) |

Touches: `chrome/browser/actor/tools/attempt_form_filling_tool*`, `components/autofill/*`, `chrome/browser/glic/host/*`, `chrome/browser/resources/glic/*`

### Wave 3 — Context guards + diagnostics

| Commit | Subject | Value for Simulachrome |
|--------|---------|------------------------|
| `0da453474857` | Restrict Actor tab context sharing to valid schemes | Prevents bad context on `chrome://` / empty tabs |
| `d6fe68236474` | Actuation capability telemetry | Explains *why* `CreateTask` / actuation was blocked |

Already in M144 baseline:

| Commit | Subject |
|--------|---------|
| `b76c73365396` | Actor page stability minimum wait |

## Apply

```bash
cd /path/to/chromium/src
git checkout simulachrome-upstream-cherrypicks
./tools/simulachrome/cherrypick_upstream_actor_apc.sh status
./tools/simulachrome/cherrypick_upstream_actor_apc.sh wave1   # APC first (expect Blink conflicts)
# build + test page-map + glic context
./tools/simulachrome/cherrypick_upstream_actor_apc.sh wave2   # actor autofill (pre-click may conflict)
# test createTask + performActions on forms
./tools/simulachrome/cherrypick_upstream_actor_apc.sh wave3   # optional
```

### Already landed on `simulachrome-upstream-cherrypicks`

| Commit | Subject | Notes |
|--------|---------|-------|
| `c32b2366db54` | Enqueue click before attempt form filling | Manually resolved; commit `a85d567fedaa1` |

On conflict: resolve, `git cherry-pick --continue`. To abort wave: `git cherry-pick --abort`.

## Post-cherry-pick Simulachrome integration tasks

These are **not** included in upstream picks and may still be needed locally:

1. **Wire on-demand APC refresh** into `UnifiedPageMapFetcher` before actor action turns
2. **Enable `GlicActorAutofillPreClick`** in default dev launch scripts (`start_glic_dev.sh`)
3. **Actor path in dashboard** (optional): add `ActionExecutionPath::kActor` delegating to `performActions` — currently dashboard and actor are separate pipelines
4. **Task tab pinning**: ensure `ollama_client.ts` always `bindTaskTab` before `performActions` after navigation

## Out of scope (watch main, do not cherry-pick yet)

- `//components/browser_actuator` (Aug 2026) — remote automation transport, flag-gated
- Full M145–M154 rebase — security + long-term maintainability
