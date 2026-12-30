// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/actions/select_option_action.h"

#include <set>
#include <utility>

#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/strings/string_util.h"
#include "base/task/sequenced_task_runner.h"
#include "chrome/browser/ui/webui/dashboard/actions/action_types.h"
#include "content/public/browser/browser_accessibility_state.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/scoped_accessibility_mode.h"
#include "content/public/browser/web_contents.h"
#include "ui/accessibility/ax_action_data.h"
#include "ui/accessibility/ax_enums.mojom.h"
#include "ui/accessibility/ax_mode.h"
#include "ui/accessibility/ax_node.h"
#include "ui/accessibility/ax_tree.h"
#include "ui/accessibility/ax_tree_manager.h"

namespace dashboard {

namespace {

constexpr base::TimeDelta kPollInterval = base::Milliseconds(150);
constexpr base::TimeDelta kVerifyWindow = base::Seconds(5);

bool IsDropdownRole(ax::mojom::Role role) {
  return role == ax::mojom::Role::kComboBoxSelect ||
         role == ax::mojom::Role::kListBox;
}

bool IsOptionRole(ax::mojom::Role role) {
  return role == ax::mojom::Role::kMenuListOption ||
         role == ax::mojom::Role::kListBoxOption;
}

std::string NodeName(const ui::AXNode& node) {
  return NormalizeDropdownText(
      node.GetStringAttribute(ax::mojom::StringAttribute::kName));
}

// Options under `node`, not descending into nested dropdowns.
void CollectOptions(const ui::AXNode& node,
                    std::vector<const ui::AXNode*>* out) {
  for (const ui::AXNode* child : node.children()) {
    if (IsDropdownRole(child->GetRole())) {
      continue;
    }
    if (IsOptionRole(child->GetRole())) {
      out->push_back(child);
    }
    CollectOptions(*child, out);
  }
}

void CollectCandidates(const ui::AXNode& node,
                       const std::string& want,
                       std::vector<DropdownCandidate>* out) {
  if (IsDropdownRole(node.GetRole())) {
    std::vector<const ui::AXNode*> options;
    CollectOptions(node, &options);
    const ui::AXNode* exact = nullptr;
    const ui::AXNode* partial = nullptr;
    for (const ui::AXNode* option : options) {
      const std::string name = NodeName(*option);
      if (name == want) {
        exact = option;
        break;
      }
      if (!partial && !want.empty() &&
          name.find(want) != std::string::npos) {
        partial = option;
      }
    }
    if (const ui::AXNode* hit = exact ? exact : partial) {
      DropdownCandidate c;
      c.select_id = node.id();
      c.option_id = hit->id();
      c.select_name = NodeName(node);
      c.option_name = NodeName(*hit);
      c.exact = exact != nullptr;
      out->push_back(std::move(c));
    }
  }
  for (const ui::AXNode* child : node.children()) {
    CollectCandidates(*child, want, out);
  }
}

bool ShowsOption(const ui::AXNode* select,
                 const ui::AXNode* option,
                 const std::string& option_name) {
  return (option &&
          option->GetBoolAttribute(ax::mojom::BoolAttribute::kSelected)) ||
         (select && NormalizeDropdownText(select->GetStringAttribute(
                        ax::mojom::StringAttribute::kValue)) == option_name);
}

bool NameMatchesHint(const std::string& name, const std::string& hint) {
  if (name.empty() || hint.empty()) {
    return false;
  }
  return name == hint || name.find(hint) != std::string::npos ||
         hint.find(name) != std::string::npos;
}

}  // namespace

std::string NormalizeDropdownText(const std::string& text) {
  return base::ToLowerASCII(
      base::CollapseWhitespaceASCII(text, /*trim_sequences_with_line_breaks=*/
                                    true));
}

std::vector<DropdownCandidate> FindDropdownCandidates(
    const ui::AXTree& tree,
    const std::string& want_option) {
  std::vector<DropdownCandidate> out;
  if (tree.root()) {
    CollectCandidates(*tree.root(), NormalizeDropdownText(want_option), &out);
  }
  return out;
}

std::optional<DropdownCandidate> PickDropdownCandidate(
    const std::vector<DropdownCandidate>& candidates,
    const std::vector<std::string>& name_hints,
    std::string* why_not) {
  if (candidates.empty()) {
    if (why_not) {
      *why_not = "no dropdown on the page has that option";
    }
    return std::nullopt;
  }
  std::vector<DropdownCandidate> pool;
  for (const auto& c : candidates) {
    if (c.exact) {
      pool.push_back(c);
    }
  }
  if (pool.empty()) {
    pool = candidates;
  }
  if (pool.size() > 1 && !name_hints.empty()) {
    std::vector<DropdownCandidate> hinted;
    for (const auto& c : pool) {
      for (const auto& hint : name_hints) {
        if (NameMatchesHint(c.select_name, NormalizeDropdownText(hint))) {
          hinted.push_back(c);
          break;
        }
      }
    }
    if (!hinted.empty()) {
      pool = std::move(hinted);
    }
  }
  if (pool.size() > 1) {
    if (why_not) {
      std::string names;
      for (const auto& c : pool) {
        names += (names.empty() ? "\"" : ", \"") + c.select_name + "\"";
      }
      *why_not = "several dropdowns have that option (" + names +
                 "); add an ACCESSIBILITY_NAME locator with the dropdown's "
                 "label";
    }
    return std::nullopt;
  }
  return pool.front();
}

bool DropdownShowsOption(const ui::AXTree& tree,
                         const DropdownCandidate& chosen) {
  // Same nodes first; then look the dropdown up again by name, because pages
  // often rebuild the control (new node ids) when its value changes.
  if (ShowsOption(tree.GetFromId(chosen.select_id),
                  tree.GetFromId(chosen.option_id), chosen.option_name)) {
    return true;
  }
  for (const auto& c : FindDropdownCandidates(tree, chosen.option_name)) {
    if (c.select_name == chosen.select_name && c.exact &&
        ShowsOption(tree.GetFromId(c.select_id), tree.GetFromId(c.option_id),
                    chosen.option_name)) {
      return true;
    }
  }
  return false;
}

}  // namespace dashboard

