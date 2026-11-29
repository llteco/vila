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
 *
 */
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "vila/ipc/channel.h"

namespace vila::ipc {
namespace {

using namespace std::chrono_literals;

/// gtest checks for vila's `Status` and `StatusOr`.
inline bool Ok(const Status& status) { return status.Ok(); }

template <class T>
bool Ok(const StatusOr<T>& status_or) {
  return status_or.Ok();
}

inline std::string Text(const Status& status) { return status.ToString(); }

template <class T>
std::string Text(const StatusOr<T>& status_or) {
  return status_or.status().ToString();
}

#define VILA_ASSERT_OK(expr) ASSERT_TRUE(Ok(expr)) << Text(expr)

#define VILA_EXPECT_OK(expr) EXPECT_TRUE(Ok(expr)) << Text(expr)

/// A name no other test, or run, uses.
std::string Tag() {
  std::random_device device;
  return std::to_string(device());
}

/// A directory of this test's own, removed when the test ends: the owner's
/// alone, so nobody else writes where a socket goes. Bazel hands a test one
/// (`TEST_TMPDIR`); built by hand, the test keeps it next to itself.
struct TempDir {
  TempDir() = default;
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  std::filesystem::path path = Make();

 private:
  static std::filesystem::path Make() {
    std::error_code ec;
    const char* given = std::getenv("TEST_TMPDIR");
    std::filesystem::path root = given != nullptr
                                     ? std::filesystem::path(given)
                                     : std::filesystem::current_path(ec);
    std::filesystem::path path = root / ("vila-ipc-test-" + Tag());
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
    return path;
  }
};

/// The endpoint to serve for `dir`: a pipe name on Windows, a socket file in
/// `dir` elsewhere.
std::string Endpoint(const TempDir& dir) {
#ifdef _WIN32
  (void)dir;
  return std::string("\\\\.\\pipe\\vila-ipc-test-") + Tag();
#else
  return (dir.path / "sock").string();
#endif
}

/// A frame of `kind` with `payload`.
Frame FrameOf(uint8_t kind, std::vector<uint8_t> payload) {
  Frame frame;
  frame.kind = kind;
  frame.payload = std::move(payload);
  return frame;
}

/// A frame of `kind` whose payload is `size` bytes of `fill`.
Frame MakeFrame(uint8_t kind, size_t size, uint8_t fill) {
  return FrameOf(kind, std::vector<uint8_t>(size, fill));
}

bool SameFrame(const Frame& a, const Frame& b) {
  return a.kind == b.kind && a.payload == b.payload;
}

/// A listener and the two ends of the one channel it served.
struct Loopback {
  Listener listener;
  Channel server;
  Channel client;
};

/// Serve the endpoint of `dir` once.
Loopback Connect(const TempDir& dir) {
  Loopback loop;
  loop.listener = Listener::Listen(Endpoint(dir)).ConsumeValueOrDie();
  std::thread serving([&loop] {
    loop.server = loop.listener.Accept().ConsumeValueOrDie();
  });
  loop.client = Channel::Connect(loop.listener.endpoint()).ConsumeValueOrDie();
  serving.join();
  return loop;
}

TEST(IpcChannel, frame_round_trips_through_its_bytes) {
  const Frame sent = FrameOf(0x7b, {1, 2, 3, 0xff});
  const auto bytes = EncodeFrame(sent);
  // The length (5) counts the kind byte next to the four payload bytes.
  EXPECT_EQ(bytes, (std::vector<uint8_t>{5, 0, 0, 0, 0x7b, 1, 2, 3, 0xff}));
  const auto got = DecodeFrame(bytes.data(), bytes.size());
  VILA_ASSERT_OK(got);
  EXPECT_TRUE(SameFrame(got.ValueOrDie(), sent));
}

TEST(IpcChannel, a_frame_without_payload_round_trips) {
  const Frame sent = FrameOf(0xa1, {});
  const auto bytes = EncodeFrame(sent);
  EXPECT_EQ(bytes, (std::vector<uint8_t>{1, 0, 0, 0, 0xa1}));
  const auto got = DecodeFrame(bytes.data(), bytes.size());
  VILA_ASSERT_OK(got);
  EXPECT_TRUE(SameFrame(got.ValueOrDie(), sent));
}

TEST(IpcChannel, a_string_goes_as_a_frame_of_no_kind) {
  TempDir dir;
  Loopback loop = Connect(dir);
  // For a peer that takes its requests as text.
  VILA_EXPECT_OK(loop.client.Send("plain text"));
  VILA_EXPECT_OK(loop.client.Send(""));
  const auto got = loop.server.Receive();
  VILA_ASSERT_OK(got);
  EXPECT_EQ(got.ValueOrDie().kind, 0);
  EXPECT_EQ(
      std::string(
          reinterpret_cast<const char*>(got.ValueOrDie().payload.data()),
          got.ValueOrDie().payload.size()
      ),
      "plain text"
  );
  const auto empty = loop.server.Receive();
  VILA_ASSERT_OK(empty);
  EXPECT_TRUE(empty.ValueOrDie().payload.empty());
}

TEST(IpcChannel, decode_refuses_bytes_that_are_not_one_frame) {
  const auto bytes = EncodeFrame(FrameOf(3, {1, 2, 3}));
  const auto refused = ErrorCode::invalid_arguments;
  // Truncated, then followed by one byte too many.
  EXPECT_EQ(DecodeFrame(bytes.data(), bytes.size() - 1).status(), refused);
  auto longer = bytes;
  longer.push_back(0);
  EXPECT_EQ(DecodeFrame(longer.data(), longer.size()).status(), refused);
  // A length of zero counts no kind byte; one past the limit is refused.
  const std::vector<uint8_t> zero_length{0, 0, 0, 0};
  EXPECT_EQ(
      DecodeFrame(zero_length.data(), zero_length.size()).status(), refused
  );
  EXPECT_EQ(DecodeFrame(bytes.data(), bytes.size(), 3).status(), refused);
}

TEST(IpcChannel, frames_cross_a_channel_in_order_both_ways) {
  TempDir dir;
  Loopback loop = Connect(dir);
  EXPECT_TRUE(loop.server.IsOpen());
  EXPECT_TRUE(loop.client.IsOpen());

  const Frame first = FrameOf(1, {0, 0, 1});
  const Frame second = FrameOf(2, {0xfe, 0xff});
  VILA_EXPECT_OK(loop.client.Send(first));
  VILA_EXPECT_OK(loop.client.Send(second));
  const auto got_first = loop.server.Receive();
  const auto got_second = loop.server.Receive();
  VILA_ASSERT_OK(got_first);
  VILA_ASSERT_OK(got_second);
  EXPECT_TRUE(SameFrame(got_first.ValueOrDie(), first));
  EXPECT_TRUE(SameFrame(got_second.ValueOrDie(), second));

  const Frame reply = FrameOf(0x81, {7});
  VILA_EXPECT_OK(loop.server.Send(reply));
  const auto got_reply = loop.client.Receive();
  VILA_ASSERT_OK(got_reply);
  EXPECT_TRUE(SameFrame(got_reply.ValueOrDie(), reply));
}

TEST(IpcChannel, a_frame_larger_than_the_pipe_buffer_crosses) {
  TempDir dir;
  Loopback loop = Connect(dir);
  // Written while nobody reads yet: more than a pipe buffer holds.
  const Frame big = MakeFrame(9, 3U << 20U, 0xab);
  Frame received;
  Status received_status;
  std::thread reading([&loop, &received, &received_status] {
    auto got = loop.server.Receive();
    received_status = got.status();
    if (got.Ok()) received = got.ConsumeValueOrDie();
  });
  VILA_EXPECT_OK(loop.client.Send(big));
  reading.join();
  VILA_EXPECT_OK(received_status);
  EXPECT_TRUE(SameFrame(received, big));
}

TEST(IpcChannel, a_closed_peer_ends_the_receive) {
  TempDir dir;
  Loopback loop = Connect(dir);
  loop.client.Close();
  EXPECT_FALSE(loop.client.IsOpen());
  const auto got = loop.server.Receive();
  EXPECT_EQ(got.status(), ErrorCode::end_of_stream);
}

TEST(IpcChannel, receive_refuses_a_frame_past_its_limit) {
  TempDir dir;
  Loopback loop = Connect(dir);
  VILA_EXPECT_OK(loop.client.Send(MakeFrame(1, 9, 0)));
  const auto got = loop.server.Receive(8);
  EXPECT_EQ(got.status(), ErrorCode::invalid_arguments);
}

TEST(IpcChannel, a_channel_that_is_not_open_refuses_io) {
  Channel channel;
  EXPECT_FALSE(channel.IsOpen());
  EXPECT_EQ(channel.Send(Frame{}).Code(), ErrorCode::invalid_call);
  EXPECT_EQ(channel.Receive().status(), ErrorCode::invalid_call);
}

TEST(IpcChannel, a_channel_moves_with_its_handle) {
  TempDir dir;
  Loopback loop = Connect(dir);
  Channel moved = std::move(loop.client);
  EXPECT_FALSE(loop.client.IsOpen());
  EXPECT_TRUE(moved.IsOpen());
  const Frame sent = FrameOf(4, {1});
  VILA_EXPECT_OK(moved.Send(sent));
  const auto got = loop.server.Receive();
  VILA_ASSERT_OK(got);
  EXPECT_TRUE(SameFrame(got.ValueOrDie(), sent));
}

TEST(IpcChannel, connect_waits_for_the_listener) {
  TempDir dir;
  const auto endpoint = Endpoint(dir);
  Channel client;
  bool connected = false;
  std::thread connecting([&client, &connected, &endpoint] {
    auto got = Channel::Connect(endpoint, 2s);
    connected = got.Ok();
    if (connected) client = got.ConsumeValueOrDie();
  });
  std::this_thread::sleep_for(200ms);
  auto listener = Listener::Listen(endpoint);
  std::thread accepting([&listener] {
    auto server = listener.ValueOrDie().Accept();
    if (server.Ok()) server.ValueOrDie().Close();
  });
  connecting.join();
  accepting.join();
  EXPECT_TRUE(connected);
}

TEST(IpcChannel, connect_gives_up_after_the_timeout) {
  const auto start = std::chrono::steady_clock::now();
  TempDir dir;
  const auto got = Channel::Connect(Endpoint(dir), 100ms);
  EXPECT_EQ(got.status(), ErrorCode::wait_time_out);
  EXPECT_GE(std::chrono::steady_clock::now() - start, 100ms);
}

TEST(IpcChannel, an_endpoint_is_served_by_one_listener) {
  TempDir dir;
  const auto endpoint = Endpoint(dir);
  auto first = Listener::Listen(endpoint);
  VILA_ASSERT_OK(first);
  const auto second = Listener::Listen(endpoint);
  EXPECT_FALSE(second.Ok());
}

TEST(IpcChannel, a_listener_serves_clients_in_turn) {
  TempDir dir;
  const auto endpoint = Endpoint(dir);
  auto listener = Listener::Listen(endpoint);
  VILA_ASSERT_OK(listener);
  for (int i = 0; i < 2; i++) {
    Channel server;
    std::thread serving([&listener, &server] {
      server = listener.ValueOrDie().Accept().ConsumeValueOrDie();
    });
    auto client = Channel::Connect(endpoint);
    serving.join();
    VILA_ASSERT_OK(client);
    const Frame ping = FrameOf(1, {static_cast<uint8_t>(i)});
    VILA_EXPECT_OK(client.ValueOrDie().Send(ping));
    auto got = server.Receive();
    VILA_ASSERT_OK(got);
    EXPECT_TRUE(SameFrame(got.ValueOrDie(), ping));
    server.Close();
  }
}

}  // namespace
}  // namespace vila::ipc
