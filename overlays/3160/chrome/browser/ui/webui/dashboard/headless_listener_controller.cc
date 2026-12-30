// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/headless_listener_controller.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/no_destructor.h"
#include "base/values.h"
#include "build/build_config.h"
#include "chrome/browser/profiles/profile.h"

#if BUILDFLAG(IS_POSIX) || BUILDFLAG(IS_WIN)
#include <tuple>

#include "base/command_line.h"
#include "base/compiler_specific.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/base_paths.h"
#include "base/path_service.h"
#include "base/process/launch.h"
#include "base/process/process.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/uuid.h"
#include "chrome/browser/ui/webui/dashboard/headless_listener_ipc.h"
#include "chrome/browser/ui/webui/dashboard/script_store.h"
#include "chrome/common/chrome_switches.h"
#include "content/public/common/content_switches.h"
#include "ui/display/display.h"
#include "ui/display/screen.h"
#include "ui/gfx/switches.h"

#if BUILDFLAG(IS_POSIX)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/posix/eintr_wrapper.h"
#endif

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include "base/strings/utf_string_conversions.h"
#include "base/win/scoped_handle.h"
#endif
#endif  // BUILDFLAG(IS_POSIX) || BUILDFLAG(IS_WIN)

namespace dashboard {
namespace {

std::map<Profile*, HeadlessListenerController*>& ControllersByProfile() {
  static base::NoDestructor<std::map<Profile*, HeadlessListenerController*>>
      map;
  return *map;
}

#if BUILDFLAG(IS_POSIX) || BUILDFLAG(IS_WIN)

base::FilePath SharedHeadlessUserDataDir() {
  if (const char* env = std::getenv("HEADLESS_SHARED_PROFILE"); env && *env) {
    return base::FilePath::FromUTF8Unsafe(env);
  }
#if BUILDFLAG(IS_WIN)
  base::FilePath app_data;
  if (base::PathService::Get(base::DIR_LOCAL_APP_DATA, &app_data) &&
      !app_data.empty()) {
    return app_data.AppendASCII("Simulachrome")
        .AppendASCII("Headless")
        .AppendASCII("headless_shared");
  }
  return base::FilePath();
#else
  base::FilePath sock = DefaultHeadlessControlSocketPath();
  if (sock.empty()) {
    return base::FilePath();
  }
  return sock.DirName().AppendASCII("headless_shared");
#endif
}

struct LaunchChildResult {
  bool ok = false;
  std::string error;
  base::Process process;
};

void ClearStaleProcessSingletonFiles(const base::FilePath& user_data) {
  // Orphaned Singleton* files make the next launch hand off to a dead PID and
  // exit before HeadlessListenerAgent can bind control.sock.
  for (const char* name :
       {"SingletonLock", "SingletonCookie", "SingletonSocket"}) {
    const base::FilePath path = user_data.AppendASCII(name);
    if (base::PathExists(path)) {
      LOG(WARNING) << "[HeadlessController] Clearing stale " << name << " at "
                   << path;
      base::DeleteFile(path);
    }
  }
}

void CopyFileWithSqliteSidecars(const base::FilePath& src,
                                const base::FilePath& dst) {
  if (!base::PathExists(src) || !base::CreateDirectory(dst.DirName())) {
    return;
  }
  std::ignore = base::CopyFile(src, dst);
  for (const base::FilePath::CharType* suffix :
       {FILE_PATH_LITERAL("-wal"), FILE_PATH_LITERAL("-shm"),
        FILE_PATH_LITERAL("-journal")}) {
    const base::FilePath side_src =
        src.DirName().Append(src.BaseName().value() + suffix);
    if (base::PathExists(side_src)) {
      std::ignore = base::CopyFile(
          side_src, dst.DirName().Append(dst.BaseName().value() + suffix));
    }
  }
}

// Mirror the old Python _warm_sync: copy session state from the headed profile
// so headless listeners resume logged-in sessions.
void WarmSyncHeadlessSessionFromHeadedBlocking(
    const base::FilePath& headed_profile_dir,
    const base::FilePath& headless_user_data) {
  if (headed_profile_dir.empty() || headless_user_data.empty()) {
    return;
  }
  const base::FilePath dst_default =
      headless_user_data.AppendASCII("Default");
  if (!base::CreateDirectory(dst_default) ||
      !base::CreateDirectory(dst_default.AppendASCII("Network"))) {
    LOG(WARNING) << "[HeadlessController] Failed creating Default under "
                 << headless_user_data;
    return;
  }

  CopyFileWithSqliteSidecars(headed_profile_dir.AppendASCII("Cookies"),
                             dst_default.AppendASCII("Cookies"));
  CopyFileWithSqliteSidecars(
      headed_profile_dir.AppendASCII("Network").AppendASCII("Cookies"),
      dst_default.AppendASCII("Network").AppendASCII("Cookies"));

  const base::FilePath src_ls =
      headed_profile_dir.AppendASCII("Local Storage");
  const base::FilePath dst_ls = dst_default.AppendASCII("Local Storage");
  if (base::DirectoryExists(src_ls)) {
    base::DeletePathRecursively(dst_ls);
    std::ignore = base::CopyDirectory(src_ls, dst_ls, /*recursive=*/true);
  }

  const base::FilePath src_nap =
      headed_profile_dir.AppendASCII("Network Action Predictor");
  const base::FilePath dst_nap =
      dst_default.AppendASCII("Network Action Predictor");
  if (base::PathExists(src_nap)) {
    if (base::DirectoryExists(src_nap)) {
      base::DeletePathRecursively(dst_nap);
      std::ignore = base::CopyDirectory(src_nap, dst_nap, /*recursive=*/true);
    } else {
      CopyFileWithSqliteSidecars(src_nap, dst_nap);
    }
  }
  LOG(INFO) << "[HeadlessController] Warm-synced session state from "
            << headed_profile_dir << " -> " << headless_user_data;
}

// The headed browser's OSCrypt key, so copied cookies and secrets.ini decrypt
// in the child. Windows keeps the key in Local State (os_crypt.*); macOS and
// Linux keep it in the keychain, which both processes already share. Must run
// before the child starts, or it writes a fresh key of its own.
void ShareOsCryptKeyBlocking(const base::FilePath& headed_user_data,
                             const base::FilePath& headless_user_data) {
  std::string src_json;
  if (!base::ReadFileToString(
          headed_user_data.Append(FILE_PATH_LITERAL("Local State")),
          &src_json)) {
    return;
  }
  std::optional<base::Value> src = base::JSONReader::Read(
      src_json, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
  const base::Value::Dict* os_crypt =
      src && src->is_dict() ? src->GetDict().FindDict("os_crypt") : nullptr;
  if (!os_crypt) {
    return;
  }
  const base::FilePath dst_path =
      headless_user_data.Append(FILE_PATH_LITERAL("Local State"));
  base::Value::Dict dst;
  std::string dst_json;
  if (base::ReadFileToString(dst_path, &dst_json)) {
    std::optional<base::Value> parsed = base::JSONReader::Read(
        dst_json, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
    if (parsed && parsed->is_dict()) {
      dst = std::move(parsed->GetDict());
    }
  }
  if (const base::Value::Dict* current = dst.FindDict("os_crypt");
      current && *current == *os_crypt) {
    return;
  }
  dst.Set("os_crypt", os_crypt->Clone());
  std::string out;
  if (!base::JSONWriter::Write(dst, &out) || !base::WriteFile(dst_path, out)) {
    LOG(WARNING) << "[HeadlessController] Could not share the OSCrypt key";
    return;
  }
  LOG(INFO) << "[HeadlessController] Shared OSCrypt key with headless profile";
}

// How the headless child should look to a page. Read on the UI thread from
// the headed machine's real primary display, so screen, window and DPR match
// the headed browser instead of headless defaults (800x600 screen).
struct HeadlessLaunchSettings {
  std::string screen_info;   // --screen-info value; empty keeps the default.
  std::string window_size;   // --window-size value.
  int debug_port = 0;        // Remote debugging port; 0 means none.
};

// Opt-in only, for driving the headless child from outside tools while
// testing: start the headed browser with --simulachrome-headless-debug-port=N.
constexpr char kHeadlessDebugPortSwitch[] = "simulachrome-headless-debug-port";

HeadlessLaunchSettings ComputeHeadlessLaunchSettingsOnUi() {
  HeadlessLaunchSettings out;
  out.window_size = "1366,768";
  if (display::Screen* screen = display::Screen::Get()) {
    const display::Display primary = screen->GetPrimaryDisplay();
    const gfx::Rect bounds = primary.bounds();
    if (!bounds.IsEmpty()) {
      const gfx::Insets insets = primary.GetWorkAreaInsets();
      out.screen_info = base::StringPrintf(
          "{0,0 %dx%d devicePixelRatio=%g colorDepth=%d workAreaLeft=%d "
          "workAreaTop=%d workAreaRight=%d workAreaBottom=%d}",
          bounds.width(), bounds.height(), primary.device_scale_factor(),
          primary.color_depth() > 0 ? primary.color_depth() : 24,
          insets.left(), insets.top(), insets.right(), insets.bottom());
      // A maximized window: the work area, like a typical headed window.
      const gfx::Rect work = primary.work_area();
      if (!work.IsEmpty()) {
        out.window_size =
            base::StringPrintf("%d,%d", work.width(), work.height());
      }
    }
  }
  const std::string port =
      base::CommandLine::ForCurrentProcess()->GetSwitchValueASCII(
          kHeadlessDebugPortSwitch);
  int port_number = 0;
  if (!port.empty() && base::StringToInt(port, &port_number) &&
      port_number > 0 && port_number < 65536) {
    out.debug_port = port_number;
  }
  return out;
}

LaunchChildResult LaunchHeadlessChildBlocking(
    base::FilePath browser,
    base::FilePath socket_path,
    base::FilePath user_data,
    base::FilePath scripts_dir,
    base::FilePath headed_profile_dir,
    HeadlessLaunchSettings settings) {
  LaunchChildResult out;
  if (socket_path.empty() || user_data.empty()) {
    out.error = "Missing headless paths.";
    return out;
  }
#if !BUILDFLAG(IS_WIN)
  if (!base::CreateDirectory(socket_path.DirName())) {
    out.error = "Failed to create Headless control directory.";
    return out;
  }
#endif
  if (!base::CreateDirectory(user_data)) {
    out.error = "Failed to create shared headless profile dir.";
    return out;
  }
  ClearStaleProcessSingletonFiles(user_data);
#if !BUILDFLAG(IS_WIN)
  // Stale control socket from a previous crash can make bind() fail.
  base::DeleteFile(socket_path);
#endif
  WarmSyncHeadlessSessionFromHeadedBlocking(headed_profile_dir, user_data);
  if (!headed_profile_dir.empty()) {
    ShareOsCryptKeyBlocking(headed_profile_dir.DirName(), user_data);
  }

  base::CommandLine cmd(browser);
  cmd.AppendSwitchASCII(switches::kHeadless, "new");
  // --headless turns on navigator.webdriver; this switch is applied after it.
  cmd.AppendSwitchASCII("disable-blink-features", "AutomationControlled");
  cmd.AppendSwitch(switches::kHeadlessListener);
  if (settings.debug_port > 0) {
    // Local tools (CDP clients) send no Origin header, so no
    // --remote-allow-origins: web pages cannot connect to it.
    cmd.AppendSwitchASCII(switches::kRemoteDebuggingPort,
                          base::NumberToString(settings.debug_port));
    cmd.AppendSwitchASCII("remote-debugging-address", "127.0.0.1");
  }
  cmd.AppendSwitch(switches::kNoFirstRun);
  cmd.AppendSwitch("disable-service-worker");
  cmd.AppendSwitch(switches::kNoStartupWindow);
  cmd.AppendSwitchPath(switches::kUserDataDir, user_data);
  cmd.AppendSwitchASCII("window-size", settings.window_size);
  if (!settings.screen_info.empty()) {
    cmd.AppendSwitchASCII(switches::kScreenInfo, settings.screen_info);
  }
  // Debugging aid: a headed browser run with logging passes it on, so the
  // child writes chrome_debug.log into its own user-data dir.
  {
    const base::CommandLine& parent = *base::CommandLine::ForCurrentProcess();
    for (const char* sw : {"enable-logging", "v", "vmodule", "log-level"}) {
      if (parent.HasSwitch(sw)) {
        cmd.AppendSwitchNative(sw, parent.GetSwitchValueNative(sw));
      }
    }
  }
  cmd.AppendArg("about:blank");

  base::LaunchOptions options;
  options.current_directory = browser.DirName();
#if BUILDFLAG(IS_WIN)
  options.environment[base::UTF8ToWide(kHeadlessControlSocketEnv)] =
      socket_path.value();
  options.environment[L"DASHBOARD_SCRIPTS_DIR"] = scripts_dir.value();
  if (!headed_profile_dir.empty()) {
    options.environment[base::UTF8ToWide(kSimulachromeDataDirEnv)] =
        headed_profile_dir.AppendASCII("SimulachromeData").value();
  }
#else
  options.environment[kHeadlessControlSocketEnv] = socket_path.AsUTF8Unsafe();
  options.environment["DASHBOARD_SCRIPTS_DIR"] = scripts_dir.AsUTF8Unsafe();
  if (!headed_profile_dir.empty()) {
    options.environment[kSimulachromeDataDirEnv] =
        headed_profile_dir.AppendASCII("SimulachromeData").AsUTF8Unsafe();
  }
#endif
#if BUILDFLAG(IS_MAC)
  // Avoid a second dock tile for the same Chromium.app when the child runs
  // headless / --no-startup-window (macOS treats siblings as the same app).
  options.environment["LSUIElement"] = "1";
#endif

#if BUILDFLAG(IS_POSIX)
  const base::FilePath log_path =
      socket_path.DirName().AppendASCII("headless_listener_launch.log");
  base::File log_file(
      log_path, base::File::FLAG_OPEN_ALWAYS | base::File::FLAG_APPEND |
                    base::File::FLAG_WRITE);
  if (log_file.IsValid()) {
    options.fds_to_remap.emplace_back(log_file.GetPlatformFile(),
                                      STDERR_FILENO);
  }
#endif

  LOG(INFO) << "[HeadlessController] Launching: " << cmd.GetCommandLineString();
  out.process = base::LaunchProcess(cmd, options);
  if (!out.process.IsValid()) {
    out.error = "Failed to launch headless Chromium.";
    return out;
  }
  out.ok = true;
  return out;
}

}  // namespace
#endif  // BUILDFLAG(IS_POSIX) || BUILDFLAG(IS_WIN)

#if BUILDFLAG(IS_POSIX)
class HeadlessListenerController::Impl {
 public:
  explicit Impl(Profile* profile) : profile_(profile) {}

  void SetOwner(HeadlessListenerController* owner) { owner_ = owner; }

  ~Impl() {
    Disconnect();
    if (child_.IsValid()) {
      child_.Terminate(0, /*wait=*/false);
      child_.Close();
    }
  }

  void SetTriggerCallback(TriggerCallback callback) {
    trigger_callback_ = std::move(callback);
  }

  void EnsureReady(base::OnceCallback<void(bool, std::string)> done) {
    if (client_fd_ >= 0) {
      std::move(done).Run(true, std::string());
      return;
    }
    ready_waiters_.push_back(std::move(done));
    if (launch_in_progress_) {
      return;
    }
    launch_in_progress_ = true;

    socket_path_ = DefaultHeadlessControlSocketPath();
    if (socket_path_.empty()) {
      FinishReady(false, "No control socket path.");
      return;
    }

    // Child already live from a prior launch: just reconnect.
    if (child_.IsValid()) {
      connect_attempts_ = 0;
      TryConnect();
      return;
    }

    const base::FilePath browser =
        base::CommandLine::ForCurrentProcess()->GetProgram();
    const base::FilePath user_data = SharedHeadlessUserDataDir();
    const base::FilePath scripts_dir = ScriptStore::ScriptsDir(profile_);
    const base::FilePath headed_profile =
        profile_ ? profile_->GetPath() : base::FilePath();

    // CreateDirectory / LaunchProcess are MayBlock — never on the UI thread
    // (DCHECK_IS_ON / DCHECK_ALWAYS_ON builds abort via AssertBlockingAllowed).
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE,
        {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&LaunchHeadlessChildBlocking, browser, socket_path_,
                       user_data, scripts_dir, headed_profile,
                       ComputeHeadlessLaunchSettingsOnUi()),
        base::BindOnce(&Impl::OnChildLaunchFinished,
                       weak_factory_.GetWeakPtr()));
  }

  void StartListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("start_listener", script_id, std::move(done));
  }

