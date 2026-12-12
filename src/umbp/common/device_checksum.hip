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

constexpr uint32_t kCrc32cPoly = 0x82F63B78u;

// ---------------------------------------------------------------------------
//  On the GPU
//
//  A block takes up to kThreadsPerBlock consecutive kChunkBytes chunks of one
//  piece; a thread takes one chunk.  Each thread computes its chunk's CRC from
//  a zero register, four bytes a step through four tables in shared memory
//  (64 dependent steps for 256 bytes), then moves it to the end of the
//  block's run with one multiply by a precomputed power.  The block XORs those
//  together and one thread moves the result to the end of the object and
//  folds it into the object's register.  CRC is linear, so the registers are
//  exactly what one pass over each object would leave.
// ---------------------------------------------------------------------------

constexpr uint32_t kChunkBytes = 256;
constexpr unsigned kThreadsPerBlock = 256;

struct PieceDesc {
  const uint8_t* data;
  uint64_t bytes;
  uint64_t after;        // bytes of the object's value after this piece
  uint32_t object;       // index into the registers
  uint32_t first_block;  // this piece's first block in the grid
};

// chunk[k] = x^(8 * kChunkBytes * k): moves a chunk k whole chunks right.
// shift[j] = x^(8 * 2^j): Crc32cShift's factors, for the per-block move.
struct Powers {
  uint32_t chunk[kThreadsPerBlock];
  uint32_t shift[kCrc32cShiftPowers];
};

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

__device__ uint32_t Shift(uint32_t crc, uint64_t len, const uint32_t* shift) {
  uint32_t p = 1u << 31;  // x^0
  for (int j = 0; len != 0; ++j, len >>= 1) {
    if (len & 1) p = MultModP(shift[j], p);
  }
  return MultModP(p, crc);
}

__global__ void ObjectChecksumKernel(const PieceDesc* __restrict__ pieces, uint32_t piece_count,
                                     uint32_t* __restrict__ registers,
                                     const Powers* __restrict__ powers) {
  __shared__ uint32_t table[4][256];
  __shared__ uint32_t partial[kThreadsPerBlock];
  {
    const unsigned i = threadIdx.x;  // kThreadsPerBlock == 256: one entry each
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (kCrc32cPoly & (0u - (c & 1u)));
    table[0][i] = c;
    __syncthreads();
    for (int t = 1; t < 4; ++t) {
      c = (c >> 8) ^ table[0][c & 0xFFu];
      table[t][i] = c;
    }
    __syncthreads();
  }

  // The block's piece: the last whose first_block is <= blockIdx.x.
  uint32_t lo = 0, hi = piece_count;
  while (hi - lo > 1) {
    const uint32_t mid = (lo + hi) / 2;
    if (pieces[mid].first_block <= blockIdx.x) lo = mid; else hi = mid;
  }
  const PieceDesc piece = pieces[lo];
  const uint64_t run_start =
      static_cast<uint64_t>(blockIdx.x - piece.first_block) * kThreadsPerBlock * kChunkBytes;
  const uint64_t run_bytes =
      std::min<uint64_t>(static_cast<uint64_t>(kThreadsPerBlock) * kChunkBytes, piece.bytes - run_start);
  const uint32_t chunks = static_cast<uint32_t>((run_bytes + kChunkBytes - 1) / kChunkBytes);
  // Every chunk is whole except perhaps the run's last, whose length moves the
  // others' distance to the run's end by the same amount for all of them.
  const uint32_t last_bytes = static_cast<uint32_t>(run_bytes - (chunks - 1) * kChunkBytes);

  uint32_t contribution = 0;
  if (threadIdx.x < chunks) {
    const uint8_t* p = piece.data + run_start + threadIdx.x * kChunkBytes;
    uint32_t n = threadIdx.x + 1 == chunks ? last_bytes : kChunkBytes;
    uint32_t crc = 0;
    if ((reinterpret_cast<uintptr_t>(p) & 3) == 0) {
      for (; n >= 4; n -= 4, p += 4) {
        crc ^= *reinterpret_cast<const uint32_t*>(p);
        crc = table[3][crc & 0xFFu] ^ table[2][(crc >> 8) & 0xFFu] ^
              table[1][(crc >> 16) & 0xFFu] ^ table[0][crc >> 24];
      }
    }
    for (; n != 0; --n) crc = (crc >> 8) ^ table[0][(crc ^ *p++) & 0xFFu];
    // Whole chunks between this one and the run's last chunk.
    if (threadIdx.x + 1 < chunks) {
      contribution = MultModP(powers->chunk[chunks - 2 - threadIdx.x], crc);
    } else {
      contribution = crc;
    }
  }
  // Separate the last chunk so the others can be moved past it together.
  const bool is_last = threadIdx.x + 1 == chunks;
  partial[threadIdx.x] = is_last ? 0 : contribution;
  __syncthreads();
  for (unsigned stride = kThreadsPerBlock / 2; stride > 0; stride /= 2) {
    if (threadIdx.x < stride) partial[threadIdx.x] ^= partial[threadIdx.x + stride];
    __syncthreads();
  }
  if (is_last) {
    // The other chunks sit last_bytes further from the run's end; then the
    // whole run moves past the rest of the piece and of the object.
    const uint32_t run = Shift(partial[0], last_bytes, powers->shift) ^ contribution;
    const uint64_t after_run = piece.after + (piece.bytes - run_start - run_bytes);
    atomicXor(&registers[piece.object], Shift(run, after_run, powers->shift));
  }
}

