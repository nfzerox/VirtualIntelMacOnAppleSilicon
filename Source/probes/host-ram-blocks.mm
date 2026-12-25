#include "apple-gfx-arm64-bridge.mm"
#include <sys/mman.h>
#include <thread>
#include <random>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static uint8_t *ram(uint64_t n) { return (uint8_t *)mmap(0, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); }
int main() { @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    const uint64_t low = 512ull << 20, high = (256ull << 20) + 5 * kHostPageSize + kGuestPageSize;
    AppleGFXArm64RAMRegion regions[] = {{0, low, ram(low)}, {4ull << 30, high, ram(high)}};
    apple_gfx_arm64_register_ram(2, regions, device);
    auto host = [&](uint64_t pa) { return pa < low ? regions[0].host + pa : regions[1].host + (pa - (4ull << 30)); };
    id<MTLBuffer> b; NSUInteger off; uint8_t *h; uint64_t take;
    CHECK(!resolve_metal_chunk(low, 4096, &b, &off, &h, &take));
    CHECK(!resolve_metal_chunk((4ull << 30) + (high & ~kHostPageMask), 4096, &b, &off, &h, &take));
    CHECK(resolve_metal_chunk((4ull << 30) + (high & ~kHostPageMask) - 4096, 4096, &b, &off, &h, &take) && take == 4096 && b.length == 5 * kHostPageSize % kMetalChunkSize);
    CHECK(resolve_metal_chunk(kMetalChunkSize - 4096, 8192, &b, &off, &h, &take) && take == 4096);
    std::vector<uint64_t> pages; std::mt19937_64 rng(3);
    for (uint64_t p = 0; p < low / 4096; p++) pages.push_back(p * 4096);
    for (uint64_t p = 0; p < (high & ~kHostPageMask) / 4096; p++) pages.push_back((4ull << 30) + p * 4096);
    std::shuffle(pages.begin(), pages.end(), rng); pages.resize(4096);
    std::vector<std::vector<void *>> seen(8); std::vector<std::thread> threads;
    for (auto &s : seen) threads.emplace_back([&] { for (uint64_t pa : pages) { id<MTLBuffer> x; NSUInteger o; uint8_t *y; uint64_t t;
        s.push_back(resolve_metal_chunk(pa, 4096, &x, &o, &y, &t) && y == host(pa) && (uint8_t *)x.contents + o == y ? (void *)x : nullptr); } });
    for (auto &t : threads) t.join();
    for (auto &s : seen) for (size_t i = 0; i < pages.size(); i++) CHECK(s[i] && s[i] == seen[0][i]);
    id<MTLBuffer> src = [device newBufferWithLength:16 << 20 options:0]; uint32_t *w = (uint32_t *)src.contents;
    for (uint32_t i = 0; i < 4 << 20; i++) w[i] = i * 2654435761u | 1;
    id<MTLCommandQueue> q = [device newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    for (size_t i = 0; i < pages.size(); i++) { CHECK(resolve_metal_chunk(pages[i], 4096, &b, &off, &h, &take));
        [e copyFromBuffer:src sourceOffset:i * 4096 toBuffer:b destinationOffset:off size:4096]; }
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; CHECK(cb.status == MTLCommandBufferStatusCompleted);
    for (size_t i = 0; i < pages.size(); i++) CHECK(!memcmp(host(pages[i]), (uint8_t *)src.contents + i * 4096, 4096));
    std::sort(pages.begin(), pages.end()); uint64_t dirty = 0;
    for (auto &r : regions) for (uint64_t i = 0; i < r.length; i += 4096) dirty += *(uint32_t *)(r.host + i) != 0;
    CHECK(dirty == pages.size());
    printf("ok: 4096 scattered pages, %zu threads, GPU copy exact\n", threads.size());
} }