  void StopListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("stop_listener", script_id, std::move(done));
  }

  void ListActive(ResponseCallback done) {
    SendCommand("list_active", std::string(), std::move(done));
  }

  void Warm(ResponseCallback done) {
    SendCommand("warm", std::string(), std::move(done));
  }

  void ClearPendingTriggers(ResponseCallback done) {
    SendCommand("clear_pending_triggers", std::string(), std::move(done));
  }

  void InvestigatePage(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("investigate_page", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void ExecuteActions(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("execute_actions", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void RunScript(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("run_script", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void ResumeFromStep(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("resume_from_step", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void RefreshListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("refresh", script_id, std::move(done));
  }

  void CaptureScreenshot(const std::string& script_id, ResponseCallback done) {
    SendCommand("capture_screenshot", script_id, std::move(done));
  }

 private:
  void OnChildLaunchFinished(LaunchChildResult result) {
    if (!result.ok) {
      FinishReady(false, result.error.empty()
                             ? "Failed to launch headless Chromium."
                             : result.error);
      return;
    }
    child_ = std::move(result.process);
    connect_attempts_ = 0;
    TryConnect();
  }

  void TryConnect() {
    // Chromium headless startup + agent bind can take well over 10s on a cold
    // shared profile; allow ~45s before failing the headed start request.
    constexpr int kMaxAttempts = 180;
    if (connect_attempts_++ >= kMaxAttempts) {
      FinishReady(false, "Timed out waiting for headless control socket.");
      return;
    }
    const int fd = HANDLE_EINTR(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) {
      ScheduleReconnect();
      return;
    }
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    const std::string path = socket_path_.AsUTF8Unsafe();
    if (path.size() >= sizeof(addr.sun_path)) {
      IGNORE_EINTR(close(fd));
      FinishReady(false, "Control socket path too long.");
      return;
    }
    UNSAFE_TODO(memcpy(addr.sun_path, path.data(), path.size()));
    if (HANDLE_EINTR(connect(fd, reinterpret_cast<sockaddr*>(&addr),
                             sizeof(addr))) != 0) {
      IGNORE_EINTR(close(fd));
      ScheduleReconnect();
      return;
    }
    client_fd_ = fd;
    WatchClient();
    // Handshake.
    SendCommand(
        "warm", std::string(),
        base::BindOnce(
            [](base::WeakPtr<Impl> self, bool ok, base::Value::Dict) {
              if (!self) {
                return;
              }
              self->FinishReady(ok, ok ? std::string()
                                       : "Headless warm handshake failed.");
            },
            weak_factory_.GetWeakPtr()));
  }

  void ScheduleReconnect() {
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&Impl::TryConnect, weak_factory_.GetWeakPtr()),
        base::Milliseconds(250));
  }

  void FinishReady(bool ok, std::string error) {
    launch_in_progress_ = false;
    std::vector<base::OnceCallback<void(bool, std::string)>> waiters;
    waiters.swap(ready_waiters_);
    for (auto& waiter : waiters) {
      std::move(waiter).Run(ok, error);
    }
  }

  void Disconnect() {
    client_watcher_.reset();
    if (client_fd_ >= 0) {
      IGNORE_EINTR(close(client_fd_));
      client_fd_ = -1;
    }
  }

  void WatchClient() {
    client_watcher_ = base::FileDescriptorWatcher::WatchReadable(
        client_fd_,
        base::BindRepeating(&Impl::OnClientReadable,
                            weak_factory_.GetWeakPtr()));
  }

  void OnClientReadable() {
    if (client_fd_ < 0) {
      return;
    }
    std::string error;
    std::optional<base::Value::Dict> msg =
        ReadFramedJsonMessage(client_fd_, &error);
    if (!msg) {
      LOG(WARNING) << "[HeadlessController] read failed: " << error;
      Disconnect();
      for (auto& [id, cb] : pending_) {
        std::move(cb).Run(false, MakeIpcErrorResponse(id, error));
      }
      pending_.clear();
      return;
    }
    const std::string type =
        msg->FindString("type") ? *msg->FindString("type") : std::string();
    if (type == "trigger" ||
        (msg->FindString("action") &&
         *msg->FindString("action") == "trigger")) {
      if (trigger_callback_) {
        trigger_callback_.Run(std::move(*msg));
      }
      return;
    }
    const std::string request_id = msg->FindString("request_id")
                                       ? *msg->FindString("request_id")
                                       : std::string();
    auto it = pending_.find(request_id);
    if (it == pending_.end()) {
      return;
    }
    ResponseCallback cb = std::move(it->second);
    pending_.erase(it);
    const bool ok = msg->FindBool("ok").value_or(false);
    std::move(cb).Run(ok, std::move(*msg));
  }

  void SendCommand(const std::string& type,
                   const std::string& script_id,
                   ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, std::string type, std::string script_id,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            std::move(done).Run(false, MakeIpcErrorResponse("", error));
            return;
          }
          self->SendCommandReady(type, script_id, std::move(done));
        },
        weak_factory_.GetWeakPtr(), type, script_id, std::move(done)));
  }

  void SendCommandReady(const std::string& type,
                        const std::string& script_id,
                        ResponseCallback done) {
    if (client_fd_ < 0) {
      std::move(done).Run(false,
                          MakeIpcErrorResponse("", "Not connected to headless."));
      return;
    }
    const std::string request_id =
        base::Uuid::GenerateRandomV4().AsLowercaseString();
    base::Value::Dict req = MakeIpcRequest(type, request_id);
    if (!script_id.empty()) {
      req.Set("script_id", script_id);
    }
    std::string error;
    if (!WriteFramedJsonMessage(client_fd_, req, &error)) {
      std::move(done).Run(false, MakeIpcErrorResponse(request_id, error));
      return;
    }
    pending_[request_id] = std::move(done);
  }

  void SendInvestigatePage(base::Value::Dict payload, ResponseCallback done) {
    SendPayloadCommand("investigate_page", std::move(payload), std::move(done));
  }

  void SendPayloadCommand(const std::string& type,
                          base::Value::Dict payload,
                          ResponseCallback done) {
    if (client_fd_ < 0) {
      std::move(done).Run(false,
                          MakeIpcErrorResponse("", "Not connected to headless."));
      return;
    }
    const std::string request_id =
        base::Uuid::GenerateRandomV4().AsLowercaseString();
    base::Value::Dict req = MakeIpcRequest(type, request_id);
    for (auto it : payload) {
      req.Set(it.first, it.second.Clone());
    }
    std::string error;
    if (!WriteFramedJsonMessage(client_fd_, req, &error)) {
      std::move(done).Run(false, MakeIpcErrorResponse(request_id, error));
      return;
    }
    pending_[request_id] = std::move(done);
  }

  raw_ptr<Profile> profile_ = nullptr;
  raw_ptr<HeadlessListenerController> owner_ = nullptr;
  base::FilePath socket_path_;
  base::Process child_;
  int client_fd_ = -1;
  int connect_attempts_ = 0;
  bool launch_in_progress_ = false;
  TriggerCallback trigger_callback_;
  std::vector<base::OnceCallback<void(bool, std::string)>> ready_waiters_;
  std::map<std::string, ResponseCallback> pending_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> client_watcher_;
  base::WeakPtrFactory<Impl> weak_factory_{this};
};

#elif BUILDFLAG(IS_WIN)

class HeadlessListenerController::Impl {
 public:
  explicit Impl(Profile* profile) : profile_(profile) {}
  void SetOwner(HeadlessListenerController* owner) { owner_ = owner; }

