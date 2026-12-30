// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/headless_listener_ipc.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/numerics/safe_conversions.h"
#include "base/path_service.h"
#include "base/process/process_handle.h"
#include "base/strings/string_number_conversions.h"
#include "build/build_config.h"
#include "base/base_paths.h"

#if BUILDFLAG(IS_POSIX)
#include <unistd.h>

#include "base/posix/eintr_wrapper.h"
#endif

#if BUILDFLAG(IS_WIN)
#include <windows.h>
#endif

namespace dashboard {
namespace {

constexpr size_t kMaxIpcMessageBytes = 16 * 1024 * 1024;

bool WriteAll(int fd, base::span<const uint8_t> data, std::string* error) {
#if BUILDFLAG(IS_POSIX)
  size_t offset = 0;
  while (offset < data.size()) {
    base::span<const uint8_t> remaining = data.subspan(offset);
    const ssize_t n =
        HANDLE_EINTR(write(fd, remaining.data(), remaining.size()));
    if (n <= 0) {
      if (error) {
        *error = "Failed writing control-channel frame.";
      }
      return false;
    }
    offset += static_cast<size_t>(n);
  }
  return true;
#else
  if (error) {
    *error = "Headless control channel requires POSIX.";
  }
  return false;
#endif
}

bool ReadExact(int fd, base::span<uint8_t> data, std::string* error) {
#if BUILDFLAG(IS_POSIX)
  size_t offset = 0;
  while (offset < data.size()) {
    base::span<uint8_t> remaining = data.subspan(offset);
    const ssize_t n =
        HANDLE_EINTR(read(fd, remaining.data(), remaining.size()));
    if (n == 0) {
      if (error) {
        *error = "Control channel closed.";
      }
      return false;
    }
    if (n < 0) {
      if (error) {
        *error = "Failed reading control-channel frame.";
      }
      return false;
    }
    offset += static_cast<size_t>(n);
  }
  return true;
#else
  if (error) {
    *error = "Headless control channel requires POSIX.";
  }
  return false;
#endif
}

}  // namespace

base::FilePath DefaultHeadlessControlSocketPath() {
  if (const char* env = std::getenv(kHeadlessControlSocketEnv); env && *env) {
    return base::FilePath::FromUTF8Unsafe(env);
  }
#if BUILDFLAG(IS_WIN)
  // Named-pipe path used by the Windows headless controller/agent. The
  // headed browser's pid is part of the name so a headless child left over
  // from a crashed run can never answer for this one; the child is handed
  // the exact name through kHeadlessControlSocketEnv.
  return base::FilePath(
      L"\\\\.\\pipe\\SimulachromeHeadlessControl_" +
      base::NumberToWString(base::GetCurrentProcId()));
#else
  base::FilePath app_data;
  if (base::PathService::Get(
#if BUILDFLAG(IS_APPLE)
          base::DIR_APP_DATA
#else
          base::DIR_HOME
#endif
          ,
          &app_data) &&
      !app_data.empty()) {
    return app_data.AppendASCII("Simulachrome")
        .AppendASCII("Headless")
        .AppendASCII("control.sock");
  }
  return base::FilePath();
#endif
}

bool WriteFramedJsonMessage(int fd,
                            const base::Value::Dict& message,
                            std::string* error) {
  std::string json;
  if (!base::JSONWriter::Write(base::Value(message.Clone()), &json)) {
    if (error) {
      *error = "Failed to serialize control-channel JSON.";
    }
    return false;
  }
  if (json.size() > kMaxIpcMessageBytes ||
      json.size() > std::numeric_limits<uint32_t>::max()) {
    if (error) {
      *error = "Control-channel message too large.";
    }
    return false;
  }
  const uint32_t len = static_cast<uint32_t>(json.size());
  if (!WriteAll(fd, base::byte_span_from_ref(len), error)) {
    return false;
  }
  return WriteAll(fd, base::as_byte_span(json), error);
}

std::optional<base::Value::Dict> ReadFramedJsonMessage(int fd,
                                                       std::string* error) {
  uint32_t len = 0;
  if (!ReadExact(fd, base::byte_span_from_ref(len), error)) {
    return std::nullopt;
  }
  if (len == 0 || len > kMaxIpcMessageBytes) {
    if (error) {
      *error = "Invalid control-channel frame length.";
    }
    return std::nullopt;
  }
  std::string json;
  json.resize(len);
  if (!ReadExact(fd, base::as_writable_byte_span(json), error)) {
    return std::nullopt;
  }
  std::optional<base::Value> parsed =
      base::JSONReader::Read(json, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
  if (!parsed || !parsed->is_dict()) {
    if (error) {
      *error = "Control-channel payload is not a JSON object.";
    }
    return std::nullopt;
  }
  return std::move(parsed->GetDict());
}

#if BUILDFLAG(IS_WIN)
namespace {

// Runs one overlapped call and waits for it to finish, or for a cancel event.
// |start| issues the call with the OVERLAPPED and returns its BOOL. Returns a
// Win32 error code (ERROR_SUCCESS on success).
template <typename StartFn>
DWORD RunOverlapped(HANDLE handle,
                    HANDLE cancel,
                    HANDLE also_cancel,
                    StartFn start,
                    DWORD* bytes) {
  *bytes = 0;
  base::win::ScopedHandle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!done.is_valid()) {
    return GetLastError();
  }
  OVERLAPPED overlapped = {};
  overlapped.hEvent = done.get();
  if (!start(&overlapped)) {
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
      return err;
    }
    HANDLE waits[3] = {done.get(), cancel, also_cancel};
    const DWORD count = also_cancel ? 3 : 2;
    const DWORD which = WaitForMultipleObjects(count, waits, FALSE, INFINITE);
    if (which != WAIT_OBJECT_0) {
      CancelIoEx(handle, &overlapped);
    }
  }
  // Waits for the call (or its cancellation) to complete either way, so the
  // OVERLAPPED is never left in use.
  if (!GetOverlappedResult(handle, &overlapped, bytes, TRUE)) {
    return GetLastError();
  }
  return ERROR_SUCCESS;
}

}  // namespace

