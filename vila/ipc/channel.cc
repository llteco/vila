/*
 * Copyright (C) 2026 The VILA Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
/****************************************
 * Description: Local IPC channel: a named pipe on Windows, a Unix domain
 * socket elsewhere, carrying length-prefixed frames.
 ****************************************/
#include "vila/ipc/channel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "vila/status/status.h"
#include "vila/status/statusor.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <system_error>
#endif

namespace vila::ipc {

#ifdef _WIN32
using Handle = HANDLE;
/// What a pipe holds, each way, before a write waits for the other end.
constexpr DWORD kPipeBuffer = 64U << 10U;
#else
using Handle = int;
/// Only the owner may talk through the socket file.
constexpr mode_t kSocketMode = 0600;
#endif

/// The handle the OS gives for none. A function rather than a global: on
/// Windows a handle is a pointer, and a global pointer wants protecting.
static Handle InvalidHandle() {
#ifdef _WIN32
  return INVALID_HANDLE_VALUE;
#else
  return -1;
#endif
}

/// How often `Connect` tries again while the endpoint does not answer.
constexpr auto kRetryInterval = std::chrono::milliseconds(10);

/// The most one read or write call moves.
constexpr std::size_t kChunk = 1U << 30U;

/// The size of a frame's length prefix.
constexpr std::size_t kPrefixSize = 4;

/// The OS error `code`, as a status.
static Status SystemError(std::string_view what, int code) {
#ifdef _WIN32
  return InternalError("{} failed with error {}", what, code);
#else
  return InternalError(
      "{} failed: {}", what, std::generic_category().message(code)
  );
#endif
}

/// Give `handle` back to the OS.
static void Release(Handle handle) {
#ifdef _WIN32
  CloseHandle(handle);
#else
  ::close(handle);
#endif
}

#ifdef _WIN32
/// `text` as the wide string the Windows API takes.
static std::wstring Widen(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const auto kSize = MultiByteToWideChar(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0
  );
  std::wstring wide(static_cast<std::size_t>(kSize), L'\0');
  MultiByteToWideChar(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), kSize
  );
  return wide;
}
#endif

/// Open the client end of `endpoint` into `handle`. `wait_time_out` when the
/// serving end is not there, or has no instance free: worth trying again.
static Status TryOpen(const std::string& endpoint, Handle* handle) {
#ifdef _WIN32
  std::wstring wide = Widen(endpoint);
  Handle opened = CreateFileW(
      wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
      nullptr
  );
  if (opened != InvalidHandle()) {
    *handle = opened;
    return Success();
  }
  const auto kCode = static_cast<int>(GetLastError());
  if (kCode == ERROR_PIPE_BUSY || kCode == ERROR_FILE_NOT_FOUND) {
    return WaitTimeout("{} has no free instance (error {})", endpoint, kCode);
  }
  return SystemError("CreateFileW", kCode);
#else
  Handle opened = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (opened < 0) {
    return SystemError("socket", errno);
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, endpoint.c_str(), endpoint.size());
  if (::connect(
          opened, reinterpret_cast<sockaddr*>(&address), sizeof(address)
      ) != 0) {
    const auto kCode = errno;
    ::close(opened);
    if (kCode == ENOENT || kCode == ECONNREFUSED) {
      return WaitTimeout("{} refused the connection", endpoint);
    }
    return SystemError("connect", kCode);
  }
  *handle = opened;
  return Success();
#endif
}

/// Read `size` bytes into `data`.
/// @return false when the peer closed the channel before the first byte; an
///         error when it closed inside those bytes, or the read failed.
static StatusOr<bool> ReadExact(
    Handle handle, std::uint8_t* data, std::size_t size
) {
  std::size_t got = 0;
  while (got < size) {
    const std::size_t kWanted = std::min(size - got, kChunk);
#ifdef _WIN32
    DWORD count = 0;
    if (!ReadFile(
            handle, data + got, static_cast<DWORD>(kWanted), &count, nullptr
        )) {
      const auto kCode = static_cast<int>(GetLastError());
      // Any other failure is one; the peer being gone reads as no bytes.
      if (kCode != ERROR_BROKEN_PIPE && kCode != ERROR_NO_DATA) {
        return SystemError("ReadFile", kCode);
      }
      count = 0;
    }
#else
    ssize_t count = ::read(handle, data + got, kWanted);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return SystemError("read", errno);
    }
#endif
    if (count == 0) {
      break;
    }
    got += static_cast<std::size_t>(count);
  }
  if (got == size) {
    return true;
  }
  if (got == 0) {
    return false;
  }
  return InternalError("the peer closed the channel inside a frame");
}