  ~Impl() {
    Disconnect();
    if (child_.IsValid()) {
      child_.Terminate(0, /*wait=*/false);
      child_.Close();
    }
  }

  void SetTriggerCallback(TriggerCallback callback) {
    trigger_callback_ = std::move(callback);
  }

  void EnsureReady(base::OnceCallback<void(bool, std::string)> done) {
    if (connected_) {
      std::move(done).Run(true, std::string());
      return;
    }
    ready_waiters_.push_back(std::move(done));
    if (launch_in_progress_) {
      return;
    }
    launch_in_progress_ = true;
    socket_path_ = DefaultHeadlessControlSocketPath();
    if (socket_path_.empty()) {
      FinishReady(false, "No named-pipe path.");
      return;
    }
    if (child_.IsValid()) {
      connect_attempts_ = 0;
      TryConnect();
      return;
    }
    const base::FilePath browser =
        base::CommandLine::ForCurrentProcess()->GetProgram();
    const base::FilePath user_data = SharedHeadlessUserDataDir();
    const base::FilePath scripts_dir = ScriptStore::ScriptsDir(profile_);
    const base::FilePath headed_profile =
        profile_ ? profile_->GetPath() : base::FilePath();
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE,
        {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&LaunchHeadlessChildBlocking, browser, socket_path_,
                       user_data, scripts_dir, headed_profile,
                       ComputeHeadlessLaunchSettingsOnUi()),
        base::BindOnce(&Impl::OnChildLaunchFinished,
                       weak_factory_.GetWeakPtr()));
  }

