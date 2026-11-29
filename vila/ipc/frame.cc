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
 * Description: The IPC frame codec: a frame as bytes, and back.
 ****************************************/
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "vila/ipc/channel.h"
#include "vila/ipc/frame_internals.h"
#include "vila/status/status.h"
#include "vila/status/statusor.h"

namespace vila::ipc::internal_frame {

void PutLength(std::uint32_t value, std::uint8_t* out) {
  for (std::size_t i = 0; i < kPrefixSize; i++) {
    out[i] = static_cast<std::uint8_t>(value >> (8 * i));
  }
}

StatusOr<std::size_t> FrameSize(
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

}  // namespace vila::ipc::internal_frame

namespace vila::ipc {

using internal_frame::FrameSize;
using internal_frame::kPrefixSize;
using internal_frame::PutLength;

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

}  // namespace vila::ipc
