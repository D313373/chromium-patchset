// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_RUN_TAB_HOLD_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_RUN_TAB_HOLD_H_

#include <memory>
#include <vector>

namespace content {
class WebContents;
}

namespace dashboard {

// Keeps the tabs a script run touches live while it runs, whether or not
// they are the active tab: each held tab counts as visible to its renderer
// (it paints, takes input, reports visibilityState "visible") and gets page
// focus, without activating the tab or its window. Several runs can each
// hold their own tabs at once. All browser-side; nothing runs in the page.
//
// Uses the same mechanism as tab capture and DevTools focus emulation
// (WebContents::IncrementCapturerCount with stay_hidden=false).
class RunTabHold {
 public:
  RunTabHold();
  RunTabHold(const RunTabHold&) = delete;
  RunTabHold& operator=(const RunTabHold&) = delete;
  ~RunTabHold();

  // Whether a hold also gives the page focus. Script runs need it to type;
  // a listener only watches, so it leaves focus with whatever tab has it.
  enum class Focus { kGive, kLeave };

  // Idempotent per tab; with kGive, re-asserts page focus every call, since
  // a cross-process navigation gives the tab a new widget. Holding with
  // kGive upgrades an earlier kLeave hold on the same tab.
  void Hold(content::WebContents* web_contents, Focus focus = Focus::kGive);

  // Releases every hold. Tabs that do not really have focus lose the page
  // focus the hold gave them.
  void ReleaseAll();

  bool IsHeld(const content::WebContents* web_contents) const;

 private:
  class Entry;
  void Drop(Entry* entry);

  std::vector<std::unique_ptr<Entry>> entries_;
};

}  // namespace dashboard

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_RUN_TAB_HOLD_H_