  void StartListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("start_listener", script_id, std::move(done));
  }
  void StopListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("stop_listener", script_id, std::move(done));
  }
  void ListActive(ResponseCallback done) {
    SendCommand("list_active", std::string(), std::move(done));
  }
  void Warm(ResponseCallback done) {
    SendCommand("warm", std::string(), std::move(done));
  }
  void ClearPendingTriggers(ResponseCallback done) {
    SendCommand("clear_pending_triggers", std::string(), std::move(done));
  }
  void RefreshListener(const std::string& script_id, ResponseCallback done) {
    SendCommand("refresh", script_id, std::move(done));
  }
  void CaptureScreenshot(const std::string& script_id, ResponseCallback done) {
    SendCommand("capture_screenshot", script_id, std::move(done));
  }

  void InvestigatePage(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("investigate_page", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void ExecuteActions(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("execute_actions", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void RunScript(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("run_script", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

  void ResumeFromStep(base::Value::Dict payload, ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, base::Value::Dict payload,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            base::Value::Dict response;
            response.Set("error", error.empty()
                                     ? "Headless control channel not ready."
                                     : error);
            std::move(done).Run(false, std::move(response));
            return;
          }
          self->SendPayloadCommand("resume_from_step", std::move(payload),
                                   std::move(done));
        },
        weak_factory_.GetWeakPtr(), std::move(payload), std::move(done)));
  }

 private:
  void OnChildLaunchFinished(LaunchChildResult result) {
    if (!result.ok) {
      FinishReady(false, result.error.empty()
                             ? "Failed to launch headless Chromium."
                             : result.error);
      return;
    }
    child_ = std::move(result.process);
    connect_attempts_ = 0;
    TryConnect();
  }

  void EnsureRunners() {
    if (read_runner_) {
      return;
    }
    // Reads block until the next message, so they get a sequence of their
    // own; writes and connection attempts share another.
    read_runner_ = base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN});
    write_runner_ = base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN});
    ui_runner_ = base::SequencedTaskRunner::GetCurrentDefault();
  }

  void TryConnect() {
    constexpr int kMaxAttempts = 180;
    if (connect_attempts_++ >= kMaxAttempts) {
      FinishReady(false, "Timed out waiting for headless named pipe.");
      return;
    }
    EnsureRunners();
    write_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&Impl::TryConnectBlocking, socket_path_,
                       child_.IsValid() ? child_.Pid() : base::kNullProcessId,
                       ui_runner_, read_runner_, weak_factory_.GetWeakPtr()));
  }

  // Runs on write_runner_. Static: touches no Impl state off the UI thread.
  static void TryConnectBlocking(
      base::FilePath socket_path,
      base::ProcessId expected_server_pid,
      scoped_refptr<base::SequencedTaskRunner> ui_runner,
      scoped_refptr<base::SequencedTaskRunner> read_runner,
      base::WeakPtr<Impl> ui_self) {
    const std::wstring name = socket_path.value();
    // SECURITY_IDENTIFICATION: the agent may check who we are, not act as us.
    HANDLE pipe = CreateFileW(
        name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_PIPE_BUSY) {
        WaitNamedPipeW(name.c_str(), 250);
      }
      ui_runner->PostTask(FROM_HERE,
                          base::BindOnce(&Impl::ScheduleReconnect, ui_self));
      return;
    }
    // Only talk to the headless child we launched.
    ULONG server_pid = 0;
    if (expected_server_pid != base::kNullProcessId &&
        (!GetNamedPipeServerProcessId(pipe, &server_pid) ||
         static_cast<base::ProcessId>(server_pid) != expected_server_pid)) {
      LOG(WARNING) << "[HeadlessController] Pipe served by pid=" << server_pid
                   << ", expected " << expected_server_pid << "; retrying.";
      CloseHandle(pipe);
      ui_runner->PostTask(FROM_HERE,
                          base::BindOnce(&Impl::ScheduleReconnect, ui_self));
      return;
    }
    auto conn = base::MakeRefCounted<PipeConnection>(pipe);
    ui_runner->PostTask(FROM_HERE,
                        base::BindOnce(&Impl::OnPipeConnected, ui_self, conn));
    read_runner->PostTask(FROM_HERE,
                          base::BindOnce(&Impl::ReadLoopBlocking, conn,
                                         ui_runner, ui_self));
  }

  void OnPipeConnected(scoped_refptr<PipeConnection> conn) {
    conn_ = std::move(conn);
    connected_ = true;
    SendCommand(
        "warm", std::string(),
        base::BindOnce(
            [](base::WeakPtr<Impl> self, bool ok, base::Value::Dict) {
              if (!self) {
                return;
              }
              self->FinishReady(ok, ok ? std::string()
                                       : "Headless warm handshake failed.");
            },
            weak_factory_.GetWeakPtr()));
  }

  void ScheduleReconnect() {
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&Impl::TryConnect, weak_factory_.GetWeakPtr()),
        base::Milliseconds(250));
  }

  void FinishReady(bool ok, std::string error) {
    launch_in_progress_ = false;
    std::vector<base::OnceCallback<void(bool, std::string)>> waiters;
    waiters.swap(ready_waiters_);
    for (auto& waiter : waiters) {
      std::move(waiter).Run(ok, error);
    }
  }

  void Disconnect() {
    connected_ = false;
    if (conn_) {
      // Wakes the blocked reader; the handle closes once it lets go.
      conn_->Close();
      conn_.reset();
    }
  }

  // Runs on read_runner_ until the connection fails or is closed.
  static void ReadLoopBlocking(
      scoped_refptr<PipeConnection> conn,
      scoped_refptr<base::SequencedTaskRunner> ui_runner,
      base::WeakPtr<Impl> ui_self) {
    while (true) {
      std::string error;
      std::optional<base::Value::Dict> msg = conn->Read(&error);
      if (!msg) {
        ui_runner->PostTask(FROM_HERE,
                            base::BindOnce(&Impl::OnReadFailed, ui_self, conn,
                                           std::move(error)));
        return;
      }
      ui_runner->PostTask(
          FROM_HERE, base::BindOnce(&Impl::OnMessage, ui_self, std::move(*msg)));
    }
  }

  void OnReadFailed(scoped_refptr<PipeConnection> conn, std::string error) {
    if (conn != conn_) {
      return;  // An older connection we already dropped.
    }
    LOG(WARNING) << "[HeadlessController] named-pipe read failed: " << error;
    Disconnect();
    for (auto& [id, cb] : pending_) {
      std::move(cb).Run(false, MakeIpcErrorResponse(id, error));
    }
    pending_.clear();
  }

  void OnMessage(base::Value::Dict msg) {
    const std::string type =
        msg.FindString("type") ? *msg.FindString("type") : std::string();
    if (type == "trigger" ||
        (msg.FindString("action") &&
         *msg.FindString("action") == "trigger")) {
      if (trigger_callback_) {
        trigger_callback_.Run(std::move(msg));
      }
      return;
    }
    const std::string request_id = msg.FindString("request_id")
                                       ? *msg.FindString("request_id")
                                       : std::string();
    auto it = pending_.find(request_id);
    if (it == pending_.end()) {
      return;
    }
    ResponseCallback cb = std::move(it->second);
    pending_.erase(it);
    const bool ok = msg.FindBool("ok").value_or(false);
    std::move(cb).Run(ok, std::move(msg));
  }

  void SendCommand(const std::string& type,
                   const std::string& script_id,
                   ResponseCallback done) {
    EnsureReady(base::BindOnce(
        [](base::WeakPtr<Impl> self, std::string type, std::string script_id,
           ResponseCallback done, bool ok, std::string error) {
          if (!self) {
            return;
          }
          if (!ok) {
            std::move(done).Run(false, MakeIpcErrorResponse("", error));
            return;
          }
          self->SendCommandReady(type, script_id, std::move(done));
        },
        weak_factory_.GetWeakPtr(), type, script_id, std::move(done)));
  }

  void SendCommandReady(const std::string& type,
                        const std::string& script_id,
                        ResponseCallback done) {
    const std::string request_id =
        base::Uuid::GenerateRandomV4().AsLowercaseString();
    base::Value::Dict req = MakeIpcRequest(type, request_id);
    if (!script_id.empty()) {
      req.Set("script_id", script_id);
    }
    pending_[request_id] = std::move(done);
    WriteAsync(std::move(req));
  }

  void SendInvestigatePage(base::Value::Dict payload, ResponseCallback done) {
    SendPayloadCommand("investigate_page", std::move(payload), std::move(done));
  }

  void SendPayloadCommand(const std::string& type,
                          base::Value::Dict payload,
                          ResponseCallback done) {
    const std::string request_id =
        base::Uuid::GenerateRandomV4().AsLowercaseString();
    base::Value::Dict req = MakeIpcRequest(type, request_id);
    for (auto it : payload) {
      req.Set(it.first, it.second.Clone());
    }
    pending_[request_id] = std::move(done);
    WriteAsync(std::move(req));
  }

  void WriteAsync(base::Value::Dict msg) {
    if (!conn_ || !write_runner_) {
      // Not connected: fail the request now instead of leaving it pending.
      const std::string* id = msg.FindString("request_id");
      if (id) {
        auto it = pending_.find(*id);
        if (it != pending_.end()) {
          ResponseCallback cb = std::move(it->second);
          pending_.erase(it);
          std::move(cb).Run(false, MakeIpcErrorResponse(
                                       *id, "Headless control channel closed."));
        }
      }
      return;
    }
    write_runner_->PostTask(
        FROM_HERE, base::BindOnce(&Impl::WriteBlocking, conn_, std::move(msg)));
  }

  // Runs on write_runner_.
  static void WriteBlocking(scoped_refptr<PipeConnection> conn,
                            base::Value::Dict msg) {
    std::string error;
    if (!conn->Write(msg, &error)) {
      // The reader sees the same failure and fails pending requests.
      LOG(WARNING) << "[HeadlessController] named-pipe write failed: " << error;
    }
  }

  raw_ptr<Profile> profile_ = nullptr;
  raw_ptr<HeadlessListenerController> owner_ = nullptr;
  base::FilePath socket_path_;
  base::Process child_;
  scoped_refptr<PipeConnection> conn_;
  scoped_refptr<base::SequencedTaskRunner> read_runner_;
  scoped_refptr<base::SequencedTaskRunner> write_runner_;
  scoped_refptr<base::SequencedTaskRunner> ui_runner_;
  int connect_attempts_ = 0;
  bool launch_in_progress_ = false;
  bool connected_ = false;
  TriggerCallback trigger_callback_;
  std::vector<base::OnceCallback<void(bool, std::string)>> ready_waiters_;
  std::map<std::string, ResponseCallback> pending_;
  base::WeakPtrFactory<Impl> weak_factory_{this};
};

