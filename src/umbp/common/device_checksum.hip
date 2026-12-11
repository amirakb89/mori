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
#include <hip/hip_runtime.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "mori/utils/mori_log.hpp"
#include "umbp/common/checksum.h"
#include "umbp/common/device_checksum.h"

namespace mori::umbp {
namespace {

// Short enough that one 2 MiB object is 2048 threads, so even a lone object
// fills the GPU; each thread's CRC is a dependent chain of table lookups, so
// its length is the kernel's latency.
constexpr uint32_t kChunkBytes = 1024;
constexpr unsigned kThreadsPerBlock = 256;
constexpr uint32_t kCrc32cPoly = 0x82F63B78u;

struct ChunkItem {
  const uint8_t* data;
  uint64_t after;   // bytes of the object's value that follow this chunk
  uint32_t bytes;   // <= kChunkBytes
  uint32_t object;  // index into the results
};

struct ShiftPowers {
  uint32_t entry[kCrc32cShiftPowers];
};

// a * b mod P, reflected; the host's MultModP (checksum.cpp).
__device__ uint32_t MultModP(uint32_t a, uint32_t b) {
  uint32_t m = 1u << 31;
  uint32_t p = 0;
  for (;;) {
    if (a & m) {
      p ^= b;
      if ((a & (m - 1)) == 0) break;
    }
    m >>= 1;
    b = (b & 1) ? (b >> 1) ^ kCrc32cPoly : b >> 1;
  }
  return p;
}

// Crc32cShift (checksum.h) on the device.
__device__ uint32_t Shift(uint32_t crc, uint64_t len, const ShiftPowers& powers) {
  uint32_t p = 1u << 31;  // x^0
  for (int j = 0; len != 0; ++j, len >>= 1) {
    if (len & 1) p = MultModP(powers.entry[j], p);
  }
  return MultModP(p, crc);
}

__global__ void ObjectChecksumKernel(const ChunkItem* __restrict__ items, size_t count,
                                     uint32_t* __restrict__ registers, ShiftPowers powers) {
  __shared__ uint32_t table[256];
  for (unsigned i = threadIdx.x; i < 256; i += blockDim.x) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (kCrc32cPoly & (0u - (c & 1u)));
    table[i] = c;
  }
  __syncthreads();

  const size_t index = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (index >= count) return;
  const ChunkItem item = items[index];
  const uint8_t* p = item.data;
  uint32_t n = item.bytes;
  uint32_t crc = 0;  // from a zero register: the chunk's own term
  if ((reinterpret_cast<uintptr_t>(p) & 15) == 0) {
    for (; n >= 16; n -= 16, p += 16) {
      const uint4 v = *reinterpret_cast<const uint4*>(p);
      for (uint32_t word : {v.x, v.y, v.z, v.w}) {
        for (int b = 0; b < 32; b += 8) crc = (crc >> 8) ^ table[(crc ^ (word >> b)) & 0xFFu];
      }
    }
  }
  for (; n != 0; --n) crc = (crc >> 8) ^ table[(crc ^ *p++) & 0xFFu];
  atomicXor(&registers[item.object], Shift(crc, item.after, powers));
}

// Per thread and device, grown as needed and never freed: releasing HIP
// resources from a static destructor races with runtime teardown (as in
// device_gather.hip), and the threads that call in are a bounded pool.
struct Scratch {
  hipStream_t stream = nullptr;
  ChunkItem* items = nullptr;
  size_t item_capacity = 0;
  uint32_t* registers = nullptr;
  size_t register_capacity = 0;
};

Scratch* ScratchFor(int device, size_t items, size_t objects) {
  thread_local auto* by_device = new std::unordered_map<int, Scratch>();
  Scratch& s = (*by_device)[device];
  if (s.stream == nullptr && hipStreamCreateWithFlags(&s.stream, hipStreamNonBlocking) != hipSuccess) {
    s.stream = nullptr;
    return nullptr;
  }
  if (s.item_capacity < items) {
    if (s.items != nullptr) (void)hipFree(s.items);
    s.item_capacity = std::max<size_t>(items * 2, 4096);
    if (hipMalloc(reinterpret_cast<void**>(&s.items), s.item_capacity * sizeof(ChunkItem)) !=
        hipSuccess) {
      s.items = nullptr;
      s.item_capacity = 0;
      return nullptr;
    }
  }
  if (s.register_capacity < objects) {
    if (s.registers != nullptr) (void)hipFree(s.registers);
    s.register_capacity = std::max<size_t>(objects * 2, 256);
    if (hipMalloc(reinterpret_cast<void**>(&s.registers), s.register_capacity * sizeof(uint32_t)) !=
        hipSuccess) {
      s.registers = nullptr;
      s.register_capacity = 0;
      return nullptr;
    }
  }
  return &s;
}

}  // namespace