PipeCancelToken::PipeCancelToken()
    : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
PipeCancelToken::~PipeCancelToken() = default;

void PipeCancelToken::Signal() {
  if (event_.is_valid()) {
    SetEvent(event_.get());
  }
}

bool PipeCancelToken::IsSignaled() const {
  return !event_.is_valid() ||
         WaitForSingleObject(event_.get(), 0) == WAIT_OBJECT_0;
}

PipeConnection::PipeConnection(HANDLE overlapped_pipe,
                               scoped_refptr<PipeCancelToken> also_cancel)
    : handle_(overlapped_pipe),
      cancel_(base::MakeRefCounted<PipeCancelToken>()),
      also_cancel_(std::move(also_cancel)) {}

PipeConnection::~PipeConnection() = default;

void PipeConnection::Close() {
  cancel_->Signal();
}

bool PipeConnection::is_closed() const {
  return cancel_->IsSignaled() || (also_cancel_ && also_cancel_->IsSignaled());
}

bool PipeConnection::WaitForClient(std::string* error) {
  if (!handle_.is_valid() || is_closed()) {
    if (error) {
      *error = "Control channel closed.";
    }
    return false;
  }
  DWORD unused = 0;
  const DWORD err = RunOverlapped(
      handle_.get(), cancel_->event(),
      also_cancel_ ? also_cancel_->event() : nullptr,
      [&](OVERLAPPED* ov) { return ConnectNamedPipe(handle_.get(), ov); },
      &unused);
  // A client that connected between CreateNamedPipe and ConnectNamedPipe.
  if (err == ERROR_SUCCESS || err == ERROR_PIPE_CONNECTED) {
    return !is_closed();
  }
  if (error) {
    *error = "Waiting for control-channel client failed (" +
             base::NumberToString(err) + ").";
  }
  return false;
}

