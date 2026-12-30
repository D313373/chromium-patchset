// Copyright 2025 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/dashboard_devtools_client.h"

#include "base/base64.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/memory/ptr_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "chrome/browser/ui/webui/dashboard/run_tab_hold.h"
#include "components/viz/common/frame_sinks/copy_output_result.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/gfx/codec/png_codec.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"

namespace dashboard {

DashboardDevToolsClient::DashboardDevToolsClient(
    content::WebContents* web_contents)
    : web_contents_(web_contents) {
  AttachToDevTools();
}

DashboardDevToolsClient::~DashboardDevToolsClient() {
  Detach();
}

void DashboardDevToolsClient::Detach() {
  if (agent_host_) {
    agent_host_->DetachClient(this);
    agent_host_ = nullptr;
  }
  FailAllPendingCommands("DevTools client detached");
}

int DashboardDevToolsClient::SendCommand(const std::string& method,
                                         base::Value::Dict params) {
  return SendCommand(method, std::move(params), CommandCallback());
}

int DashboardDevToolsClient::SendCommand(const std::string& method,
                                         base::Value::Dict params,
                                         CommandCallback callback) {
  if (!EnsureAttached()) {
    LOG(WARNING)
        << "[DashboardDevToolsClient] Cannot send command, no agent host";
    if (callback) {
      std::move(callback).Run(false, "DevTools client not attached");
    }
    return 0;
  }

  base::Value::Dict cmd;
  const int id = next_command_id_++;
  cmd.Set("id", id);
  cmd.Set("method", method);
  cmd.Set("params", std::move(params));
  if (callback) {
    pending_commands_.emplace(id, std::move(callback));
  }

  std::string json;
  if (!base::JSONWriter::Write(cmd, &json)) {
    LOG(ERROR) << "[DashboardDevToolsClient] Failed to serialize command";
    CompletePendingCommand(id, false, "Failed to serialize command");
    return 0;
  }

  agent_host_->DispatchProtocolMessage(this, base::as_bytes(base::span(json)));

  return id;
}

int DashboardDevToolsClient::SendCommandForResult(
    const std::string& method,
    base::Value::Dict params,
    CommandResultCallback callback) {
  if (!EnsureAttached()) {
    LOG(WARNING)
        << "[DashboardDevToolsClient] Cannot send command, no agent host";
    if (callback) {
      std::move(callback).Run(false, "DevTools client not attached",
                              base::Value::Dict());
    }
    return 0;
  }

  base::Value::Dict cmd;
  const int id = next_command_id_++;
  cmd.Set("id", id);
  cmd.Set("method", method);
  cmd.Set("params", std::move(params));
  if (callback) {
    pending_result_commands_.emplace(id, std::move(callback));
  }

  std::string json;
  if (!base::JSONWriter::Write(cmd, &json)) {
    LOG(ERROR) << "[DashboardDevToolsClient] Failed to serialize command";
    CompletePendingCommand(id, false, "Failed to serialize command");
    return 0;
  }

  agent_host_->DispatchProtocolMessage(this, base::as_bytes(base::span(json)));
  return id;
}

int DashboardDevToolsClient::AddEventObserver(EventCallback callback) {
  if (!callback) {
    return 0;
  }
  const int observer_id = next_event_observer_id_++;
  event_observers_.emplace(observer_id, std::move(callback));
  return observer_id;
}

void DashboardDevToolsClient::RemoveEventObserver(int observer_id) {
  event_observers_.erase(observer_id);
}

void DashboardDevToolsClient::DispatchProtocolMessage(
    content::DevToolsAgentHost* agent_host,
    base::span<const uint8_t> message) {
  std::string msg_str(reinterpret_cast<const char*>(message.data()),
                      message.size());

  std::optional<base::Value> parsed =
      base::JSONReader::Read(msg_str, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
  if (!parsed || !parsed->is_dict()) {
    return;
  }

  const base::Value::Dict& dict = parsed->GetDict();

  // Handle command responses (matched by id)
  if (const base::Value* idv = dict.Find("id")) {
    if (idv->is_int()) {
      int id = idv->GetInt();
      const base::Value::Dict* error = dict.FindDict("error");
      if (error && !error->empty()) {
        const std::string* msg = error->FindString("message");
        CompletePendingCommand(id, false, msg ? *msg : "CDP command failed");
      } else {
        const base::Value::Dict* result = dict.FindDict("result");
        CompletePendingCommand(id, true, "",
                               result ? result->Clone() : base::Value::Dict());
      }

      // Log responses for debugging
      if (error && !error->empty()) {
        const std::string* msg = error->FindString("message");
        VLOG(2) << "[DashboardDevToolsClient] Command " << id
                << " failed: " << (msg ? *msg : "unknown error");
      } else {
        VLOG(2) << "[DashboardDevToolsClient] Command " << id << " succeeded";
      }
    }
  }

  // Handle events (have "method" but no "id")
  if (const std::string* method = dict.FindString("method")) {
    VLOG(2) << "[DashboardDevToolsClient] Event: " << *method;
    const base::Value::Dict* params = dict.FindDict("params");
    const base::Value::Dict empty_params;
    for (const auto& [observer_id, callback] : event_observers_) {
      if (callback) {
        callback.Run(*method, params ? *params : empty_params);
      }
    }
  }
}

void DashboardDevToolsClient::AgentHostClosed(
    content::DevToolsAgentHost* agent_host) {
  if (agent_host == agent_host_.get()) {
    agent_host_ = nullptr;
    FailAllPendingCommands("DevTools agent host closed");
  }
}

bool DashboardDevToolsClient::IsTrusted() {
  // This client is used for dashboard automation which is trusted
  return true;
}

bool DashboardDevToolsClient::UsesBinaryProtocol() {
  return false;
}

std::string DashboardDevToolsClient::GetTypeForMetrics() {
  // ChromeDevToolsSession only accepts a small allowlist of client types.
  // Use the generic bucket so routed CDP fallbacks cannot trip a DCHECK.
  return "Other";
}

void DashboardDevToolsClient::AttachToDevTools() {
  EnsureAttached();
}

bool DashboardDevToolsClient::EnsureAttached() {
  if (agent_host_) {
    return true;
  }

  if (!web_contents_) {
    return false;
  }
  if (web_contents_->IsBeingDestroyed()) {
    return false;
  }

  agent_host_ = content::DevToolsAgentHost::GetOrCreateFor(web_contents_);
  if (!agent_host_) {
    return false;
  }
  if (!agent_host_->AttachClient(this)) {
    LOG(ERROR) << "[DashboardDevToolsClient] Failed to attach DevTools client";
    agent_host_ = nullptr;
    return false;
  }
  VLOG(1) << "[DashboardDevToolsClient] Attached to DevTools for WebContents";
  return true;
}

void DashboardDevToolsClient::CompletePendingCommand(int id,
                                                     bool success,
                                                     const std::string& error,
                                                     base::Value::Dict result) {
  auto it = pending_commands_.find(id);
  if (it != pending_commands_.end()) {
    CommandCallback callback = std::move(it->second);
    pending_commands_.erase(it);
    if (callback) {
      std::move(callback).Run(success, error);
    }
  }
  auto result_it = pending_result_commands_.find(id);
  if (result_it != pending_result_commands_.end()) {
    CommandResultCallback callback = std::move(result_it->second);
    pending_result_commands_.erase(result_it);
    if (callback) {
      std::move(callback).Run(success, error, std::move(result));
    }
  }
}

void DashboardDevToolsClient::FailAllPendingCommands(const std::string& error) {
  auto pending = std::move(pending_commands_);
  pending_commands_.clear();
  for (auto& [id, callback] : pending) {
    if (callback) {
      std::move(callback).Run(false, error);
    }
  }

  auto pending_results = std::move(pending_result_commands_);
  pending_result_commands_.clear();
  for (auto& [id, callback] : pending_results) {
    if (callback) {
      std::move(callback).Run(false, error, base::Value::Dict());
    }
  }
}

namespace {

void CaptureViaCopyFromSurface(
    content::WebContents* web_contents,
    DashboardDevToolsClient::ScreenshotCallback callback) {
  if (!web_contents) {
    std::move(callback).Run(false, "No web contents", std::string());
    return;
  }
  content::RenderWidgetHostView* view = web_contents->GetRenderWidgetHostView();
  if (!view) {
    std::move(callback).Run(false, "Listener surface unavailable for screenshot.",
                            std::string());
    return;
  }
  if (view->GetViewBounds().size().IsEmpty() ||
      !view->IsSurfaceAvailableForCopy()) {
    std::move(callback).Run(false, "Listener surface unavailable for screenshot.",
                            std::string());
    return;
  }
  view->CopyFromSurface(
      gfx::Rect(), gfx::Size(),
      base::BindOnce(
          [](DashboardDevToolsClient::ScreenshotCallback callback,
             const viz::CopyOutputBitmapWithMetadata& result) {
            if (result.bitmap.drawsNothing()) {
              std::move(callback).Run(false, "Captured empty screenshot.",
                                      std::string());
              return;
            }
            std::optional<std::vector<uint8_t>> png =
                gfx::PNGCodec::EncodeBGRASkBitmap(
                    result.bitmap, /*discard_transparency=*/false);
            if (!png || png->empty()) {
              std::move(callback).Run(false, "Failed to encode screenshot.",
                                      std::string());
              return;
            }
            std::move(callback).Run(
                true, std::string(),
                base::Base64Encode(base::span<const uint8_t>(*png)));
          },
          std::move(callback)));
}

// Screenshot of a tab taken from the browser side (CopyFromSurface), so the
// page sees nothing: no DevTools session, no viewport override, no
// full-page resize. A background or headless tab draws no frames, so the tab
// is held visible (no focus) until one is available, which to the page looks
// like someone glancing at the tab. Owns itself; always answers, within
// kTimeout at the latest.
class SurfaceCaptureJob {
 public:
  static void Start(content::WebContents* web_contents,
                    DashboardDevToolsClient::ScreenshotCallback callback) {
    (new SurfaceCaptureJob(web_contents, std::move(callback)))->Begin();
  }

 private:
  static constexpr base::TimeDelta kTimeout = base::Seconds(10);
  static constexpr base::TimeDelta kPollEvery = base::Milliseconds(100);

  SurfaceCaptureJob(content::WebContents* web_contents,
                    DashboardDevToolsClient::ScreenshotCallback callback)
      : web_contents_(web_contents->GetWeakPtr()),
        callback_(std::move(callback)) {}
 public:
  ~SurfaceCaptureJob() = default;

 private:
  void Begin() {
    hold_.Hold(web_contents_.get(), RunTabHold::Focus::kLeave);
    deadline_ = base::TimeTicks::Now() + kTimeout;
    timeout_.Start(FROM_HERE, kTimeout,
                   base::BindOnce(&SurfaceCaptureJob::Finish,
                                  weak_factory_.GetWeakPtr(), false,
                                  std::string("Timed out waiting for the tab "
                                              "to draw a frame."),
                                  std::string()));
    WaitForSurface();
  }

  void WaitForSurface() {
    if (!web_contents_) {
      Finish(false, "Listener tab closed.", std::string());
      return;
    }
    content::RenderWidgetHostView* view =
        web_contents_->GetRenderWidgetHostView();
    if (view && !view->GetViewBounds().size().IsEmpty() &&
        view->IsSurfaceAvailableForCopy()) {
      CaptureViaCopyFromSurface(
          web_contents_.get(),
          base::BindOnce(&SurfaceCaptureJob::Finish,
                         weak_factory_.GetWeakPtr()));
      return;
    }
    if (base::TimeTicks::Now() >= deadline_) {
      return;  // |timeout_| answers.
    }
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&SurfaceCaptureJob::WaitForSurface,
                       weak_factory_.GetWeakPtr()),
        kPollEvery);
  }

  void Finish(bool ok, std::string error, std::string png_base64) {
    timeout_.Stop();
    hold_.ReleaseAll();
    DashboardDevToolsClient::ScreenshotCallback callback =
        std::move(callback_);
    // Drop pending polls and a late copy result before answering.
    weak_factory_.InvalidateWeakPtrs();
    base::SequencedTaskRunner::GetCurrentDefault()->DeleteSoon(FROM_HERE,
                                                               this);
    std::move(callback).Run(ok, std::move(error), std::move(png_base64));
  }

  base::WeakPtr<content::WebContents> web_contents_;
  DashboardDevToolsClient::ScreenshotCallback callback_;
  RunTabHold hold_;
  base::TimeTicks deadline_;
  base::OneShotTimer timeout_;
  base::WeakPtrFactory<SurfaceCaptureJob> weak_factory_{this};
};

}  // namespace

void DashboardDevToolsClient::CapturePngBase64(
    content::WebContents* web_contents,
    ScreenshotCallback callback) {
  if (!web_contents) {
    std::move(callback).Run(false, "No web contents", std::string());
    return;
  }
  SurfaceCaptureJob::Start(web_contents, std::move(callback));
}

}  // namespace dashboard