bool DeviceObjectChecksums(int device, const std::vector<const std::string*>& keys,
                           const std::vector<std::vector<DeviceChecksumPiece>>& values,
                           std::vector<uint32_t>* out) {
  if (out == nullptr || keys.size() != values.size()) return false;
  if (keys.empty()) {
    out->clear();
    return true;
  }

  std::vector<ChunkItem> items;
  std::vector<uint64_t> sizes(values.size(), 0);
  for (size_t o = 0; o < values.size(); ++o) {
    for (const auto& piece : values[o]) sizes[o] += piece.bytes;
    uint64_t after = sizes[o];
    for (const auto& piece : values[o]) {
      const auto* base = static_cast<const uint8_t*>(piece.data);
      for (uint64_t off = 0; off < piece.bytes; off += kChunkBytes) {
        const auto bytes = static_cast<uint32_t>(std::min<uint64_t>(kChunkBytes, piece.bytes - off));
        after -= bytes;
        items.push_back(ChunkItem{base + off, after, bytes, static_cast<uint32_t>(o)});
      }
    }
  }

  int previous = -1;
  if (hipGetDevice(&previous) != hipSuccess) return false;
  if (previous != device && hipSetDevice(device) != hipSuccess) return false;
  std::vector<uint32_t> registers(values.size(), 0);
  bool ok = false;
  if (Scratch* s = ScratchFor(device, items.size(), values.size())) {
    ShiftPowers powers;
    std::memcpy(powers.entry, Crc32cShiftPowers(), sizeof(powers.entry));
    const size_t blocks = (items.size() + kThreadsPerBlock - 1) / kThreadsPerBlock;
    ok = hipMemcpyAsync(s->items, items.data(), items.size() * sizeof(ChunkItem),
                        hipMemcpyHostToDevice, s->stream) == hipSuccess &&
         hipMemsetAsync(s->registers, 0, values.size() * sizeof(uint32_t), s->stream) == hipSuccess;
    if (ok && !items.empty()) {
      hipLaunchKernelGGL(ObjectChecksumKernel, dim3(static_cast<unsigned>(blocks)),
                         dim3(kThreadsPerBlock), 0, s->stream, s->items, items.size(), s->registers,
                         powers);
      ok = hipGetLastError() == hipSuccess;
    }
    ok = ok &&
         hipMemcpyAsync(registers.data(), s->registers, values.size() * sizeof(uint32_t),
                        hipMemcpyDeviceToHost, s->stream) == hipSuccess &&
         hipStreamSynchronize(s->stream) == hipSuccess;
  }
  if (previous != device) (void)hipSetDevice(previous);
  if (!ok) {
    (void)hipGetLastError();
    MORI_UMBP_WARN("[DeviceChecksum] checksum of {} objects on device {} could not be issued",
                   values.size(), device);
    return false;
  }

  // The value's register from zero is what the kernel summed; fold in the key
  // and the initial state, which reach the end of the value shifted by its size.
  out->resize(values.size());
  for (size_t o = 0; o < values.size(); ++o) {
    const uint32_t after_key = Crc32cUpdate(keys[o]->data(), keys[o]->size());
    (*out)[o] = ~(Crc32cShift(after_key, sizes[o]) ^ registers[o]);
  }
  return true;
}

}  // namespace mori::umbp