#else  // !POSIX && !WIN

class HeadlessListenerController::Impl {
 public:
  explicit Impl(Profile* profile) : profile_(profile) {}
  void SetOwner(HeadlessListenerController* owner) { owner_ = owner; }
  void SetTriggerCallback(TriggerCallback callback) {
    trigger_callback_ = std::move(callback);
  }
  void EnsureReady(base::OnceCallback<void(bool, std::string)> done) {
    std::move(done).Run(false, "Headless control channel is unsupported.");
  }
  void StartListener(const std::string&, ResponseCallback done) {
    base::Value::Dict response;
    response.Set("error", "Headless listeners are unsupported.");
    std::move(done).Run(false, std::move(response));
  }
  void StopListener(const std::string&, ResponseCallback done) {
    std::move(done).Run(true, base::Value::Dict());
  }
  void ListActive(ResponseCallback done) {
    base::Value::Dict response;
    response.Set("listeners", base::Value::List());
    std::move(done).Run(true, std::move(response));
  }
  void Warm(ResponseCallback done) {
    std::move(done).Run(false, base::Value::Dict());
  }
  void ClearPendingTriggers(ResponseCallback done) {
    std::move(done).Run(true, base::Value::Dict());
  }
  void InvestigatePage(base::Value::Dict, ResponseCallback done) {
    base::Value::Dict response;
    response.Set("error", "Headless investigate_page is unsupported.");
    std::move(done).Run(false, std::move(response));
  }
  void ExecuteActions(base::Value::Dict, ResponseCallback done) {
    base::Value::Dict response;
    response.Set("error", "Headless execute_actions is unsupported.");
    std::move(done).Run(false, std::move(response));
  }
  void RunScript(base::Value::Dict, ResponseCallback done) {
    base::Value::Dict response;
    response.Set("error", "Headless run_script is unsupported.");
    std::move(done).Run(false, std::move(response));
  }
  void ResumeFromStep(base::Value::Dict, ResponseCallback done) {
    base::Value::Dict response;
    response.Set("error", "Headless resume_from_step is unsupported.");
    std::move(done).Run(false, std::move(response));
  }
  void RefreshListener(const std::string&, ResponseCallback done) {
    std::move(done).Run(false, base::Value::Dict());
  }
  void CaptureScreenshot(const std::string&, ResponseCallback done) {
    std::move(done).Run(false, base::Value::Dict());
  }

