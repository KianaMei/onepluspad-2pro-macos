// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of VirtualGpt (drivers/common/ramblock/VirtualGpt.h): Protective MBR, Primary and
// Backup GPT headers/CRCs, Apple_APFS partition type GUID, cross-boundary read splitting, and UNMAP
// LBA translation/clamping.
//   c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all drivers/common/ramblock/tests/virtual-gpt.cpp -o virtual-gpt && ./virtual-gpt
#include "../VirtualGpt.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static uint32_t headerCrc(const uint8_t hdr[512])
{
  uint8_t copy[92];
  memcpy(copy, hdr, 92);
  memset(copy + 16, 0, 4);
  return persist::crc32(copy, 92);
}

static void checkLayout(uint64_t apfsBlocks)
{
  uint8_t seed[32];
  for (unsigned i = 0; i < 32; ++i) seed[i] = uint8_t(0xa5U ^ (i * 13U));
  VirtualGpt gpt{};
  assert(gpt.init(apfsBlocks, seed));
  assert(gpt.payloadBlocks == apfsBlocks);
  assert(gpt.totalBlocks == VirtualGpt::kHeadBlocks + apfsBlocks + VirtualGpt::kTailBlocks);
  assert((VirtualGpt::kHeadBlocks * 512) % 4096 == 0);
  if ((apfsBlocks * 512) % 4096 == 0) assert((gpt.totalBlocks * 512) % 4096 == 0);

  // LBA 0: Protective MBR.
  uint8_t mbr[512];
  gpt.readSector(0, mbr);
  assert(mbr[0x1fe] == 0x55 && mbr[0x1ff] == 0xaa);
  assert(mbr[0x1be + 4] == 0xee);
  assert(persist::get32(mbr + 0x1be + 8) == 1U);
  const uint32_t wantSpan = (gpt.totalBlocks - 1) > 0xffffffffULL ? 0xffffffffU : uint32_t(gpt.totalBlocks - 1);
  assert(persist::get32(mbr + 0x1be + 12) == wantSpan);

  // LBA 1 (Primary) and LBA totalBlocks-1 (Backup) GPT headers.
  uint8_t pri[512], bak[512];
  gpt.readSector(1, pri);
  gpt.readSector(gpt.totalBlocks - 1, bak);
  assert(!memcmp(pri, "EFI PART", 8) && !memcmp(bak, "EFI PART", 8));
  assert(persist::get32(pri + 8) == 0x00010000U && persist::get32(bak + 8) == 0x00010000U);
  assert(persist::get32(pri + 12) == 92U && persist::get32(bak + 12) == 92U);
  assert(persist::get32(pri + 16) == headerCrc(pri));
  assert(persist::get32(bak + 16) == headerCrc(bak));
  assert(persist::get64(pri + 24) == 1 && persist::get64(pri + 32) == gpt.totalBlocks - 1);
  assert(persist::get64(bak + 24) == gpt.totalBlocks - 1 && persist::get64(bak + 32) == 1);
  assert(persist::get64(pri + 40) == 34 && persist::get64(bak + 40) == 34);
  assert(persist::get64(pri + 48) == gpt.totalBlocks - 34 && persist::get64(bak + 48) == gpt.totalBlocks - 34);
  assert(persist::get64(pri + 72) == 2 && persist::get64(bak + 72) == gpt.totalBlocks - 33);
  assert(persist::get32(pri + 80) == 128 && persist::get32(pri + 84) == 128);
  assert(persist::get32(pri + 88) == persist::get32(bak + 88));
  assert(!memcmp(pri + 56, bak + 56, 16));

  // Verify full 16 KiB primary and backup partition entry arrays match and match ArrayCRC32.
  uint8_t priArr[128 * 128], bakArr[128 * 128];
  const uint64_t bakBase = gpt.totalBlocks - 33;
  for (uint64_t s = 0; s < 32; ++s) {
    gpt.readSector(2 + s, priArr + s * 512);
    gpt.readSector(bakBase + s, bakArr + s * 512);
  }
  assert(!memcmp(priArr, bakArr, sizeof(priArr)));
  assert(persist::crc32(priArr, sizeof(priArr)) == persist::get32(pri + 88));

  // Partition 0: Apple_APFS GUID 7C3457EF-0000-11AA-AA11-00306543ECAC covering [64, 64 + apfsBlocks - 1].
  static const uint8_t wantType[16] = {
    0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
    0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac,
  };
  assert(!memcmp(priArr, wantType, 16));
  assert(memcmp(priArr + 16, pri + 56, 16) != 0);   // unique partition GUID != disk GUID
  assert(persist::get64(priArr + 32) == VirtualGpt::kHeadBlocks);
  assert(persist::get64(priArr + 40) == VirtualGpt::kHeadBlocks + apfsBlocks - 1);
  assert(persist::get64(priArr + 40) <= persist::get64(pri + 48));
}

