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
#ifndef VILA_IPC_CHANNEL_H_
#define VILA_IPC_CHANNEL_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "vila/status/status.h"
#include "vila/status/statusor.h"

namespace vila::ipc {

/// The largest frame `Channel::Receive` takes unless told otherwise: 256 MiB.
inline constexpr std::size_t kMaxFrame = 256U << 20U;

/// One message of a channel: a `kind` the two ends agree on, and its bytes.
struct Frame {
  std::uint8_t kind = 0;
  std::vector<std::uint8_t> payload;
};

/**
 * @brief `frame` as it travels: `[u32 LE length][u8 kind][payload]`, where
 * `length` counts the kind byte.
 */
std::vector<std::uint8_t> EncodeFrame(const Frame& frame);

/**
 * @brief The frame in the first `size` bytes of `data`.
 *
 * @param data: bytes `EncodeFrame` produced, or exactly one such frame.
 * @param size: the frame's size; anything else is refused.
 * @param max_frame: the largest frame taken.
 * @return the frame, or `invalid_arguments` when the bytes are not one frame
 *         of at most `max_frame` bytes.
 */
StatusOr<Frame> DecodeFrame(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t max_frame = kMaxFrame
);

/**
 * @brief One end of a local, full-duplex channel: a named pipe on Windows
 * (`\\.\pipe\NAME`), a Unix domain socket elsewhere (its file path).
 *
 * A channel takes one writer and one reader at a time; they may be two
 * threads.
 */
class Channel {
 public:
  /// A channel that is not open.
  Channel();
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  Channel(Channel&& other) noexcept;
  Channel& operator=(Channel&& other) noexcept;
  ~Channel();

  /**
   * @brief Open `endpoint`.
   *
   * While the serving end is not there yet, or has no free instance, keep
   * trying until `timeout` has passed.
   *
   * @param endpoint: the pipe name or socket path to open.
   * @param timeout: how long to keep trying; zero tries once.
   * @return the channel; `wait_time_out` when `endpoint` did not answer in
   *         time.
   */
  static StatusOr<Channel> Connect(
      std::string_view endpoint,
      std::chrono::milliseconds timeout = std::chrono::seconds(2)
  );

  /// Write `frame` as a whole.
  Status Send(const Frame& frame);

  /// Write `payload` as a frame of no kind: for a peer that takes its
  /// requests as text, not typed frames.
  Status Send(std::string_view payload);

  /**
   * @brief Read the next frame.
   *
   * @param max_frame: the largest frame taken; a longer one is refused.
   * @return the frame; `end_of_stream` once the peer closed its end.
   */
  StatusOr<Frame> Receive(std::size_t max_frame = kMaxFrame);

  /// Close the channel; nothing to do when it is already closed.
  void Close();

  /// Whether the channel is open.
  bool IsOpen() const;

  /// The endpoint the channel was opened on, or served from; empty once
  /// closed.
  std::string_view Endpoint() const;

 private:
  friend class Listener;
  struct Impl;

  explicit Channel(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/**
 * @brief The serving end of an endpoint: it hands out one `Channel` per
 * client.
 */
class Listener {
 public:
  /// A listener that serves nothing.
  Listener();
  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;
  Listener(Listener&& other) noexcept;
  Listener& operator=(Listener&& other) noexcept;
  ~Listener();

  /**
   * @brief Serve `endpoint`.
   *
   * @param endpoint: the pipe name or socket path to serve.
   * @return the listener; an error when another listener serves `endpoint`.
   */
  static StatusOr<Listener> Listen(std::string_view endpoint);

  /// Block until a client connects.
  StatusOr<Channel> Accept();

  /// Stop serving; a connected client keeps its channel. No-op when closed.
  void Close();

  /// The endpoint being served; empty once closed.
  std::string_view Endpoint() const;

 private:
  struct Impl;
  explicit Listener(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace vila::ipc

#endif  // VILA_IPC_CHANNEL_H_
