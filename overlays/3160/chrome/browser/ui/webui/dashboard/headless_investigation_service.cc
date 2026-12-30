// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/headless_investigation_service.h"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/no_destructor.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/webui/dashboard/headless_listener_prewarm.h"
#include "chrome/browser/ui/webui/dashboard/script_execution_service.h"
#include "chrome/browser/ui/webui/dashboard/script_execution_service_factory.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"

namespace dashboard {

HeadlessInvestigateTaskSnapshot::HeadlessInvestigateTaskSnapshot() = default;
HeadlessInvestigateTaskSnapshot::HeadlessInvestigateTaskSnapshot(
    HeadlessInvestigateTaskSnapshot&&) noexcept = default;
HeadlessInvestigateTaskSnapshot& HeadlessInvestigateTaskSnapshot::operator=(
    HeadlessInvestigateTaskSnapshot&&) noexcept = default;
HeadlessInvestigateTaskSnapshot::~HeadlessInvestigateTaskSnapshot() = default;

namespace {

struct HeadlessTaskState;

class HeadlessTaskWebContentsObserver : public content::WebContentsObserver {
 public:
  explicit HeadlessTaskWebContentsObserver(HeadlessTaskState* owner)
      : owner_(owner) {}
  ~HeadlessTaskWebContentsObserver() override = default;

  void Watch(content::WebContents* web_contents) { Observe(web_contents); }

  void WebContentsDestroyed() override;

 private:
  raw_ptr<HeadlessTaskState> owner_ = nullptr;
};

// Legacy in-process investigation tab registry. New investigates go through
// InvestigatePageOnHeadlessListener. Keep this map so Debugging UI can
// still stop any leftover headed investigation tabs from older builds.
struct HeadlessTaskState {
  HeadlessTaskState()
      : observer(std::make_unique<HeadlessTaskWebContentsObserver>(this)) {}
  ~HeadlessTaskState() = default;

  raw_ptr<Browser> browser = nullptr;
  raw_ptr<content::WebContents> web_contents = nullptr;
  std::unique_ptr<HeadlessTaskWebContentsObserver> observer;
  bool owns_tab = false;
  std::string active_execution_id;
  std::string open_reason;
  std::string display_label;
  std::string preferred_url;
};

void HeadlessTaskWebContentsObserver::WebContentsDestroyed() {
  if (owner_) {
    owner_->web_contents = nullptr;
  }
  Observe(nullptr);
}

using HeadlessTasksPerProfile =
    std::map<std::string, std::unique_ptr<HeadlessTaskState>>;
using HeadlessTasksByProfile = std::map<Profile*, HeadlessTasksPerProfile>;

HeadlessTasksByProfile& HeadlessInvestigateTasks() {
  static base::NoDestructor<HeadlessTasksByProfile> tasks;
  return *tasks;
}

content::WebContents* ResolveLiveHeadlessTaskWebContents(
    HeadlessTaskState* state) {
  if (!state || !state->browser || !state->web_contents) {
    return nullptr;
  }
  TabStripModel* tabs = state->browser->tab_strip_model();
  if (!tabs) {
    return nullptr;
  }
  if (tabs->GetIndexOfWebContents(state->web_contents) < 0) {
    return nullptr;
  }
  return state->web_contents;
}

}  // namespace

std::vector<HeadlessInvestigateTaskSnapshot> GetHeadlessInvestigateTaskSnapshots(
    Profile* profile) {
  std::vector<HeadlessInvestigateTaskSnapshot> snapshots;
  auto profile_it = HeadlessInvestigateTasks().find(profile);
  if (profile_it == HeadlessInvestigateTasks().end()) {
    return snapshots;
  }
  snapshots.reserve(profile_it->second.size());
  for (const auto& [task_id, task_state_ptr] : profile_it->second) {
    if (task_id.empty() || !task_state_ptr) {
      continue;
    }
    HeadlessInvestigateTaskSnapshot snapshot;
    snapshot.task_id = task_id;
    snapshot.current_url = task_state_ptr->preferred_url;
    if (content::WebContents* live_wc =
            ResolveLiveHeadlessTaskWebContents(task_state_ptr.get())) {
      const std::string live_url = live_wc->GetLastCommittedURL().spec();
      if (!live_url.empty()) {
        snapshot.current_url = live_url;
      }
    }
    snapshot.open_reason = task_state_ptr->open_reason.empty()
                               ? "agentic script repair"
                               : task_state_ptr->open_reason;
    snapshot.display_label = task_state_ptr->display_label.empty()
                                 ? "Investigation"
                                 : task_state_ptr->display_label;
    snapshot.preferred_url = task_state_ptr->preferred_url;
    snapshot.owns_tab = task_state_ptr->owns_tab;
    snapshots.push_back(std::move(snapshot));
  }
  return snapshots;
}

base::Value::Dict StopHeadlessInvestigateTask(Profile* profile,
                                              const std::string& task_id,
                                              bool close_target,
                                              const std::string& reason) {
  base::Value::Dict out;
  out.Set("entrypoint", "StopTask");
  out.Set("task_id", task_id);
  out.Set("taskId", task_id);

  auto& by_profile = HeadlessInvestigateTasks();
  auto profile_it = by_profile.find(profile);
  if (profile_it == by_profile.end()) {
    out.Set("ok", false);
    out.Set("error", "Task profile scope not found.");
    return out;
  }
  auto task_it = profile_it->second.find(task_id);
  if (task_it == profile_it->second.end() || !task_it->second) {
    out.Set("ok", false);
    out.Set("error", "Task not found.");
    return out;
  }

  std::unique_ptr<HeadlessTaskState> state = std::move(task_it->second);
  profile_it->second.erase(task_it);
  if (profile_it->second.empty()) {
    by_profile.erase(profile_it);
  }

  bool stopped_run = false;
  if (!state->active_execution_id.empty()) {
    if (ScriptExecutionService* exec_service =
            ScriptExecutionServiceFactory::GetForProfile(profile)) {
      stopped_run = exec_service->StopRun(state->active_execution_id, reason);
    }
  }

  bool closed_tab = false;
  if (close_target && state->owns_tab && state->browser && state->web_contents) {
    TabStripModel* tabs = state->browser->tab_strip_model();
    if (tabs) {
      const int index = tabs->GetIndexOfWebContents(state->web_contents);
      if (index >= 0) {
        tabs->CloseWebContentsAt(index, TabCloseTypes::CLOSE_NONE);
        closed_tab = true;
      }
    }
  }

  out.Set("ok", true);
  out.Set("stopped_run", stopped_run);
  out.Set("closed_tab", closed_tab);
  return out;
}

void RunHeadlessInvestigatePage(Profile* profile,
                                base::Value::Dict payload,
                                HeadlessInvestigationCallback callback) {
  // Investigate on the isolated headless Chromium. Never open tabs in
  // the headed browser for this path.
  InvestigatePageOnHeadlessListener(profile, std::move(payload),
                                    std::move(callback));
}

}  // namespace dashboard