bool PipeConnection::Transfer(bool write,
                              void* data,
                              size_t size,
                              std::string* error) {
  uint8_t* bytes_ptr = static_cast<uint8_t*>(data);
  size_t offset = 0;
  while (offset < size) {
    if (is_closed()) {
      if (error) {
        *error = "Control channel closed.";
      }
      return false;
    }
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(size - offset, std::numeric_limits<DWORD>::max()));
    uint8_t* at = bytes_ptr + offset;
    DWORD done = 0;
    const DWORD err = RunOverlapped(
        handle_.get(), cancel_->event(),
        also_cancel_ ? also_cancel_->event() : nullptr,
        [&](OVERLAPPED* ov) {
          return write ? WriteFile(handle_.get(), at, chunk, nullptr, ov)
                       : ReadFile(handle_.get(), at, chunk, nullptr, ov);
        },
        &done);
    if (err != ERROR_SUCCESS || done == 0) {
      if (error) {
        *error = (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED ||
                  (err == ERROR_SUCCESS && done == 0))
                     ? "Control channel closed."
                     : std::string(write ? "Failed writing"
                                         : "Failed reading") +
                           " control-channel frame (" +
                           base::NumberToString(err) + ").";
      }
      return false;
    }
    offset += done;
  }
  return true;
}

bool PipeConnection::Write(const base::Value::Dict& message,
                           std::string* error) {
  std::string json;
  if (!base::JSONWriter::Write(base::Value(message.Clone()), &json)) {
    if (error) {
      *error = "Failed to serialize control-channel JSON.";
    }
    return false;
  }
  if (json.size() > kMaxIpcMessageBytes) {
    if (error) {
      *error = "Control-channel message too large.";
    }
    return false;
  }
  // One buffer, one write: a frame is never split by another writer.
  uint32_t len = static_cast<uint32_t>(json.size());
  std::string frame(sizeof(len), '\0');
  memcpy(frame.data(), &len, sizeof(len));
  frame += json;
  return Transfer(/*write=*/true, frame.data(), frame.size(), error);
}

std::optional<base::Value::Dict> PipeConnection::Read(std::string* error) {
  uint32_t len = 0;
  if (!Transfer(/*write=*/false, &len, sizeof(len), error)) {
    return std::nullopt;
  }
  if (len == 0 || len > kMaxIpcMessageBytes) {
    if (error) {
      *error = "Invalid control-channel frame length.";
    }
    return std::nullopt;
  }
  std::string json(len, '\0');
  if (!Transfer(/*write=*/false, json.data(), json.size(), error)) {
    return std::nullopt;
  }
  std::optional<base::Value> parsed =
      base::JSONReader::Read(json, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
  if (!parsed || !parsed->is_dict()) {
    if (error) {
      *error = "Control-channel payload is not a JSON object.";
    }
    return std::nullopt;
  }
  return std::move(parsed->GetDict());
}
#endif  // BUILDFLAG(IS_WIN)

base::Value::Dict MakeIpcRequest(std::string_view type,
                                 std::string_view request_id) {
  base::Value::Dict msg;
  msg.Set("type", type);
  if (!request_id.empty()) {
    msg.Set("request_id", request_id);
  }
  return msg;
}

base::Value::Dict MakeIpcOkResponse(std::string_view request_id,
                                    base::Value::Dict payload) {
  base::Value::Dict msg = std::move(payload);
  msg.Set("ok", true);
  if (!request_id.empty()) {
    msg.Set("request_id", request_id);
  }
  return msg;
}

base::Value::Dict MakeIpcErrorResponse(std::string_view request_id,
                                       std::string_view error) {
  base::Value::Dict msg;
  msg.Set("ok", false);
  msg.Set("error", error);
  if (!request_id.empty()) {
    msg.Set("request_id", request_id);
  }
  return msg;
}

}  // namespace dashboard