/// Write `size` bytes of `data`.
static Status WriteAll(
    Handle handle, const std::uint8_t* data, std::size_t size
) {
  std::size_t sent = 0;
  while (sent < size) {
    const std::size_t kChunkSize = std::min(size - sent, kChunk);
#ifdef _WIN32
    DWORD count = 0;
    if (!WriteFile(
            handle, data + sent, static_cast<DWORD>(kChunkSize), &count, nullptr
        )) {
      return SystemError("WriteFile", static_cast<int>(GetLastError()));
    }
#else
    ssize_t count = ::write(handle, data + sent, kChunkSize);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return SystemError("write", errno);
    }
#endif
    if (count == 0) {
      return InternalError("the channel took no bytes");
    }
    sent += static_cast<std::size_t>(count);
  }
  return Success();
}

/// `value` as the little-endian length prefix, into the first `kPrefixSize`
/// bytes of `out`.
static void PutLength(std::uint32_t value, std::uint8_t* out) {
  for (std::size_t i = 0; i < kPrefixSize; i++) {
    out[i] = static_cast<std::uint8_t>(value >> (8 * i));
  }
}

/// The frame size in the length prefix `bytes`: it counts the kind byte, so
/// a frame is never shorter than 1, nor longer than `max_frame`.
static StatusOr<std::size_t> FrameSize(
    const std::uint8_t* bytes, std::size_t max_frame
) {
  std::uint32_t length = 0;
  for (std::size_t i = 0; i < kPrefixSize; i++) {
    length |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
  }
  if (length == 0 || length > max_frame) {
    return InvalidArguments(
        "frame length {} is out of range (1..{})", length, max_frame
    );
  }
  return static_cast<std::size_t>(length);
}

/// Write one frame: the head, then `size` bytes of `payload` of `kind`.
static Status SendParts(
    Handle handle,
    std::uint8_t kind,
    const std::uint8_t* payload,
    std::size_t size
) {
  const std::size_t kLength = size + 1;
  if (kLength > std::numeric_limits<std::uint32_t>::max()) {
    return InvalidArguments("frame of {} bytes is too large", kLength);
  }
  // The payload is written from where it is; only the head is staged.
  std::array<std::uint8_t, kPrefixSize + 1> head{};
  PutLength(static_cast<std::uint32_t>(kLength), head.data());
  head[kPrefixSize] = kind;
  if (Status sent = WriteAll(handle, head.data(), head.size()); !sent.Ok()) {
    return sent;
  }
  return WriteAll(handle, payload, size);
}

#ifdef _WIN32
/// Create the pipe instance that waits for the next client of `endpoint`,
/// into `instance`. The first instance of a pipe is refused while another
/// listener serves it.
static Status CreateInstance(
    const std::string& endpoint, bool first, Handle* instance
) {
  std::wstring wide = Widen(endpoint);
  const auto kFlag = first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0;
  Handle created = CreateNamedPipeW(
      wide.c_str(), PIPE_ACCESS_DUPLEX | kFlag,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
          PIPE_REJECT_REMOTE_CLIENTS,
      PIPE_UNLIMITED_INSTANCES, kPipeBuffer, kPipeBuffer, 0, nullptr
  );
  if (created == InvalidHandle()) {
    const auto kCode = static_cast<int>(GetLastError());
    if (kCode == ERROR_ACCESS_DENIED) {
      return InvalidCall("{} is served by another listener", endpoint);
    }
    return SystemError("CreateNamedPipeW", kCode);
  }
  *instance = created;
  return Success();
}

/// Make sure a pipe instance waits for the next client of `endpoint`.
static Status AwaitNext(
    const std::string& endpoint, bool* first, Handle* pending
) {
  if (*pending != InvalidHandle()) return Success();
  if (Status created = CreateInstance(endpoint, *first, pending);
      !created.Ok()) {
    return created;
  }
  *first = false;
  return Success();
}
#endif

struct Channel::Impl {
  Handle handle = InvalidHandle();
  std::string endpoint;
};

struct Listener::Impl {
  std::string endpoint;
#ifdef _WIN32
  /// The pipe instance waiting for a client.
  Handle pending = InvalidHandle();
  /// Until an instance exists, creating one fails should another listener
  /// serve the pipe.
  bool first = true;
#else
  Handle handle = InvalidHandle();
#endif
};