// Per thread and device, grown as needed and never freed: releasing HIP
// resources from a static destructor races with runtime teardown (as in
// device_gather.hip), and the threads that call in are a bounded pool.
// Descriptors and results go through pinned host memory, so the copies are
// real DMA rather than staged through a driver bounce buffer.
struct Scratch {
  hipStream_t stream = nullptr;
  Powers* powers = nullptr;  // device, uploaded once
  PieceDesc* host_pieces = nullptr;
  PieceDesc* pieces = nullptr;
  size_t piece_capacity = 0;
  uint32_t* host_registers = nullptr;
  uint32_t* registers = nullptr;
  size_t register_capacity = 0;
  // The host path's pinned staging (Mooncake's PinnedBufferPool, one per
  // thread here).
  uint8_t* staging = nullptr;
};

constexpr size_t kStagingBytes = 8ULL << 20;

template <class T>
bool Grow(T** host, T** device, size_t* capacity, size_t need) {
  if (*capacity >= need) return true;
  if (*host != nullptr) (void)hipHostFree(*host);
  if (*device != nullptr) (void)hipFree(*device);
  *host = nullptr;
  *device = nullptr;
  *capacity = 0;
  const size_t n = std::max<size_t>(need * 2, 256);
  if (hipHostMalloc(reinterpret_cast<void**>(host), n * sizeof(T), hipHostMallocDefault) !=
          hipSuccess ||
      hipMalloc(reinterpret_cast<void**>(device), n * sizeof(T)) != hipSuccess) {
    return false;
  }
  *capacity = n;
  return true;
}

Scratch* ScratchFor(int device) {
  thread_local auto* by_device = new std::unordered_map<int, Scratch>();
  Scratch& s = (*by_device)[device];
  if (s.stream == nullptr && hipStreamCreateWithFlags(&s.stream, hipStreamNonBlocking) != hipSuccess) {
    s.stream = nullptr;
    return nullptr;
  }
  if (s.powers == nullptr) {
    Powers host;
    for (unsigned k = 0; k < kThreadsPerBlock; ++k) {
      host.chunk[k] = Crc32cShift(1u << 31, static_cast<uint64_t>(k) * kChunkBytes);
    }
    std::memcpy(host.shift, Crc32cShiftPowers(), sizeof(host.shift));
    if (hipMalloc(reinterpret_cast<void**>(&s.powers), sizeof(Powers)) != hipSuccess ||
        hipMemcpy(s.powers, &host, sizeof(Powers), hipMemcpyHostToDevice) != hipSuccess) {
      s.powers = nullptr;
      return nullptr;
    }
  }
  return &s;
}

class ScopedDevice {
 public:
  explicit ScopedDevice(int device) : device_(device) {
    ok_ = hipGetDevice(&previous_) == hipSuccess &&
          (previous_ == device || hipSetDevice(device) == hipSuccess);
  }
  ~ScopedDevice() {
    if (ok_ && previous_ != device_) (void)hipSetDevice(previous_);
  }
  bool ok() const { return ok_; }

 private:
  int device_;
  int previous_ = -1;
  bool ok_ = false;
};

