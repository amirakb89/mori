// Copyright © Advanced Micro Devices, Inc. All rights reserved.
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mori::umbp {

// One contiguous piece of an object's value, in device memory.
struct DeviceChecksumPiece {
  const void* data = nullptr;
  uint64_t bytes = 0;
};

// ObjectChecksum (umbp/common/checksum.h) of objects whose values sit in GPU
// memory on `device`, each value given as its pieces in object order: the same
// number the host computes over the same bytes, so an HBM object's checksum is
// comparable with its DRAM or SSD copy's.
//
// One kernel launch for the whole batch.  Every thread takes a 256-byte chunk,
// computes its CRC from a zero register, and a block merges its chunks with
// precomputed powers of x -- CRC is linear, so the pieces add up to the whole.
// The host then folds in the key and the initial register.  The bytes never
// leave the GPU.
//
// Thread-safe; a calling thread keeps a stream and scratch per device.  False,
// with `out` untouched, if the work could not be issued: the caller then has
// no checksum for these objects.
bool DeviceObjectChecksums(int device, const std::vector<const std::string*>& keys,
                           const std::vector<std::vector<DeviceChecksumPiece>>& values,
                           std::vector<uint32_t>* out);

// The same checksums the way Mooncake Store checksums GPU buffers: copy each
// value to pinned host memory in 8 MiB pieces and checksum it on the CPU, one
// piece after another.  Kept as the baseline the kernel is measured against
// (UMBP_HBM_CHECKSUM_PATH=host).  Same contract as DeviceObjectChecksums.
bool HostStagedObjectChecksums(int device, const std::vector<const std::string*>& keys,
                               const std::vector<std::vector<DeviceChecksumPiece>>& values,
                               std::vector<uint32_t>* out);

}  // namespace mori::umbp
