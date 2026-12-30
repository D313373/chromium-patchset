// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_ACTIONS_SELECT_OPTION_ACTION_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_ACTIONS_SELECT_OPTION_ACTION_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "chrome/browser/ui/webui/dashboard/actions/action_base.h"
#include "content/public/browser/global_routing_id.h"
#include "ui/accessibility/ax_tree_id.h"

namespace content {
class ScopedAccessibilityMode;
class WebContents;
}  // namespace content

namespace ui {
class AXTree;
}

namespace dashboard {

// One dropdown that holds an option matching the wanted text.
struct DropdownCandidate {
  int select_id = 0;
  int option_id = 0;
  std::string select_name;  // Normalized accessible name of the dropdown.
  std::string option_name;  // Normalized text of the matching option.
  bool exact = false;       // Option text equals (not just contains) the want.
};

// Pure helpers, exposed for tests.
std::string NormalizeDropdownText(const std::string& text);
std::vector<DropdownCandidate> FindDropdownCandidates(
    const ui::AXTree& tree,
    const std::string& want_option);
// Picks one candidate: exact option matches beat partial ones, then a
// dropdown whose name matches a hint (label text from the step's locators).
// Returns nullopt when nothing matches or the choice is ambiguous.
// True when the tree shows `chosen`'s option as the dropdown's value, also
// after the page rebuilt the dropdown with new node ids.
bool DropdownShowsOption(const ui::AXTree& tree,
                         const DropdownCandidate& chosen);

std::optional<DropdownCandidate> PickDropdownCandidate(
    const std::vector<DropdownCandidate>& candidates,
    const std::vector<std::string>& name_hints,
    std::string* why_not);

}  // namespace dashboard

// A click step with params.selectOption picks that option in a dropdown
// (<select>, or an ARIA listbox) through the accessibility tree, the way a
// screen reader does: Blink selects it and fires trusted input/change events.
// No popup opens, no page JS runs, and it works the same headed, headless,
// or in a background tab, on every platform. Accessibility is enabled for
// this tab only while the step runs.
//
// Params: selectOption (option text, case-insensitive; exact match preferred,
// otherwise contains), locators (ACCESSIBILITY_NAME / TEXT_CONTENT / NAME
// values name the dropdown when a page has several), waitTimeout (ms).
class SelectOptionAction : public dashboard::actions::Action {
 public:
  explicit SelectOptionAction(Profile* profile);
  ~SelectOptionAction() override;

  void Execute(content::WebContents* web_contents, Callback callback) override;
  bool SetParams(const base::Value::Dict& params) override;

 private:
  enum class Phase { kFind, kVerify };

  void Poll();
  void TryFind();
  void Act();
  void Verify();
  void Finish(bool success, const std::string& message);
  ui::AXTree* TreeFor(content::GlobalRenderFrameHostId frame_id,
                      ui::AXTreeID* tree_id_out) const;

  std::string want_option_;
  std::vector<std::string> name_hints_;
  int wait_timeout_ms_ = 15000;

  base::WeakPtr<content::WebContents> web_contents_;
  Callback callback_;
  std::unique_ptr<content::ScopedAccessibilityMode> accessibility_;
  Phase phase_ = Phase::kFind;
  base::TimeTicks deadline_;
  std::string last_miss_;

  content::GlobalRenderFrameHostId frame_id_;
  dashboard::DropdownCandidate chosen_;

  base::WeakPtrFactory<SelectOptionAction> weak_ptr_factory_{this};
};

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_ACTIONS_SELECT_OPTION_ACTION_H_