bool GpuChecksums(Scratch& s, const std::vector<std::vector<DeviceChecksumPiece>>& values,
                  const std::vector<uint64_t>& sizes, std::vector<uint32_t>* registers) {
  size_t piece_count = 0;
  for (const auto& v : values) piece_count += v.size();
  if (!Grow(&s.host_pieces, &s.pieces, &s.piece_capacity, std::max<size_t>(piece_count, 1)) ||
      !Grow(&s.host_registers, &s.registers, &s.register_capacity, values.size())) {
    return false;
  }
  uint32_t blocks = 0;
  size_t n = 0;
  for (size_t o = 0; o < values.size(); ++o) {
    uint64_t after = sizes[o];
    for (const auto& piece : values[o]) {
      after -= piece.bytes;
      if (piece.bytes == 0) continue;
      const uint64_t chunks = (piece.bytes + kChunkBytes - 1) / kChunkBytes;
      s.host_pieces[n++] = PieceDesc{static_cast<const uint8_t*>(piece.data), piece.bytes, after,
                                     static_cast<uint32_t>(o), blocks};
      blocks += static_cast<uint32_t>((chunks + kThreadsPerBlock - 1) / kThreadsPerBlock);
    }
  }
  bool ok = hipMemsetAsync(s.registers, 0, values.size() * sizeof(uint32_t), s.stream) ==
            hipSuccess;
  if (ok && n != 0) {
    ok = hipMemcpyAsync(s.pieces, s.host_pieces, n * sizeof(PieceDesc), hipMemcpyHostToDevice,
                        s.stream) == hipSuccess;
    if (ok) {
      hipLaunchKernelGGL(ObjectChecksumKernel, dim3(blocks), dim3(kThreadsPerBlock), 0, s.stream,
                         s.pieces, static_cast<uint32_t>(n), s.registers, s.powers);
      ok = hipGetLastError() == hipSuccess;
    }
  }
  ok = ok &&
       hipMemcpyAsync(s.host_registers, s.registers, values.size() * sizeof(uint32_t),
                      hipMemcpyDeviceToHost, s.stream) == hipSuccess &&
       hipStreamSynchronize(s.stream) == hipSuccess;
  if (ok) registers->assign(s.host_registers, s.host_registers + values.size());
  return ok;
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
  std::vector<uint64_t> sizes(values.size(), 0);
  for (size_t o = 0; o < values.size(); ++o) {
    for (const auto& piece : values[o]) sizes[o] += piece.bytes;
  }
  ScopedDevice scope(device);
  Scratch* s = scope.ok() ? ScratchFor(device) : nullptr;
  std::vector<uint32_t> registers;
  if (s == nullptr || !GpuChecksums(*s, values, sizes, &registers)) {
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

bool HostStagedObjectChecksums(int device, const std::vector<const std::string*>& keys,
                               const std::vector<std::vector<DeviceChecksumPiece>>& values,
                               std::vector<uint32_t>* out) {
  if (out == nullptr || keys.size() != values.size()) return false;
  ScopedDevice scope(device);
  Scratch* s = scope.ok() ? ScratchFor(device) : nullptr;
  if (s != nullptr && s->staging == nullptr &&
      hipHostMalloc(reinterpret_cast<void**>(&s->staging), kStagingBytes, hipHostMallocDefault) !=
          hipSuccess) {
    s->staging = nullptr;
  }
  if (s == nullptr || s->staging == nullptr) {
    (void)hipGetLastError();
    return false;
  }
  std::vector<uint32_t> sums(values.size());
  for (size_t o = 0; o < values.size(); ++o) {
    ObjectChecksumBuilder builder(*keys[o]);
    for (const auto& piece : values[o]) {
      for (uint64_t off = 0; off < piece.bytes; off += kStagingBytes) {
        const size_t bytes = static_cast<size_t>(std::min<uint64_t>(kStagingBytes, piece.bytes - off));
        if (hipMemcpyAsync(s->staging, static_cast<const uint8_t*>(piece.data) + off, bytes,
                           hipMemcpyDeviceToHost, s->stream) != hipSuccess ||
            hipStreamSynchronize(s->stream) != hipSuccess) {
          (void)hipGetLastError();
          return false;
        }
        builder.Update(s->staging, bytes);
      }
    }
    sums[o] = builder.Finish();
  }
  *out = std::move(sums);
  return true;
}

}  // namespace mori::umbp