SelectOptionAction::SelectOptionAction(Profile* profile)
    : dashboard::actions::Action(profile) {}

SelectOptionAction::~SelectOptionAction() = default;

bool SelectOptionAction::SetParams(const base::Value::Dict& params) {
  const std::string* want = params.FindString("selectOption");
  if (!want || base::TrimWhitespaceASCII(*want, base::TRIM_ALL).empty()) {
    return false;
  }
  want_option_ = *want;
  name_hints_.clear();
  if (const base::Value::List* list = params.FindList("locators")) {
    for (const auto& locator : dashboard::ConvertLocators(*list)) {
      switch (locator.type) {
        case dashboard::LocatorType::ACCESSIBILITY_NAME:
        case dashboard::LocatorType::TEXT_CONTENT:
        case dashboard::LocatorType::NAME:
        case dashboard::LocatorType::ID:
          name_hints_.push_back(locator.value);
          break;
        default:
          break;
      }
    }
  }
  wait_timeout_ms_ = params.FindInt("waitTimeout").value_or(15000);
  // Persist as the click step it came from.
  SetSerializedAction("click", params.Clone());
  SetExecutionPathLabel("accessibility_select");
  return true;
}

void SelectOptionAction::Execute(content::WebContents* web_contents,
                                 Callback callback) {
  callback_ = std::move(callback);
  if (!web_contents) {
    Finish(false, "No web contents");
    return;
  }
  web_contents_ = web_contents->GetWeakPtr();
  // Basic mode (web contents + native APIs) is the least that makes the
  // browser keep a copy of the tab's accessibility tree to search. Scoped to
  // this tab, dropped when the step ends. Pages cannot observe it.
  accessibility_ =
      content::BrowserAccessibilityState::GetInstance()
          ->CreateScopedModeForWebContents(web_contents, ui::kAXModeBasic);
  phase_ = Phase::kFind;
  deadline_ = base::TimeTicks::Now() + base::Milliseconds(wait_timeout_ms_);
  TryFind();
}

void SelectOptionAction::Poll() {
  base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE,
      base::BindOnce(phase_ == Phase::kFind ? &SelectOptionAction::TryFind
                                            : &SelectOptionAction::Verify,
                     weak_ptr_factory_.GetWeakPtr()),
      dashboard::kPollInterval);
}

ui::AXTree* SelectOptionAction::TreeFor(
    content::GlobalRenderFrameHostId frame_id,
    ui::AXTreeID* tree_id_out) const {
  content::RenderFrameHost* rfh = content::RenderFrameHost::FromID(frame_id);
  if (!rfh) {
    return nullptr;
  }
  const ui::AXTreeID tree_id = rfh->GetAXTreeID();
  ui::AXTreeManager* manager = ui::AXTreeManager::FromID(tree_id);
  if (!manager || !manager->ax_tree() || !manager->ax_tree()->root()) {
    return nullptr;
  }
  if (tree_id_out) {
    *tree_id_out = tree_id;
  }
  return manager->ax_tree();
}

