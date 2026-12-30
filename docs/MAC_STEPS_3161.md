# Mac steps: make main buildable (3161)

Main through 3160 does not build yet. Main's 3158/3159 code uses files
that were never pushed, and they exist only in your Mac tree. These steps
bring the Windows work into the Mac tree, then capture the whole Mac tree
as overlay 3161, so main has everything.

You need:

- `CHROMIUM_SRC`: the Mac Chromium checkout you build Simulachrome from
- `PATCHSET`: your clone of this repository

```sh
export CHROMIUM_SRC=/path/to/chromium/src
export PATCHSET=/path/to/chromium-patchset
```

## 1. Update the patchset repo

```sh
cd "$PATCHSET"
git checkout main
git pull
git fetch origin Windows-headless-ML
```

## 2. Save the Mac tree as it is now

This gives you a commit to roll back to if anything goes wrong.

```sh
cd "$CHROMIUM_SRC"
git switch -c mac-tip-pre-3161
git add -A
git commit -m "Mac tip before 3161"
```

## 3. Bring in the Windows work

Don't copy `overlays/3160` over the Mac tree. It would overwrite newer
Mac-only files. Apply the Windows session patch instead. It holds only
the edits made on Windows, so it lands on top of your Mac versions.

```sh
cd "$CHROMIUM_SRC"
git -C "$PATCHSET" show \
  origin/Windows-headless-ML:simulachrome_windows_headless_listener.patch \
  > /tmp/win-session.patch
git apply --check /tmp/win-session.patch   # lists files that won't apply cleanly
git apply --reject --whitespace=nowarn /tmp/win-session.patch
find . -name '*.rej' -not -path './out/*'
```

Expect rejects in some of these files, because the Mac has 3158/3159
changes Windows never had:

- `chrome/browser/ui/webui/dashboard/dashboard_ui_message_handler.cc`
- `chrome/browser/ui/webui/dashboard/dashboard_ui_message_handler.h`
- `chrome/browser/ui/webui/dashboard/BUILD.gn`
- `chrome/browser/resources/dashboard/dashboard_resources.grd`

Also apply one Windows fix that isn't in the session patch, the UTF-8
encoding in `chrome/browser/simulachrome/action_vocabulary/gen_action_vocabulary.py`.
If your copy matches `overlays/3157`, copy it from `overlays/3160`.
Otherwise add `encoding='utf-8'` to its four `open()` calls by hand.

## 4. Resolve the rejects

For each `.rej` file, apply its hunks by hand. `overlays/3160/` holds
the same four files already merged with main, so use it to see what the
result should look like. Keep Mac-only code: the scrape store, profile
import, `ListenerManager::DetachDashboard`, auth state signals, bot
challenge, and the `ated_*` files.

You can hand this step to Claude Code on the Mac:

> Resolve the .rej files in this Chromium tree. Use
> $PATCHSET/overlays/3160 as the reference merge, and keep any Mac-only
> code that file lacks.

Then delete the leftovers:

```sh
find . \( -name '*.rej' -o -name '*.orig' \) -not -path './out/*' -delete
```

## 5. Build and check it works

```sh
autoninja -C out/<your build dir> chrome
```

The Windows work was not compiled on the Mac. Its pipe code is behind
`IS_WIN`, and the build-tree agent-page fallback is off on the Mac
(`!is_mac`), so it should build. If it doesn't, check those guards first.

Quick checks after launching:

- The Gemini panel opens on your agent UI, with no "Something went
  wrong" popup.
- A headless listener starts, and its screenshot comes back in about
  1 second.
- `merchantsky_listener_selftest` fires its trigger.

## 6. Capture the Mac tree as 3161

Preview first, then capture:

```sh
cd "$PATCHSET"
bash scripts/capture-overlay.sh --chromium-dir "$CHROMIUM_SRC" --overlay 3161 --dry-run
bash scripts/capture-overlay.sh --chromium-dir "$CHROMIUM_SRC" --overlay 3161
```

The script copies every file that differs from `BASE_COMMIT` and isn't
already identical in an earlier overlay. It writes the list to
`overlays/3161/FILES.txt`. Check that the list includes the files main
was missing:

```sh
grep -E 'auth_state_signals|bot_challenge_url|chrome_profile_importer|listener_watch_controller|runtime_builtins|scrape_data_store|startup_agent_launcher|ated_|script_collections|planned_action|listener_manager' overlays/3161/FILES.txt
```

Check that nothing secret got captured:

```sh
grep -rnE 'sk-ant-|AKIA[0-9A-Z]{16}|BEGIN (RSA|OPENSSH) PRIVATE' overlays/3161 || echo clean
```

Write `overlays/3161/APPLY.txt` (copy the shape of `overlays/3160/APPLY.txt`:
"After overlays through 3160", then the rsync lines for each top folder
in the overlay) and a short `CHECKPOINT_3161_SUMMARY.md`. Then commit and
push:

```sh
git add overlays/3161 CHECKPOINT_3161_SUMMARY.md
git commit -m "Add 3161 Mac working-tree sync onto 3160."
git push origin main
git push origin main:refs/heads/checkpoint/3161-mac-tree-sync
```

## 7. Back on Windows

Pull main, then copy overlays 3158 through 3161 over the Windows tree, in
order. 3161 already has the Windows work merged in, so this brings
Windows level with the Mac without losing anything. Rebuild.
