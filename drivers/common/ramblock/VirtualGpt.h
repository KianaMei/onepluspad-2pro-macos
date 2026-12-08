// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Synthesized UEFI 2.10 Protective MBR + Primary/Backup GPT wrapping a bare APFS Data container
// without altering the underlying seed, persistent overlay, or UFS partition layout.
//
// Why this exists: macOS Storage.appex (DisksController) calls [DMManager partitionChildrenForDisk:]
// on each top-level disk and skips any whole disk with 0 partition children before querying DMAPFS.
// Presenting a read-only single-partition GPT (type Apple_APFS, 7C3457EF-0000-11AA-AA11-00306543ECAC)
// lets IOGUIDPartitionScheme attach diskXs1 -> AppleAPFSContainerScheme -> Data, while keeping the
// APFS payload 4 KiB-aligned at LBA 64 (byte offset 32768) and leaving all on-disk bytes untouched.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "PersistOverlay.h"

struct VirtualGpt {
  static constexpr uint32_t kSectorBytes = 512;
  static constexpr uint64_t kHeaderLba = 1;
  static constexpr uint64_t kEntryLba = 2;
  static constexpr uint32_t kEntryCount = 128;
  static constexpr uint32_t kEntrySize = 128;
  static constexpr uint64_t kEntrySectors = (uint64_t(kEntryCount) * kEntrySize) / kSectorBytes;  // 32
  static constexpr uint64_t kFirstUsableLba = kEntryLba + kEntrySectors;                          // 34
  // 4 KiB-aligned prefix (32 KiB = 8 pages) and suffix (20 KiB = 5 pages, >= 33 backup GPT sectors).
  static constexpr uint64_t kHeadBlocks = 64;
  static constexpr uint64_t kTailBlocks = 40;

  struct Split {
    uint64_t headStart, headCount;
    uint64_t payloadStart, payloadCount;
    uint64_t tailStart, tailCount;
  };

  uint64_t payloadBlocks = 0;
  uint64_t totalBlocks = 0;
  uint8_t diskGuid[16] = {};
  uint8_t partGuid[16] = {};
  uint8_t entry0[kEntrySize] = {};
  uint32_t entryArrayCrc = 0;

  static void makeGuidFromSeed(const uint8_t raw[16], uint8_t out[16])
  {
    memcpy(out, raw, 16);
    // RFC 4122 v4 version/variant in UEFI mixed-endian layout (Data3 high byte at [7], clock_seq_hi at [8]).
    out[7] = uint8_t((out[7] & 0x0fU) | 0x40U);
    out[8] = uint8_t((out[8] & 0x3fU) | 0x80U);
  }

  bool init(uint64_t apfsBlocks, const uint8_t seedHash[32])
  {
    if (!apfsBlocks || apfsBlocks > (~0ULL - kHeadBlocks - kTailBlocks)) return false;
    payloadBlocks = apfsBlocks;
    totalBlocks = kHeadBlocks + apfsBlocks + kTailBlocks;
    makeGuidFromSeed(seedHash, diskGuid);
    makeGuidFromSeed(seedHash + 16, partGuid);
    if (!memcmp(diskGuid, partGuid, 16)) partGuid[0] ^= 0x5aU;

    // Partition Entry 0: Apple_APFS (7C3457EF-0000-11AA-AA11-00306543ECAC) in UEFI mixed-endian order.
    static constexpr uint8_t kAppleApfsTypeGuid[16] = {
      0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
      0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac,
    };
    memset(entry0, 0, sizeof(entry0));
    memcpy(entry0, kAppleApfsTypeGuid, 16);
    memcpy(entry0 + 16, partGuid, 16);
    persist::put64(entry0 + 32, kHeadBlocks);
    persist::put64(entry0 + 40, kHeadBlocks + payloadBlocks - 1);
    persist::put64(entry0 + 48, 0);
    static constexpr char kLabel[] = "Apple_APFS";
    for (size_t i = 0; i < sizeof(kLabel) - 1; ++i) entry0[56 + i * 2] = uint8_t(kLabel[i]);

    // Precompute CRC32 across all 128 entries (entry 0 followed by 127 zero entries).
    uint32_t crc = persist::crc32(entry0, sizeof(entry0));
    static const uint8_t zeroEntry[kEntrySize] = {};
    for (uint32_t i = 1; i < kEntryCount; ++i) crc = persist::crc32(zeroEntry, sizeof(zeroEntry), crc);
    entryArrayCrc = crc;
    return true;
  }

  bool isPayloadRange(uint64_t block, uint64_t count) const
  {
    return count && block >= kHeadBlocks && block - kHeadBlocks < payloadBlocks &&
           count <= payloadBlocks - (block - kHeadBlocks);
  }