void SelectOptionAction::TryFind() {
  if (!web_contents_) {
    Finish(false, "Tab closed");
    return;
  }
  // Collect per frame so the chosen node can be acted on in its own frame.
  struct FrameHit {
    content::GlobalRenderFrameHostId frame_id;
    dashboard::DropdownCandidate candidate;
  };
  std::vector<FrameHit> hits;
  bool any_tree = false;
  web_contents_->GetPrimaryMainFrame()->ForEachRenderFrameHost(
      [&](content::RenderFrameHost* rfh) {
        ui::AXTree* tree = TreeFor(rfh->GetGlobalId(), nullptr);
        if (!tree) {
          return;
        }
        any_tree = true;
        for (auto& c : dashboard::FindDropdownCandidates(*tree, want_option_)) {
          hits.push_back({rfh->GetGlobalId(), std::move(c)});
        }
      });

  std::vector<dashboard::DropdownCandidate> candidates;
  for (const auto& hit : hits) {
    candidates.push_back(hit.candidate);
  }
  std::string why_not;
  std::optional<dashboard::DropdownCandidate> pick =
      dashboard::PickDropdownCandidate(candidates, name_hints_, &why_not);
  if (pick) {
    for (const auto& hit : hits) {
      if (hit.candidate.select_id == pick->select_id &&
          hit.candidate.option_id == pick->option_id) {
        frame_id_ = hit.frame_id;
        break;
      }
    }
    chosen_ = *pick;
    Act();
    return;
  }
  last_miss_ = any_tree ? why_not : "accessibility tree not ready";
  if (base::TimeTicks::Now() >= deadline_) {
    Finish(false, "Dropdown option \"" + want_option_ + "\" not selected: " +
                      last_miss_);
    return;
  }
  Poll();
}

void SelectOptionAction::Act() {
  content::RenderFrameHost* rfh = content::RenderFrameHost::FromID(frame_id_);
  ui::AXTreeID tree_id;
  if (!rfh || !TreeFor(frame_id_, &tree_id)) {
    Finish(false, "Dropdown's frame went away");
    return;
  }
  // Selecting an option that is already selected would deselect it (Blink
  // toggles), so a retry after a slow page must not act again.
  if (dashboard::DropdownShowsOption(*TreeFor(frame_id_, nullptr), chosen_)) {
    Finish(true, "path=accessibility_select dropdown=\"" + chosen_.select_name +
                     "\" option=\"" + chosen_.option_name +
                     "\" already_selected=1");
    return;
  }
  // Focus the dropdown first: selecting an option of an unfocused <select>
  // makes Blink simulate a click on it, which can open the popup.
  ui::AXActionData focus;
  focus.action = ax::mojom::Action::kFocus;
  focus.target_tree_id = tree_id;
  focus.target_node_id = chosen_.select_id;
  rfh->AccessibilityPerformAction(focus);

  ui::AXActionData choose;
  choose.action = ax::mojom::Action::kDoDefault;
  choose.target_tree_id = tree_id;
  choose.target_node_id = chosen_.option_id;
  rfh->AccessibilityPerformAction(choose);

  phase_ = Phase::kVerify;
  deadline_ = base::TimeTicks::Now() + dashboard::kVerifyWindow;
  Poll();
}

void SelectOptionAction::Verify() {
  ui::AXTree* tree = TreeFor(frame_id_, nullptr);
  if (!tree) {
    Finish(false, "Dropdown's frame went away");
    return;
  }
  if (dashboard::DropdownShowsOption(*tree, chosen_)) {
    Finish(true, "path=accessibility_select dropdown=\"" +
                     chosen_.select_name + "\" option=\"" +
                     chosen_.option_name + "\"");
    return;
  }
  if (base::TimeTicks::Now() >= deadline_) {
    const ui::AXNode* select = tree->GetFromId(chosen_.select_id);
    Finish(false, "Chose \"" + chosen_.option_name + "\" in \"" +
                      chosen_.select_name +
                      "\" but the dropdown did not change (select_node=" +
                      (select ? "same" : "gone") + " value=\"" +
                      (select ? select->GetStringAttribute(
                                    ax::mojom::StringAttribute::kValue)
                              : std::string()) +
                      "\")");
    return;
  }
  Poll();
}

void SelectOptionAction::Finish(bool success, const std::string& message) {
  accessibility_.reset();  // This tab only needed accessibility for the step.
  if (!success) {
    LOG(WARNING) << "[SelectOption] " << message;
  }
  if (callback_) {
    std::move(callback_).Run(success, message);
  }
}
