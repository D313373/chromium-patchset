// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/run_tab_hold.h"

#include <algorithm>
#include <tuple>
#include <utility>

#include "base/functional/callback_helpers.h"
#include "base/logging.h"
#include "base/memory/raw_ptr.h"
#include "content/public/browser/page.h"
#include "content/public/browser/render_widget_host.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "ui/gfx/geometry/size.h"

#if defined(USE_AURA)
#include "components/viz/common/surfaces/frame_sink_id.h"
#include "components/viz/host/host_frame_sink_client.h"
#include "components/viz/host/host_frame_sink_manager.h"
#include "ui/aura/window.h"
#include "ui/aura/window_tree_host.h"
#include "ui/compositor/compositor.h"
#include "ui/compositor/compositor_observer.h"
#endif

namespace dashboard {

namespace {

content::RenderWidgetHost* MainWidget(content::WebContents* web_contents) {
  content::RenderWidgetHostView* view =
      web_contents ? web_contents->GetRenderWidgetHostView() : nullptr;
  return view ? view->GetRenderWidgetHost() : nullptr;
}

// True when the tab's view has real (OS-level) focus, i.e. the user is in it.
bool HasRealFocus(content::WebContents* web_contents) {
  content::RenderWidgetHostView* view =
      web_contents ? web_contents->GetRenderWidgetHostView() : nullptr;
  return view && view->HasFocus();
}

#if defined(USE_AURA)
// Feeds a held tab's widget begin-frames from its window's compositor.
//
// Chrome parents only the active tab's frame sink under the window's
// compositor. A background tab that counts as visible still gets almost no
// frames (about 2 a second), so it barely renders, sends no accessibility
// updates, and shows a frame rate no real visible page has. This links the
// tab's frame sink under the compositor through a relay sink of our own, so
// it runs at the display's rate. The relay keeps our links separate from the
// ones Chrome adds and removes when the tab is shown or hidden (viz allows a
// frame sink several parents, but each parent/child pair only once).
class FrameFeed : public viz::HostFrameSinkClient,
                  public ui::CompositorObserver {
 public:
  FrameFeed() = default;
  FrameFeed(const FrameFeed&) = delete;
  FrameFeed& operator=(const FrameFeed&) = delete;
  ~FrameFeed() override { Detach(); }

  // (Re)links the tab's current main widget. Call again after a
  // cross-process navigation, which gives the tab a new widget.
  void Attach(content::WebContents* web_contents) {
    Detach();
    content::RenderWidgetHost* widget = MainWidget(web_contents);
    gfx::NativeWindow window =
        web_contents ? web_contents->GetTopLevelNativeWindow() : nullptr;
    if (!widget || !window || !window->GetHost()) {
      VLOG(1) << "[RunTabHold] frame feed skipped: widget=" << !!widget
              << " window=" << !!window
              << " host=" << (window && window->GetHost());
      return;
    }
    ui::Compositor* compositor = window->GetHost()->compositor();
    ui::ContextFactory* factory =
        compositor ? compositor->context_factory() : nullptr;
    viz::HostFrameSinkManager* manager =
        factory ? factory->GetHostFrameSinkManager() : nullptr;
    if (!manager) {
      return;
    }
    relay_id_ = factory->AllocateFrameSinkId();
    manager->RegisterFrameSinkId(relay_id_, this,
                                 viz::ReportFirstSurfaceActivation::kNo);
    manager_ = manager;
    compositor_ = compositor;
    compositor_->AddObserver(this);
    if (!manager->RegisterFrameSinkHierarchy(compositor->frame_sink_id(),
                                             relay_id_)) {
      Detach();
      return;
    }
    parent_id_ = compositor->frame_sink_id();
    child_id_ = widget->GetFrameSinkId();
    // The tab's frames are never drawn while it is off screen, and viz
    // throttles a client with undrawn frames to about one BeginFrame a
    // second. Exempt it so the page runs at the display's frame rate.
    exempt_id_ = child_id_;
    manager->SetUndrawnThrottleExempt(exempt_id_, true);
    if (!manager->RegisterFrameSinkHierarchy(relay_id_, child_id_)) {
      child_id_ = viz::FrameSinkId();
    }
    VLOG(1) << "[RunTabHold] frame feed parent=" << parent_id_.ToString()
            << " relay=" << relay_id_.ToString()
            << " tab=" << child_id_.ToString();
  }

  void Detach() {
    if (!manager_) {
      return;
    }
    if (exempt_id_.is_valid()) {
      manager_->SetUndrawnThrottleExempt(exempt_id_, false);
    }
    if (child_id_.is_valid()) {
      manager_->UnregisterFrameSinkHierarchy(relay_id_, child_id_);
    }
    if (parent_id_.is_valid()) {
      manager_->UnregisterFrameSinkHierarchy(parent_id_, relay_id_);
    }
    manager_->InvalidateFrameSinkId(relay_id_, this, base::DoNothing());
    if (compositor_) {
      compositor_->RemoveObserver(this);
    }
    exempt_id_ = child_id_ = parent_id_ = relay_id_ = viz::FrameSinkId();
    compositor_ = nullptr;
    manager_ = nullptr;
  }

  // ui::CompositorObserver: the window is closing; its compositor goes away.
  void OnCompositingShuttingDown(ui::Compositor* compositor) override {
    Detach();
  }

  // viz::HostFrameSinkClient: the relay never submits frames.
  void OnFirstSurfaceActivation(const viz::SurfaceInfo& surface_info) override {}
  void OnFrameTokenChanged(uint32_t frame_token,
                           base::TimeTicks activation_time) override {}

 private:
  raw_ptr<viz::HostFrameSinkManager> manager_ = nullptr;
  raw_ptr<ui::Compositor> compositor_ = nullptr;
  viz::FrameSinkId relay_id_;
  viz::FrameSinkId parent_id_;
  viz::FrameSinkId child_id_;
  viz::FrameSinkId exempt_id_;
};
#else
// Elsewhere (Mac) a background view renders with its own compositor.
class FrameFeed {
 public:
  void Attach(content::WebContents*) {}
  void Detach() {}
};
#endif  // defined(USE_AURA)

}  // namespace

class RunTabHold::Entry : public content::WebContentsObserver {
 public:
  Entry(RunTabHold* owner, content::WebContents* web_contents, bool give_focus)
      : content::WebContentsObserver(web_contents),
        owner_(owner),
        give_focus_(give_focus) {
    capture_ = web_contents->IncrementCapturerCount(
        gfx::Size(), /*stay_hidden=*/false, /*stay_awake=*/true,
        /*is_activity=*/false);
    feed_.Attach(web_contents);
    FocusPage();
  }

