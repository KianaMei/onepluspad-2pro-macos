// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of the shared read-only retired-fence page ABI (v2) and Turnip lockless poll
// contract, including S6 recovery gating and recovery_epoch per-context loss re-validation.
// Runs standalone without $BUILD; when compiled with -DGPU_TEST_WITH_A830FENCE against PianoA830,
// also exercises A830Fence::setFencePage(), signal(), beginRecovery(), endRecovery(), forceComplete(),
// markLost() and clearLost().
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <atomic>
#include <thread>

#ifdef GPU_TEST_WITH_A830FENCE
#include "A830Fence.h"
#include "A830Irq.h"
#include "Adreno830Status.h"
#else
#ifndef NATIVE_ADRENO_FENCE_PAGE_ABI
#define NATIVE_ADRENO_FENCE_PAGE_ABI 1
enum {
    NativeAdrenoFencePageType = 0x464Eu,
    NativeAdrenoFencePageMagic = (uint32_t)('F') << 24 | (uint32_t)('N') << 16 |
                                 (uint32_t)('C') << 8 | (uint32_t)('1'),
    NativeAdrenoFencePageVersion = 2u,
    NativeAdrenoFenceFlagLost = 1u << 0,
    NativeAdrenoFenceFlagPolling = 1u << 1,
    NativeAdrenoFenceFlagRecovering = 1u << 2,
};
struct NativeAdrenoAbiFencePage {
    uint32_t magic;
    uint32_t version;
    uint32_t retired;
    uint32_t flags;
    uint32_t recovery_epoch;
    uint32_t reserved;
};
#endif
#endif

static_assert(sizeof(NativeAdrenoAbiFencePage) == 24, "NativeAdrenoAbiFencePage must be 24 bytes");
static_assert(offsetof(NativeAdrenoAbiFencePage, magic) == 0, "magic offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, version) == 4, "version offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, retired) == 8, "retired offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, flags) == 12, "flags offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, recovery_epoch) == 16, "recovery_epoch offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, reserved) == 20, "reserved offset");
static_assert(NativeAdrenoFencePageType == 0x464Eu, "fence page selector constant");
static_assert(NativeAdrenoFencePageMagic == 0x464E4331u, "FNC1 magic");

namespace {

// Exact mirror of Turnip's validate + dw_fence_poll_memstore() contract in 0048-turnip-darwin-retired-fence-memstore.patch.
const NativeAdrenoAbiFencePage *validateMappedPage(const void *addr, size_t len)
{
    if (!addr || len < sizeof(NativeAdrenoAbiFencePage))
        return nullptr;
    const auto *fp = static_cast<const NativeAdrenoAbiFencePage *>(addr);
    if (__atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE) != NativeAdrenoFencePageMagic)
        return nullptr;
    if (__atomic_load_n(&fp->version, __ATOMIC_ACQUIRE) != NativeAdrenoFencePageVersion)
        return nullptr;
    return fp;
}

int pollMemstore(const NativeAdrenoAbiFencePage *fp, uint32_t seenEpoch, uint32_t fence)
{
    if (!fp || !fence)
        return -1;
    const uint32_t epoch = __atomic_load_n(&fp->recovery_epoch, __ATOMIC_ACQUIRE);
    if (epoch != seenEpoch)
        return -1;
    if (__atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) != 0)
        return -1;
    const uint32_t retired = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) != 0 ||
        __atomic_load_n(&fp->recovery_epoch, __ATOMIC_ACQUIRE) != epoch)
        return -1;
    return static_cast<int32_t>(retired - fence) >= 0 ? 1 : 0;
}