 private:
  raw_ptr<Profile> profile_ = nullptr;
  raw_ptr<HeadlessListenerController> owner_ = nullptr;
  TriggerCallback trigger_callback_;
};

#endif  // BUILDFLAG(IS_POSIX) || BUILDFLAG(IS_WIN)

HeadlessListenerController* HeadlessListenerController::GetForProfile(
    Profile* profile) {
  if (!profile) {
    return nullptr;
  }
  auto& map = ControllersByProfile();
  auto it = map.find(profile);
  if (it != map.end()) {
    return it->second;
  }
  // Lazily created by callers that own unique_ptr; GetForProfile only looks up.
  return nullptr;
}

HeadlessListenerController::HeadlessListenerController(Profile* profile)
    : impl_(std::make_unique<Impl>(profile)) {
  impl_->SetOwner(this);
  ControllersByProfile()[profile] = this;
}

HeadlessListenerController::~HeadlessListenerController() {
  for (auto it = ControllersByProfile().begin();
       it != ControllersByProfile().end();) {
    if (it->second == this) {
      it = ControllersByProfile().erase(it);
    } else {
      ++it;
    }
  }
}

void HeadlessListenerController::SetTriggerCallback(TriggerCallback callback) {
  impl_->SetTriggerCallback(std::move(callback));
}