  ~Entry() override {
    // Order: unlink the frame feed, drop the visible capture, then the
    // borrowed page focus.
    feed_.Detach();
    capture_.RunAndReset();
    if (give_focus_ && web_contents() && !HasRealFocus(web_contents())) {
      if (content::RenderWidgetHost* widget = MainWidget(web_contents())) {
        widget->Blur();
      }
    }
  }

  void GiveFocus() {
    give_focus_ = true;
    FocusPage();
  }

  void FocusPage() {
    if (!give_focus_) {
      return;
    }
    if (content::RenderWidgetHost* widget = MainWidget(web_contents())) {
      widget->Focus();
    }
  }

  // content::WebContentsObserver:
  void PrimaryPageChanged(content::Page& page) override {
    feed_.Attach(web_contents());  // New page may mean a new widget.
    FocusPage();
  }
  void WebContentsDestroyed() override {
    feed_.Detach();
    std::ignore = capture_.Release();  // The count dies with the tab.
    Observe(nullptr);    // So the destructor leaves the dying tab alone.
    owner_->Drop(this);  // Deletes `this`; touch nothing after.
  }

 private:
  raw_ptr<RunTabHold> owner_;
  bool give_focus_;
  base::ScopedClosureRunner capture_;
  FrameFeed feed_;
};

RunTabHold::RunTabHold() = default;

RunTabHold::~RunTabHold() {
  ReleaseAll();
}

void RunTabHold::Hold(content::WebContents* web_contents, Focus focus) {
  if (!web_contents) {
    return;
  }
  const bool give_focus = focus == Focus::kGive;
  for (const auto& entry : entries_) {
    if (entry->web_contents() == web_contents) {
      if (give_focus) {
        entry->GiveFocus();
      }
      return;
    }
  }
  entries_.push_back(std::make_unique<Entry>(this, web_contents, give_focus));
}

void RunTabHold::ReleaseAll() {
  std::vector<std::unique_ptr<Entry>> entries;
  entries.swap(entries_);
  entries.clear();
}

bool RunTabHold::IsHeld(const content::WebContents* web_contents) const {
  return std::any_of(entries_.begin(), entries_.end(),
                     [web_contents](const auto& entry) {
                       return entry->web_contents() == web_contents;
                     });
}

void RunTabHold::Drop(Entry* entry) {
  auto it = std::find_if(entries_.begin(), entries_.end(),
                         [entry](const auto& e) { return e.get() == entry; });
  if (it != entries_.end()) {
    entries_.erase(it);
  }
}

}  // namespace dashboard