// Monotonic kernel-side publication matching A830Fence::publishFencePage().
void publishMonotonic(volatile NativeAdrenoAbiFencePage *page, uint32_t seq, uint32_t flags, bool force = false)
{
    if (force) {
        __atomic_store_n(&page->retired, seq, __ATOMIC_RELEASE);
    } else if ((flags & NativeAdrenoFenceFlagRecovering) == 0) {
        uint32_t cur = __atomic_load_n(&page->retired, __ATOMIC_RELAXED);
        while (static_cast<int32_t>(seq - cur) > 0 &&
               !__atomic_compare_exchange_n(&page->retired, &cur, seq, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
    __atomic_store_n(&page->flags, flags, __ATOMIC_RELEASE);
}

void testValidationAndFallback()
{
    NativeAdrenoAbiFencePage page{};
    assert(validateMappedPage(nullptr, 4096) == nullptr);
    assert(validateMappedPage(&page, sizeof(page) - 1) == nullptr);
    assert(validateMappedPage(&page, sizeof(page)) == nullptr); // zero magic

    page.magic = NativeAdrenoFencePageMagic;
    page.version = 1; // v1 incompatible with v2 recovery_epoch contract
    assert(validateMappedPage(&page, 4096) == nullptr);
    page.version = 3; // incompatible future version
    assert(validateMappedPage(&page, 4096) == nullptr);

    page.version = NativeAdrenoFencePageVersion;
    const NativeAdrenoAbiFencePage *fp = validateMappedPage(&page, 4096);
    assert(fp == &page);

    // Null page or fence 0 always falls back to WaitFence (-1).
    assert(pollMemstore(nullptr, 0, 1) == -1);
    assert(pollMemstore(fp, 0, 0) == -1);

    // Lost, polling, and recovering flags force fallback (-1); clearing restores lockless fast path.
    page.retired = 10;
    page.flags = NativeAdrenoFenceFlagLost;
    assert(pollMemstore(fp, 0, 10) == -1);
    assert(pollMemstore(fp, 0, 11) == -1);

    page.flags = NativeAdrenoFenceFlagPolling;
    assert(pollMemstore(fp, 0, 10) == -1);
    assert(pollMemstore(fp, 0, 11) == -1);

    page.flags = NativeAdrenoFenceFlagRecovering;
    assert(pollMemstore(fp, 0, 10) == -1);
    assert(pollMemstore(fp, 0, 11) == -1);

    page.flags = 0;
    assert(pollMemstore(fp, 0, 9) == 1);
    assert(pollMemstore(fp, 0, 10) == 1);
    assert(pollMemstore(fp, 0, 11) == 0);

    // Hang-containment recovery_epoch transition: even after recovery finishes and flags returns to 0
    // with retired advanced past a hung context's fence, any client holding an older epoch MUST fall
    // back to WaitFence so per-context contextLost() is observed rather than returning VK_SUCCESS.
    uint32_t clientEpoch = page.recovery_epoch;
    __atomic_add_fetch(&page.recovery_epoch, 1u, __ATOMIC_ACQ_REL);
    page.flags = NativeAdrenoFenceFlagRecovering;
    assert(pollMemstore(fp, clientEpoch, 10) == -1);

    // Recovery ends: culprit was marked contextLost in kernel, retired advanced to 20, flags cleared.
    page.retired = 20;
    __atomic_add_fetch(&page.recovery_epoch, 1u, __ATOMIC_ACQ_REL);
    page.flags = 0;
    assert(pollMemstore(fp, clientEpoch, 10) == -1);
    assert(pollMemstore(fp, clientEpoch, 20) == -1);

    // Innocent client confirms via WaitFence and resyncs its epoch -> fast path resumes.
    clientEpoch = page.recovery_epoch;
    assert(pollMemstore(fp, clientEpoch, 20) == 1);
    assert(pollMemstore(fp, clientEpoch, 21) == 0);
}

void testSeqnoWraparoundAndMonotonicity()
{
    NativeAdrenoAbiFencePage page{NativeAdrenoFencePageMagic, NativeAdrenoFencePageVersion, 0xFFFFFFFDu, 0u, 0u, 0u};

    // Pending ahead of wrap boundary.
    assert(pollMemstore(&page, 0, 0xFFFFFFFCu) == 1);
    assert(pollMemstore(&page, 0, 0xFFFFFFFDu) == 1);
    assert(pollMemstore(&page, 0, 0xFFFFFFFEu) == 0);
    assert(pollMemstore(&page, 0, 0xFFFFFFFFu) == 0);
    assert(pollMemstore(&page, 0, 0x00000001u) == 0);
    assert(pollMemstore(&page, 0, 0x00000002u) == 0);

    // Stale publication cannot move retired backwards across or before wrap.
    publishMonotonic(&page, 0xFFFFFFF0u, 0u);
    assert(page.retired == 0xFFFFFFFDu);

    // Cross UINT32_MAX -> 0 -> 2.
    publishMonotonic(&page, 0xFFFFFFFFu, 0u);
    assert(pollMemstore(&page, 0, 0xFFFFFFFEu) == 1);
    assert(pollMemstore(&page, 0, 0xFFFFFFFFu) == 1);
    assert(pollMemstore(&page, 0, 0x00000001u) == 0);

    publishMonotonic(&page, 0x00000002u, 0u);
    assert(pollMemstore(&page, 0, 0xFFFFFFFEu) == 1);
    assert(pollMemstore(&page, 0, 0xFFFFFFFFu) == 1);
    assert(pollMemstore(&page, 0, 0x00000001u) == 1);
    assert(pollMemstore(&page, 0, 0x00000002u) == 1);
    assert(pollMemstore(&page, 0, 0x00000003u) == 0);

    // Stale pre-wrap seqno after crossing 0 must not regress retired.
    publishMonotonic(&page, 0xFFFFFFFFu, 0u);
    assert(page.retired == 0x00000002u);

    // Signed 32-bit half-space boundary: retired - fence == 0x7FFFFFFF (retired) vs 0x80000000 (pending).
    publishMonotonic(&page, 0x80000005u, 0u, true);
    assert(pollMemstore(&page, 0, 0x00000006u) == 1);
    assert(pollMemstore(&page, 0, 0x00000005u) == 0);
}

void testReadOnlySharedPageAndConcurrency()
{
    const size_t pageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    assert(pageSize >= 4096);

    // Create a single shared file-backed page mapped RW (kernel) and RO (userspace) to mirror kIOMapReadOnly.
    FILE *tmp = tmpfile();
    assert(tmp != nullptr);
    const int fd = fileno(tmp);
    assert(ftruncate(fd, static_cast<off_t>(pageSize)) == 0);

    void *rwMap = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void *roMap = mmap(nullptr, pageSize, PROT_READ, MAP_SHARED, fd, 0);
    assert(rwMap != MAP_FAILED && roMap != MAP_FAILED);

    auto *kPage = static_cast<volatile NativeAdrenoAbiFencePage *>(rwMap);
    memset(rwMap, 0, pageSize);
    __atomic_store_n(&kPage->version, NativeAdrenoFencePageVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->retired, 0xFFFFF000u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->flags, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->recovery_epoch, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->reserved, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->magic, NativeAdrenoFencePageMagic, __ATOMIC_RELEASE);

    const NativeAdrenoAbiFencePage *uPage = validateMappedPage(roMap, pageSize);
    assert(uPage != nullptr);
    assert(pollMemstore(uPage, 0, 0xFFFFF000u) == 1);
    assert(pollMemstore(uPage, 0, 0xFFFFF001u) == 0);

    // Concurrent monotonic producer (crossing UINT32_MAX) and lockless RO reader.
    constexpr uint32_t kSteps = 100000;
    const uint32_t startSeq = 0xFFFFF000u;
    std::atomic<bool> done{false};
    std::thread reader([&] {
        uint32_t lastSeen = startSeq;
        while (!done.load(std::memory_order_acquire)) {
            const uint32_t r = __atomic_load_n(&uPage->retired, __ATOMIC_ACQUIRE);
            assert(static_cast<int32_t>(r - lastSeen) >= 0);
            if (r != 0)
                assert(pollMemstore(uPage, 0, r) == 1);
            lastSeen = r;
        }
    });

    for (uint32_t i = 1; i <= kSteps; ++i) {
        const uint32_t seq = startSeq + i;
        publishMonotonic(kPage, seq, 0u);
    }
    done.store(true, std::memory_order_release);
    reader.join();

    const uint32_t finalSeq = startSeq + kSteps;
    assert(pollMemstore(uPage, 0, finalSeq) == 1);
    assert(pollMemstore(uPage, 0, finalSeq + 1u) == 0);

    // Verify lost transition immediately propagates to RO mapping.
    __atomic_or_fetch(&kPage->flags, NativeAdrenoFenceFlagLost, __ATOMIC_RELEASE);
    assert(pollMemstore(uPage, 0, finalSeq) == -1);

    assert(munmap(roMap, pageSize) == 0);
    assert(munmap(rwMap, pageSize) == 0);
    fclose(tmp);
}

#ifdef GPU_TEST_WITH_A830FENCE
void testRealA830FencePublication()
{
    uint32_t memptrs[1024]{};
    memptrs[1] = 0xFFFFFFFEu;

    A830Fence fence;
    A830FenceConfig cfg{};
    cfg.memptrs = memptrs;
    cfg.irq = nullptr; // no IRQ -> polling() is true
    assert(fence.start(cfg) == kIOReturnSuccess);

    NativeAdrenoAbiFencePage page{};
    fence.setFencePage(&page);
    assert(validateMappedPage(&page, sizeof(page)) == &page);
    assert(page.retired == 0xFFFFFFFEu);
    assert(page.recovery_epoch == 0u);
    assert((page.flags & NativeAdrenoFenceFlagPolling) != 0);
    assert(pollMemstore(&page, 0, 0xFFFFFFFEu) == -1); // polling falls back

    // Advance memptrs across wraparound and signal.
    __atomic_store_n(&memptrs[1], 0x00000003u, __ATOMIC_RELEASE);
    fence.signal();
    assert(__atomic_load_n(&page.retired, __ATOMIC_ACQUIRE) == 0x00000003u);

    // Recovery begin/end bumps recovery_epoch and preserves/clears Recovering flag cleanly.
    fence.beginRecovery();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);
    assert(__atomic_load_n(&page.recovery_epoch, __ATOMIC_ACQUIRE) == 1u);

    // Force complete during recovery publishes directly while keeping Recovering set.
    fence.forceComplete(0x00000042u);
    assert(__atomic_load_n(&page.retired, __ATOMIC_ACQUIRE) == 0x00000042u);
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    fence.endRecovery(true);
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) == 0);
    assert(__atomic_load_n(&page.recovery_epoch, __ATOMIC_ACQUIRE) == 2u);

    // Lost flag set/clear roundtrip.
    fence.markLost();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) != 0);
    fence.clearLost();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) == 0);

    fence.setFencePage(nullptr);
    fence.stopWatchdog();
}
#endif

} // namespace

int main()
{
    testValidationAndFallback();
    testSeqnoWraparoundAndMonotonicity();
    testReadOnlySharedPageAndConcurrency();
#ifdef GPU_TEST_WITH_A830FENCE
    testRealA830FencePublication();
#endif
    printf("PASS: gpu-retired-fence-memstore (ABI v2, recovery_epoch, wraparound, RO shared page, concurrency%s)\n",
#ifdef GPU_TEST_WITH_A830FENCE
           ", A830Fence"
#else
           ""
#endif
    );
    return 0;
}
