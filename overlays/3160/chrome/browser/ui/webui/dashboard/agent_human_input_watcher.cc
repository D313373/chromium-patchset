// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/agent_human_input_watcher.h"

#include <utility>

#include "base/functional/bind.h"
#include "chrome/browser/ui/webui/dashboard/recording_suppression.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/page.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "third_party/blink/public/common/input/web_input_event.h"
#include "third_party/blink/public/common/input/web_keyboard_event.h"
#include "third_party/blink/public/common/input/web_mouse_event.h"
#include "ui/base/page_transition_types.h"
#include "ui/events/keycodes/keyboard_codes.h"

namespace dashboard {

AgentHumanInputWatcher::AgentHumanInputWatcher(ReportCallback report)
    : report_(std::move(report)) {}

AgentHumanInputWatcher::~AgentHumanInputWatcher() {
  DetachWidget();
}

void AgentHumanInputWatcher::Arm(content::WebContents* web_contents) {
  if (!web_contents) {
    return;
  }
  // Arming happens as the agent starts acting: count that as agent input.
  last_agent_input_ = base::TimeTicks::Now();
  if (web_contents != this->web_contents()) {
    DetachWidget();
    Observe(web_contents);
    AttachToPrimaryWidget();
  } else if (!widget_) {
    AttachToPrimaryWidget();
  }
  disarm_timer_.Start(FROM_HERE, kArmWindow,
                      base::BindOnce(&AgentHumanInputWatcher::Disarm,
                                     base::Unretained(this)));
}

void AgentHumanInputWatcher::Disarm() {
  disarm_timer_.Stop();
  DetachWidget();
  Observe(nullptr);
  last_report_.clear();
}

void AgentHumanInputWatcher::AttachToPrimaryWidget() {
  DetachWidget();
  content::WebContents* wc = web_contents();
  content::RenderFrameHost* rfh = wc ? wc->GetPrimaryMainFrame() : nullptr;
  content::RenderWidgetHost* host = rfh ? rfh->GetRenderWidgetHost() : nullptr;
  if (!host) {
    return;
  }
  widget_ = host;
  widget_->AddObserver(this);
  widget_->AddInputEventObserver(this);
}

void AgentHumanInputWatcher::DetachWidget() {
  if (!widget_) {
    return;
  }
  widget_->RemoveInputEventObserver(this);
  widget_->RemoveObserver(this);
  widget_ = nullptr;
}

bool AgentHumanInputWatcher::IsAgentInput(int modifiers) {
  const base::TimeTicks now = base::TimeTicks::Now();
  if ((modifiers & blink::WebInputEvent::kFromDebugger) ||
      dashboard::IsRecordingSuppressed()) {
    last_agent_input_ = now;
    return true;
  }
  return !last_agent_input_.is_null() &&
         now - last_agent_input_ < kAgentGrace;
}

void AgentHumanInputWatcher::OnInputEvent(const content::RenderWidgetHost& host,
                                          const blink::WebInputEvent& event,
                                          InputEventSource source) {
  const blink::WebInputEvent::Type type = event.GetType();
  // Mouse moves are not interventions; skip them before any other work.
  if (type == blink::WebInputEvent::Type::kMouseMove ||
      type == blink::WebInputEvent::Type::kMouseUp ||
      type == blink::WebInputEvent::Type::kKeyUp ||
      type == blink::WebInputEvent::Type::kChar) {
    return;
  }
  if (IsAgentInput(event.GetModifiers())) {
    return;
  }
  if (type == blink::WebInputEvent::Type::kMouseDown) {
    Report("click", std::string());
    return;
  }
  if (type == blink::WebInputEvent::Type::kMouseWheel ||
      type == blink::WebInputEvent::Type::kGestureScrollBegin) {
    Report("wheel", std::string());
    return;
  }
  if (type == blink::WebInputEvent::Type::kRawKeyDown ||
      type == blink::WebInputEvent::Type::kKeyDown) {
    const auto& key = static_cast<const blink::WebKeyboardEvent&>(event);
    switch (key.windows_key_code) {
      case ui::VKEY_ESCAPE:
        Report("key", "Escape");
        return;
      case ui::VKEY_RETURN:
        Report("key", "Enter");
        return;
      case ui::VKEY_TAB:
        Report("key", "Tab");
        return;
      default:
        break;
    }
    // A printable key means typing. The character itself is not reported.
    if (key.text[0] != 0) {
      Report("type", std::string());
    }
  }
}

void AgentHumanInputWatcher::DidFinishNavigation(
    content::NavigationHandle* navigation_handle) {
  if (!navigation_handle || !navigation_handle->IsInPrimaryMainFrame() ||
      !navigation_handle->HasCommitted() ||
      navigation_handle->IsSameDocument()) {
    return;
  }
  // Only navigations a person starts from the browser itself: the address
  // bar, or back/forward. Link clicks are already reported as clicks.
  const ui::PageTransition transition = navigation_handle->GetPageTransition();
  const bool from_browser_ui =
      (transition & ui::PAGE_TRANSITION_FROM_ADDRESS_BAR) ||
      (transition & ui::PAGE_TRANSITION_FORWARD_BACK);
  if (from_browser_ui && !IsAgentInput(0)) {
    Report("navigate", std::string());
  }
}

void AgentHumanInputWatcher::PrimaryPageChanged(content::Page& page) {
  // A cross-site navigation can swap the widget; follow it.
  AttachToPrimaryWidget();
}

void AgentHumanInputWatcher::RenderWidgetHostDestroyed(
    content::RenderWidgetHost* widget_host) {
  if (widget_host == widget_) {
    widget_ = nullptr;
  }
}

void AgentHumanInputWatcher::WebContentsDestroyed() {
  Disarm();
}

void AgentHumanInputWatcher::Report(const std::string& kind,
                                    const std::string& key) {
  const base::TimeTicks now = base::TimeTicks::Now();
  const std::string slot = key.empty() ? kind : kind + ":" + key;
  auto it = last_report_.find(slot);
  if (it != last_report_.end() && now - it->second < kReportInterval) {
    return;
  }
  last_report_[slot] = now;
  base::Value::Dict evt;
  evt.Set("kind", kind);
  if (!key.empty()) {
    evt.Set("key", key);
  }
  report_.Run(std::move(evt));
}

}  // namespace dashboard