std::vector<std::uint8_t> EncodeFrame(const Frame& frame) {
  const std::size_t kLength = frame.payload.size() + 1;
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kLength + kPrefixSize);
  std::array<std::uint8_t, kPrefixSize> prefix{};
  PutLength(static_cast<std::uint32_t>(kLength), prefix.data());
  bytes.insert(bytes.end(), prefix.begin(), prefix.end());
  bytes.push_back(frame.kind);
  bytes.insert(bytes.end(), frame.payload.begin(), frame.payload.end());
  return bytes;
}

StatusOr<Frame> DecodeFrame(
    const std::uint8_t* data, std::size_t size, std::size_t max_frame
) {
  if (size < kPrefixSize) {
    return InvalidArguments("frame of {} bytes has no length prefix", size);
  }
  StatusOr<std::size_t> length = FrameSize(data, max_frame);
  if (!length.Ok()) {
    return length.status();
  }
  const std::size_t kWhole = kPrefixSize + length.ValueOrDie();
  if (size != kWhole) {
    return InvalidArguments(
        "the length prefix says {} bytes, the frame has {}", kWhole, size
    );
  }
  Frame frame;
  frame.kind = data[kPrefixSize];
  frame.payload.assign(data + kPrefixSize + 1, data + size);
  return frame;
}

Channel::Channel() = default;

Channel::Channel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Channel::Channel(Channel&& other) noexcept : impl_(std::move(other.impl_)) {}

Channel& Channel::operator=(Channel&& other) noexcept {
  impl_ = std::move(other.impl_);
  return *this;
}

Channel::~Channel() { Close(); }

StatusOr<Channel> Channel::Connect(
    std::string_view endpoint, std::chrono::milliseconds timeout
) {
  auto impl = std::make_unique<Impl>();
  impl->endpoint = endpoint;
#ifndef _WIN32
  if (impl->endpoint.size() >= sizeof(sockaddr_un::sun_path)) {
    return InvalidArguments("endpoint path is too long: {}", endpoint);
  }
#endif
  const auto kDeadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    Status opened = TryOpen(impl->endpoint, &impl->handle);
    if (opened.Ok()) {
      return Channel(std::move(impl));
    }
    if (opened.Code() != ErrorCode::wait_time_out ||
        std::chrono::steady_clock::now() >= kDeadline) {
      return opened;
    }
    std::this_thread::sleep_for(kRetryInterval);
  }
}

Status Channel::Send(const Frame& frame) {
  if (!impl_) {
    return InvalidCall("Channel::Send on a channel that is not open");
  }
  return SendParts(
      impl_->handle, frame.kind, frame.payload.data(), frame.payload.size()
  );
}

Status Channel::Send(std::string_view payload) {
  if (!impl_) {
    return InvalidCall("Channel::Send on a channel that is not open");
  }
  return SendParts(
      impl_->handle, 0, reinterpret_cast<const std::uint8_t*>(payload.data()),
      payload.size()
  );
}

StatusOr<Frame> Channel::Receive(std::size_t max_frame) {
  if (!impl_) {
    return InvalidCall("Channel::Receive on a channel that is not open");
  }
  std::array<std::uint8_t, kPrefixSize> prefix{};
  StatusOr<bool> got_prefix =
      ReadExact(impl_->handle, prefix.data(), prefix.size());
  if (!got_prefix.Ok()) {
    return got_prefix.status();
  }
  if (!got_prefix.ValueOrDie()) {
    return EndOfStream("{} closed the channel", impl_->endpoint);
  }
  StatusOr<std::size_t> length = FrameSize(prefix.data(), max_frame);
  if (!length.Ok()) {
    return length.status();
  }
  // What follows the length prefix is one frame; a peer that leaves in the
  // middle of it breaks the channel rather than ending it.
  auto read_rest = [this](std::uint8_t* data, std::size_t size) {
    StatusOr<bool> got = ReadExact(impl_->handle, data, size);
    if (!got.Ok()) {
      return got.status();
    }
    return got.ValueOrDie()
               ? Success()
               : InternalError("the peer closed the channel inside a frame");
  };
  // The kind byte is read on its own, so the payload lands in its own buffer.
  std::array<std::uint8_t, 1> kind{};
  if (Status got_kind = read_rest(kind.data(), kind.size()); !got_kind.Ok()) {
    return got_kind;
  }
  Frame frame;
  frame.kind = kind[0];
  frame.payload.resize(length.ValueOrDie() - 1);
  if (Status got_payload =
          read_rest(frame.payload.data(), frame.payload.size());
      !got_payload.Ok()) {
    return got_payload;
  }
  return frame;
}