void HeadlessListenerController::EnsureReady(
    base::OnceCallback<void(bool ok, std::string error)> done) {
  impl_->EnsureReady(std::move(done));
}

void HeadlessListenerController::StartListener(const std::string& script_id,
                                               ResponseCallback done) {
  impl_->StartListener(script_id, std::move(done));
}

void HeadlessListenerController::StopListener(const std::string& script_id,
                                              ResponseCallback done) {
  impl_->StopListener(script_id, std::move(done));
}

void HeadlessListenerController::ListActive(ResponseCallback done) {
  impl_->ListActive(std::move(done));
}

void HeadlessListenerController::Warm(ResponseCallback done) {
  impl_->Warm(std::move(done));
}

void HeadlessListenerController::ClearPendingTriggers(ResponseCallback done) {
  impl_->ClearPendingTriggers(std::move(done));
}

void HeadlessListenerController::InvestigatePage(base::Value::Dict payload,
                                                 ResponseCallback done) {
  impl_->InvestigatePage(std::move(payload), std::move(done));
}

void HeadlessListenerController::ExecuteActions(base::Value::Dict payload,
                                                ResponseCallback done) {
  impl_->ExecuteActions(std::move(payload), std::move(done));
}

void HeadlessListenerController::RunScript(base::Value::Dict payload,
                                           ResponseCallback done) {
  impl_->RunScript(std::move(payload), std::move(done));
}

void HeadlessListenerController::ResumeFromStep(base::Value::Dict payload,
                                                ResponseCallback done) {
  impl_->ResumeFromStep(std::move(payload), std::move(done));
}

void HeadlessListenerController::RefreshListener(const std::string& script_id,
                                                 ResponseCallback done) {
  impl_->RefreshListener(script_id, std::move(done));
}

void HeadlessListenerController::CaptureScreenshot(const std::string& script_id,
                                                   ResponseCallback done) {
  impl_->CaptureScreenshot(script_id, std::move(done));
}

}  // namespace dashboard
