---
name: vila-ipc
description: Guidance for using the vila/ipc component - a local IPC channel over a named pipe (Windows) or a Unix domain socket (elsewhere), carrying length-prefixed frames. Use this skill when two local processes must exchange messages, when serving or connecting to a pipe name or socket path, or when handling the end_of_stream status.
---

# VILA IPC - Local Channel

`vila::ipc` carries `Frame` messages between two local processes: over a named
pipe on Windows, over a Unix domain socket elsewhere. It is the transport only;
what a frame's `kind` means is up to the two ends.

## Headers

```cpp
#include "vila/ipc/channel.h"
```

## Bazel Target

```bazel
deps = ["//vila/ipc"]  # "//vila:vila" pulls it in as well
```

## Frame

```cpp
#include "vila/ipc/channel.h"

namespace vila::ipc {
struct Frame {
  std::uint8_t kind = 0;           // what the two ends agree it means
  std::vector<std::uint8_t> payload;
};
}

// On the wire: [u32 LE length][u8 kind][payload]; length counts the kind byte.
std::vector<std::uint8_t> bytes = vila::ipc::EncodeFrame(frame);
vila::StatusOr<vila::ipc::Frame> back =
    vila::ipc::DecodeFrame(bytes.data(), bytes.size());
// DecodeFrame refuses anything that is not exactly one frame, or a frame
// longer than its third argument (default: vila::ipc::kMaxFrame, 256 MiB).
```

## Endpoint

- Windows: the pipe name as the Windows API takes it, `\\.\pipe\NAME`.
- Elsewhere: the socket file path. On Linux it must stay below 108 bytes.

## Channel

```cpp
// Open the serving end's endpoint. While it is not there yet, or has no
// instance free, keep trying for the timeout (default: 2 seconds).
vila::StatusOr<vila::ipc::Channel> channel =
    vila::ipc::Channel::Connect(R"(\\.\pipe\my-service)");

channel.ValueOrDie().Send(frame);                        // vila::Status
channel.ValueOrDie().Send("plain text");                 // a frame of no kind,
                                                         // for a peer that takes text
vila::StatusOr<vila::ipc::Frame> next = channel.ValueOrDie().Receive();
if (next.status() == vila::ErrorCode::end_of_stream) {
  // The peer closed its end.
}
channel.ValueOrDie().Endpoint();   // std::string_view; empty once closed
channel.ValueOrDie().Close();
channel.ValueOrDie().IsOpen();     // false once closed
```

`Receive(max_frame)` takes a smaller limit for a peer that has not earned
trust yet. A frame longer than the limit is `invalid_arguments`; the channel
is then out of sync and should be closed.

## Listener

```cpp
vila::StatusOr<vila::ipc::Listener> listener =
    vila::ipc::Listener::Listen(R"(\\.\pipe\my-service)");
// Fails with invalid_call while another listener serves the endpoint.
for (;;) {
  vila::StatusOr<vila::ipc::Channel> client =
      listener.ValueOrDie().Accept();     // blocks until one connects
  Serve(client.ConsumeValueOrDie());
}
listener.ValueOrDie().Close();            // stops serving; clients keep going
```

## Status Codes

| Code               | When                                                   |
|--------------------|--------------------------------------------------------|
| `wait_time_out`    | `Connect`: the endpoint did not answer within timeout  |
| `end_of_stream`    | `Receive`: the peer closed the channel cleanly         |
| `invalid_arguments`| A frame is not one frame, or is longer than the limit  |
| `invalid_call`     | A closed channel or listener was used; the endpoint is served by another listener |
| `internal_error`   | The OS call failed (the message has the error number)  |

## Rules Of The Road

- A channel takes one writer and one reader at a time; they may be two
  threads. So may a listener's `Accept` and a client's `Connect`.
- A write waits while the peer is not reading: a pipe holds 64 KiB each way
  before that. Read on one thread before writing a large frame on another.
- A peer that leaves in the middle of a frame is an `internal_error`, not
  `end_of_stream`: what follows cannot be trusted.
- `Channel` and `Listener` move; they do not copy.
