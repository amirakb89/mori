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
#include "umbp/common/checksum.h"

#include <cstring>

#if defined(__x86_64__) || defined(__i386__)
#include <nmmintrin.h>
#define UMBP_CRC32C_X86 1
#endif

namespace mori::umbp {

namespace {

// CRC-32C (Castagnoli), reflected polynomial. This is the polynomial the SSE4.2
// crc32 instruction implements, so the table path and the hardware path below
// produce identical checksums: a segment written on a host with hardware support
// still verifies on one without it.
constexpr uint32_t kCrc32cPoly = 0x82F63B78u;

struct Crc32cTable {
  uint32_t entry[256];

  constexpr Crc32cTable() : entry() {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (kCrc32cPoly & (~(c & 1u) + 1u));
      entry[i] = c;
    }
  }
};

constexpr Crc32cTable kCrc32cTable{};

#ifdef UMBP_CRC32C_X86
__attribute__((target("sse4.2"))) uint32_t CrcUpdateHw(const uint8_t* p, size_t size,
                                                       uint32_t crc) {
  uint64_t acc = crc;
  while (size >= sizeof(uint64_t)) {
    uint64_t chunk;
    std::memcpy(&chunk, p, sizeof(chunk));
    acc = _mm_crc32_u64(acc, chunk);
    p += sizeof(uint64_t);
    size -= sizeof(uint64_t);
  }
  uint32_t tail = static_cast<uint32_t>(acc);
  while (size--) tail = _mm_crc32_u8(tail, *p++);
  return tail;
}

bool DetectSse42() {
  __builtin_cpu_init();
  return __builtin_cpu_supports("sse4.2");
}

const bool kHasSse42 = DetectSse42();
#endif  // UMBP_CRC32C_X86

// Combine works in GF(2) polynomials modulo the CRC polynomial, in the same
// reflected bit order as the CRC (bit 31 is x^0).  This is zlib's
// multmodp / x2nmodp (crc32.c, 1.2.12+) with the Castagnoli polynomial and a
// table that does not wrap (see X2nTable).

// a * b mod P.
uint32_t MultModP(uint32_t a, uint32_t b) {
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

// x^(2^k) mod P for every k a 64-bit length shifted by kMaxShift can reach;
// entry k squares entry k-1.  zlib keeps 32 entries and wraps k with "& 31",
// which holds only because x^(2^32) = x modulo ITS polynomial.  The Castagnoli
// polynomial cycles with a different period, so here the table covers every
// bit outright and lengths of 2^29 bytes and up stay correct.
constexpr unsigned kMaxShift = 3;
struct X2nTable {
  uint32_t entry[64 + kMaxShift];

  X2nTable() : entry() {
    uint32_t p = 1u << 30;  // x^1
    entry[0] = p;
    for (unsigned k = 1; k < 64 + kMaxShift; ++k) entry[k] = p = MultModP(p, p);
  }
};

// x^(n * 2^k) mod P, for k <= kMaxShift.
uint32_t X2nModP(uint64_t n, unsigned k) {
  static const X2nTable table;
  uint32_t p = 1u << 31;  // x^0
  while (n) {
    if (n & 1) p = MultModP(table.entry[k], p);
    n >>= 1;
    ++k;
  }
  return p;
}

}  // namespace

uint32_t Crc32cUpdatePortable(const void* data, size_t size, uint32_t crc) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) crc = (crc >> 8) ^ kCrc32cTable.entry[(crc ^ p[i]) & 0xFFu];
  return crc;
}

uint32_t Crc32cUpdate(const void* data, size_t size, uint32_t crc) {
#ifdef UMBP_CRC32C_X86
  if (kHasSse42) return CrcUpdateHw(static_cast<const uint8_t*>(data), size, crc);
#endif
  return Crc32cUpdatePortable(data, size, crc);
}

uint32_t Crc32cCombine(uint32_t crc_a, uint32_t crc_b, uint64_t len_b) {
  // Appending len_b bytes multiplies A's remainder by x^(8 * len_b); the shift
  // of 3 is the factor of 8.
  return MultModP(X2nModP(len_b, kMaxShift), crc_a) ^ crc_b;
}

}  // namespace mori::umbp
