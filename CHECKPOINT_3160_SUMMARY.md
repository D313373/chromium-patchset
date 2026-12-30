# Checkpoint 3160 — Windows headless/listener work merged onto 3159

**Date:** 2026-12-30
**Base:** main through `3159-Windows-scriptsdir-fix-onto-3158`
**Apply:** `overlays/3160/` (see `APPLY.txt`)

## Summary

Brings the Windows tree's work since 3157 onto main. The Windows tree had
drifted: it was built on 3157 plus part of 3158, so four files were
three-way merged with main. Everything else is the Windows version.

### Headless
- Real user agent, debug port opt-in, screen size matching headful,
  throttling parity
- Shared data dir (`SIMULACHROME_DATA_DIR`) and OSCrypt key sharing
- Windows named-pipe framing between headful and the headless child

### Listeners
- Settle-aware polling: reload listeners stop reading once the page
  settles; live listeners back off and wake on page changes
- Page maps report `visible`, so headless visibility conditions work
- Headless screenshots use a held surface copy (no DevTools, no viewport
  resize), with a 10 s timeout

### Concurrent runs
- Per-run tab holds keep background tabs visible and focused to the
  renderer
- Held tabs are exempt from viz's undrawn-frame throttle
- Progressive accessibility for held tabs

### Actions and auto-heal
- `href` heal: clicks find their target by the URL the next step ran on
- `selectOption` click param: picks dropdown options through
  accessibility, no popup
- Stuck detector and nudge policy, with tests

### Gemini panel
- Agent pages served from the build tree on Windows
- First-run page marked complete when the packaged agent UI is in use

## Known gaps
Main's 3158/3159 reference files that were never pushed (auth state
signals, bot-challenge URL, scrape store, profile importer, ated_*
resources, `ListenerManager::DetachDashboard`, and others). See
`overlays/3160/APPLY.txt` for the list. Capture them from the Mac tree.
