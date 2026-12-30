// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_AGENT_HUMAN_INPUT_WATCHER_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_AGENT_HUMAN_INPUT_WATCHER_H_

#include <map>
#include <string>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "content/public/browser/render_widget_host.h"
#include "content/public/browser/render_widget_host_observer.h"
#include "content/public/browser/web_contents_observer.h"

namespace blink {
class WebInputEvent;
}

namespace content {
class NavigationHandle;
class Page;
class WebContents;
}  // namespace content

namespace dashboard {

// Notices a person using the tab the agent loop is acting on, so the loop can
// treat that turn as "learn nothing" and later credit the fix if it helped.
//
// Browser-side only: it observes input on the tab's RenderWidgetHost, the same
// way RecorderController does. Nothing runs in the page. It reports only the
// kind of action ({kind: "click" | "wheel" | "key" | "type" | "navigate"},
// plus the key name for Escape, Enter and Tab), never coordinates, typed text
// or page content.
//
// The agent's own input is ignored: events injected over DevTools carry
// kFromDebugger, native injection runs inside ScopedRecordingSuppression, and
// a short grace period covers the tail of either.
//
// Only visible tabs are armed (HandlePerformAgentAction calls Arm()). Headless
// runs never arm it: nobody can touch those pages.
class AgentHumanInputWatcher
    : public content::WebContentsObserver,
      public content::RenderWidgetHost::InputEventObserver,
      public content::RenderWidgetHostObserver {
 public:
  using ReportCallback = base::RepeatingCallback<void(base::Value::Dict)>;

  // How long the watcher stays armed after the agent's last action.
  static constexpr base::TimeDelta kArmWindow = base::Minutes(3);
  // Input this soon after agent input is treated as the agent's.
  static constexpr base::TimeDelta kAgentGrace = base::Milliseconds(750);
  // At most one report of each kind per this interval.
  static constexpr base::TimeDelta kReportInterval = base::Seconds(1);

  explicit AgentHumanInputWatcher(ReportCallback report);
  AgentHumanInputWatcher(const AgentHumanInputWatcher&) = delete;
  AgentHumanInputWatcher& operator=(const AgentHumanInputWatcher&) = delete;
  ~AgentHumanInputWatcher() override;

  // The agent is acting on |web_contents|: watch it (and only it) until
  // kArmWindow passes without another call.
  void Arm(content::WebContents* web_contents);
  void Disarm();

  // content::RenderWidgetHost::InputEventObserver:
  void OnInputEvent(const content::RenderWidgetHost& host,
                    const blink::WebInputEvent& event,
                    InputEventSource source) override;

  // content::RenderWidgetHostObserver:
  void RenderWidgetHostDestroyed(
      content::RenderWidgetHost* widget_host) override;

  // content::WebContentsObserver:
  void PrimaryPageChanged(content::Page& page) override;
  void DidFinishNavigation(
      content::NavigationHandle* navigation_handle) override;
  void WebContentsDestroyed() override;

 private:
  void AttachToPrimaryWidget();
  void DetachWidget();
  // True when the agent (not a person) produced input right now.
  bool IsAgentInput(int modifiers);
  void Report(const std::string& kind, const std::string& key);

  ReportCallback report_;
  raw_ptr<content::RenderWidgetHost> widget_ = nullptr;
  base::TimeTicks last_agent_input_;
  std::map<std::string, base::TimeTicks> last_report_;
  base::OneShotTimer disarm_timer_;
};

}  // namespace dashboard

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_AGENT_HUMAN_INPUT_WATCHER_H_