int main()
{
  // Reject zero and overflow sizes.
  uint8_t zeros[32] = {};
  VirtualGpt bad{};
  assert(!bad.init(0, zeros));
  assert(!bad.init(~0ULL - 10, zeros));

  // All-zero seed must still yield distinct, RFC 4122 non-zero disk and partition GUIDs.
  VirtualGpt zeroSeed{};
  assert(zeroSeed.init(1024, zeros));
  assert(memcmp(zeroSeed.diskGuid, zeroSeed.partGuid, 16) != 0);
  assert((zeroSeed.diskGuid[7] & 0xf0U) == 0x40U && (zeroSeed.diskGuid[8] & 0xc0U) == 0x80U);
  assert((zeroSeed.partGuid[7] & 0xf0U) == 0x40U && (zeroSeed.partGuid[8] & 0xc0U) == 0x80U);

  // Typical 400 GiB Data volume and >2 TiB clamping check.
  checkLayout(1024);
  checkLayout(800ULL * 1024 * 1024);               // ~400 GiB in 512 B sectors
  checkLayout(5ULL * 1024 * 1024 * 1024);          // ~2.5 TiB (exercises MBR 0xFFFFFFFF clamp)

  // Payload range and cross-boundary read splitting.
  VirtualGpt g{};
  assert(g.init(100, zeros));                      // payload [64, 164), total [0, 204)
  assert(!g.isPayloadRange(0, 1));
  assert(!g.isPayloadRange(63, 2));
  assert(g.isPayloadRange(64, 100));
  assert(!g.isPayloadRange(64, 101));
  assert(!g.isPayloadRange(164, 1));

  VirtualGpt::Split s = g.split(0, 204);
  assert(s.headStart == 0 && s.headCount == 64);
  assert(s.payloadStart == 0 && s.payloadCount == 100);
  assert(s.tailStart == 164 && s.tailCount == 40);

  s = g.split(60, 10);
  assert(s.headStart == 60 && s.headCount == 4);
  assert(s.payloadStart == 0 && s.payloadCount == 6);
  assert(s.tailCount == 0);

  s = g.split(160, 10);
  assert(s.headCount == 0);
  assert(s.payloadStart == 96 && s.payloadCount == 4);
  assert(s.tailStart == 164 && s.tailCount == 6);

  // UNMAP translation and clamping: never unmap GPT sectors, preserve exact payload offsets.
  uint64_t a = 0, n = 0;
  assert(!g.translateUnmap(0, 64, &a, &n));
  assert(!g.translateUnmap(164, 40, &a, &n));
  assert(!g.translateUnmap(0, 0, &a, &n));
  assert(!g.translateUnmap(204, 1, &a, &n));
  assert(g.translateUnmap(64, 8, &a, &n) && a == 0 && n == 8);
  assert(g.translateUnmap(60, 12, &a, &n) && a == 0 && n == 8);
  assert(g.translateUnmap(160, 10, &a, &n) && a == 96 && n == 4);
  assert(g.translateUnmap(0, 204, &a, &n) && a == 0 && n == 100);

  std::puts("virtual-gpt: ok");
  return 0;
}