void Channel::Close() {
  if (impl_ && impl_->handle != InvalidHandle()) {
    Release(impl_->handle);
    impl_->handle = InvalidHandle();
  }
}

bool Channel::IsOpen() const {
  return impl_ && impl_->handle != InvalidHandle();
}

std::string_view Channel::endpoint() const {
  return impl_ ? std::string_view(impl_->endpoint) : std::string_view();
}

Listener::Listener() = default;

Listener::Listener(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Listener::Listener(Listener&& other) noexcept : impl_(std::move(other.impl_)) {}

Listener& Listener::operator=(Listener&& other) noexcept {
  impl_ = std::move(other.impl_);
  return *this;
}

Listener::~Listener() { Close(); }

StatusOr<Listener> Listener::Listen(std::string_view endpoint) {
  auto impl = std::make_unique<Impl>();
  impl->endpoint = endpoint;
#ifdef _WIN32
  if (Status created =
          CreateInstance(impl->endpoint, impl->first, &impl->pending);
      !created.Ok()) {
    return created;
  }
  impl->first = false;
#else
  if (impl->endpoint.size() >= sizeof(sockaddr_un::sun_path)) {
    return InvalidArguments("endpoint path is too long: {}", endpoint);
  }
  // A socket file a dead server left behind must go; a live server's stays.
  if (::access(impl->endpoint.c_str(), F_OK) == 0) {
    Handle probe = InvalidHandle();
    if (TryOpen(impl->endpoint, &probe).Ok()) {
      Release(probe);
      return InvalidCall("{} is served by another listener", endpoint);
    }
    if (::unlink(impl->endpoint.c_str()) != 0) {
      return SystemError("unlink", errno);
    }
  }
  Handle server = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (server < 0) {
    return SystemError("socket", errno);
  }
  auto fail = [server](std::string_view what) {
    ::close(server);
    return SystemError(what, errno);
  };
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, impl->endpoint.c_str(), impl->endpoint.size());
  if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
      0) {
    return fail("bind");
  }
  if (::listen(server, SOMAXCONN) != 0) {
    return fail("listen");
  }
  if (::chmod(impl->endpoint.c_str(), kSocketMode) != 0) {
    return fail("chmod");
  }
  impl->handle = server;
#endif
  return Listener(std::move(impl));
}

StatusOr<Channel> Listener::Accept() {
  if (!impl_) {
    return InvalidCall("Listener::Accept on a listener that serves nothing");
  }
  auto adopted = [this](Handle handle) {
    auto channel = std::make_unique<Channel::Impl>();
    channel->handle = handle;
    channel->endpoint = impl_->endpoint;
    return Channel(std::move(channel));
  };
#ifdef _WIN32
  auto wait_client = [this]() -> StatusOr<Handle> {
    for (;;) {
      // Every client served costs one instance, made for the next one.
      if (Status ready =
              AwaitNext(impl_->endpoint, &impl_->first, &impl_->pending);
          !ready.Ok()) {
        return ready;
      }
      const Handle kInstance = impl_->pending;
      impl_->pending = InvalidHandle();
      if (ConnectNamedPipe(kInstance, nullptr)) return kInstance;
      const auto kCode = static_cast<int>(GetLastError());
      // A client got in between creating the instance and this call.
      if (kCode == ERROR_PIPE_CONNECTED) return kInstance;
      Release(kInstance);
      // A client connected and left again before this call: wait for the next.
      if (kCode != ERROR_NO_DATA) return SystemError("ConnectNamedPipe", kCode);
    }
  };
  StatusOr<Handle> instance = wait_client();
  if (!instance.Ok()) {
    return instance.status();
  }
  Channel connected = adopted(instance.ValueOrDie());
  // Let the next client in while this one is served. Should it fail, the
  // next Accept says so: nothing waits then.
  CreateInstance(impl_->endpoint, false, &impl_->pending);
  return connected;
#else
  Handle client = InvalidHandle();
  do {
    client = ::accept(impl_->handle, nullptr, nullptr);
  } while (client < 0 && errno == EINTR);
  if (client < 0) {
    return SystemError("accept", errno);
  }
  return adopted(client);
#endif
}

void Listener::Close() {
  if (!impl_) {
    return;
  }
#ifdef _WIN32
  Release(impl_->pending);
#else
  Release(impl_->handle);
  ::unlink(impl_->endpoint.c_str());
#endif
  impl_.reset();
}

std::string_view Listener::endpoint() const {
  return impl_ ? std::string_view(impl_->endpoint) : std::string_view();
}

}  // namespace vila::ipc
