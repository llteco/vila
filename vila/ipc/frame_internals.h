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
 * Description: The insides of the IPC frame codec, shared by frame.cc and
 * channel.cc; not part of the component's interface.
 ****************************************/
#ifndef VILA_IPC_FRAME_INTERNALS_H_
#define VILA_IPC_FRAME_INTERNALS_H_

#include <cstddef>
#include <cstdint>

#include "vila/status/statusor.h"

namespace vila::ipc::internal_frame {

/// The size of a frame's length prefix.
inline constexpr std::size_t kPrefixSize = 4;

/// `value` as the little-endian length prefix, into the first `kPrefixSize`
/// bytes of `out`.
void PutLength(std::uint32_t value, std::uint8_t* out);

/// The frame size in the length prefix `bytes`: it counts the kind byte, so
/// a frame is never shorter than 1, nor longer than `max_frame`.
StatusOr<std::size_t> FrameSize(
    const std::uint8_t* bytes, std::size_t max_frame
);

}  // namespace vila::ipc::internal_frame

#endif  // VILA_IPC_FRAME_INTERNALS_H_
