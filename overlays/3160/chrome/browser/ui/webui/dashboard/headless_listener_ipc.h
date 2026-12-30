// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_HEADLESS_LISTENER_IPC_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_HEADLESS_LISTENER_IPC_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "base/files/file_path.h"
#include "base/values.h"
#include "build/build_config.h"

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include "base/memory/ref_counted.h"
#include "base/win/scoped_handle.h"
#endif

namespace dashboard {

// Env var: absolute path of the Unix domain control socket shared by the
// headed controller and the --headless-listener agent process.
//
// Transport notes:
// - This is NOT Mojo between headed and headless (separate browser processes).
// - This is NOT a Chrome Native Messaging Host (.json host manifest).
// - Framing matches native-messaging style (uint32 LE length + JSON UTF-8) on a
//   local IPC socket (Unix domain today; Windows named pipe planned).
inline constexpr char kHeadlessControlSocketEnv[] =
    "SIMULACHROME_HEADLESS_CONTROL_SOCKET";

// Default socket under ~/Library/Application Support/Simulachrome/Headless/.
base::FilePath DefaultHeadlessControlSocketPath();

// Length-prefixed (uint32 LE) JSON framing. Used on the headed↔headless
// control channel.
bool WriteFramedJsonMessage(int fd, const base::Value::Dict& message,
                            std::string* error);
std::optional<base::Value::Dict> ReadFramedJsonMessage(int fd,
                                                       std::string* error);

#if BUILDFLAG(IS_WIN)
// A manual-reset event any thread can signal to end pipe waits that watch it.
class PipeCancelToken : public base::RefCountedThreadSafe<PipeCancelToken> {
 public:
  PipeCancelToken();
  PipeCancelToken(const PipeCancelToken&) = delete;
  PipeCancelToken& operator=(const PipeCancelToken&) = delete;

  void Signal();
  bool IsSignaled() const;
  HANDLE event() const { return event_.get(); }

 private:
  friend class base::RefCountedThreadSafe<PipeCancelToken>;
  ~PipeCancelToken();

  base::win::ScopedHandle event_;
};

// One end of the Windows control pipe, opened with FILE_FLAG_OVERLAPPED.
// Synchronous pipe handles serialize every call, so a read waiting for the
// next message would hold up every write; with overlapped I/O, reads and
// writes run on separate sequences without blocking each other.
//
// Ref-counted: blocking read/write tasks hold a reference, so the handle
// stays valid until the last of them returns. Close() from any thread wakes
// them up; the handle is closed when the last reference goes away.
class PipeConnection : public base::RefCountedThreadSafe<PipeConnection> {
 public:
  // Takes ownership of |overlapped_pipe|. |also_cancel|, if set, ends waits
  // too (a server's shutdown token).
  explicit PipeConnection(HANDLE overlapped_pipe,
                          scoped_refptr<PipeCancelToken> also_cancel = nullptr);
  PipeConnection(const PipeConnection&) = delete;
  PipeConnection& operator=(const PipeConnection&) = delete;

  // Server end: blocks until a client connects. False if closed or failed.
  bool WaitForClient(std::string* error);
  // Blocking; call each from its own sequence (one reader, one writer).
  bool Write(const base::Value::Dict& message, std::string* error);
  std::optional<base::Value::Dict> Read(std::string* error);

  // Any thread. Pending and later Read/Write/WaitForClient calls fail.
  void Close();
  bool is_closed() const;
  HANDLE handle() const { return handle_.get(); }

 private:
  friend class base::RefCountedThreadSafe<PipeConnection>;
  ~PipeConnection();

  bool Transfer(bool write, void* data, size_t size, std::string* error);

  base::win::ScopedHandle handle_;
  scoped_refptr<PipeCancelToken> cancel_;
  scoped_refptr<PipeCancelToken> also_cancel_;
};
#endif

// Helpers for building common envelope fields.
base::Value::Dict MakeIpcRequest(std::string_view type,
                                 std::string_view request_id = {});
base::Value::Dict MakeIpcOkResponse(std::string_view request_id,
                                    base::Value::Dict payload = {});
base::Value::Dict MakeIpcErrorResponse(std::string_view request_id,
                                       std::string_view error);

}  // namespace dashboard

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_HEADLESS_LISTENER_IPC_H_