  Split split(uint64_t block, uint64_t count) const
  {
    Split s = {};
    if (!count || block >= totalBlocks || count > totalBlocks - block) return s;
    const uint64_t payloadEnd = kHeadBlocks + payloadBlocks;
    uint64_t cur = block, rem = count;
    if (cur < kHeadBlocks) {
      const uint64_t take = rem < kHeadBlocks - cur ? rem : kHeadBlocks - cur;
      s.headStart = cur;
      s.headCount = take;
      cur += take;
      rem -= take;
    }
    if (rem && cur < payloadEnd) {
      const uint64_t take = rem < payloadEnd - cur ? rem : payloadEnd - cur;
      s.payloadStart = cur - kHeadBlocks;
      s.payloadCount = take;
      cur += take;
      rem -= take;
    }
    if (rem) {
      s.tailStart = cur;
      s.tailCount = rem;
    }
    return s;
  }

  // Clamp a virtual-disk UNMAP extent to the APFS payload and translate to 0-based APFS sectors.
  bool translateUnmap(uint64_t block, uint64_t count, uint64_t *apfsStart, uint64_t *apfsCount) const
  {
    *apfsStart = 0;
    *apfsCount = 0;
    if (!count || block >= totalBlocks || count > totalBlocks - block) return false;
    const uint64_t end = block + count;
    const uint64_t lo = block > kHeadBlocks ? block : kHeadBlocks;
    const uint64_t payloadEnd = kHeadBlocks + payloadBlocks;
    const uint64_t hi = end < payloadEnd ? end : payloadEnd;
    if (lo >= hi) return false;
    *apfsStart = lo - kHeadBlocks;
    *apfsCount = hi - lo;
    return true;
  }

  void writeHeaderSector(uint8_t out[kSectorBytes], bool backup) const
  {
    memset(out, 0, kSectorBytes);
    const uint64_t lastLba = totalBlocks - 1;
    const uint64_t backupEntryLba = totalBlocks - 1 - kEntrySectors;
    memcpy(out, "EFI PART", 8);
    persist::put32(out + 8, 0x00010000U);                           // Revision 1.0
    persist::put32(out + 12, 92U);                                  // HeaderSize
    persist::put32(out + 16, 0U);                                   // HeaderCRC32 placeholder
    persist::put32(out + 20, 0U);                                   // Reserved
    persist::put64(out + 24, backup ? lastLba : kHeaderLba);        // MyLBA
    persist::put64(out + 32, backup ? kHeaderLba : lastLba);        // AlternateLBA
    persist::put64(out + 40, kFirstUsableLba);                      // FirstUsableLBA
    persist::put64(out + 48, backupEntryLba - 1);                   // LastUsableLBA
    memcpy(out + 56, diskGuid, 16);                                 // DiskGUID
    persist::put64(out + 72, backup ? backupEntryLba : kEntryLba);  // PartitionEntryLBA
    persist::put32(out + 80, kEntryCount);                          // NumberOfPartitionEntries
    persist::put32(out + 84, kEntrySize);                           // SizeOfPartitionEntry
    persist::put32(out + 88, entryArrayCrc);                        // PartitionEntryArrayCRC32
    persist::put32(out + 16, persist::crc32(out, 92));
  }

  void readSector(uint64_t lba, uint8_t out[kSectorBytes]) const
  {
    memset(out, 0, kSectorBytes);
    if (!totalBlocks || lba >= totalBlocks) return;
    if (lba == 0) {
      // UEFI 2.10 Table 5-4 Protective MBR.
      uint8_t *e = out + 0x1be;
      e[0] = 0x00;
      e[1] = 0x00; e[2] = 0x02; e[3] = 0x00;                        // StartingCHS = LBA 1
      e[4] = 0xee;                                                  // OSType = GPT Protective
      e[5] = 0xff; e[6] = 0xff; e[7] = 0xff;                        // EndingCHS
      persist::put32(e + 8, 1U);                                    // StartingLBA = 1
      const uint64_t span = totalBlocks - 1;
      persist::put32(e + 12, span > 0xffffffffULL ? 0xffffffffU : uint32_t(span));
      out[0x1fe] = 0x55;
      out[0x1ff] = 0xaa;
      return;
    }
    if (lba == kHeaderLba) {
      writeHeaderSector(out, false);
      return;
    }
    const uint64_t backupEntryLba = totalBlocks - 1 - kEntrySectors;
    if (lba == kEntryLba || lba == backupEntryLba) {
      memcpy(out, entry0, sizeof(entry0));
      return;
    }
    if (lba == totalBlocks - 1) {
      writeHeaderSector(out, true);
      return;
    }
  }
};
