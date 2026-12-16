#pragma once
// Small helpers for splitting one large file across threads (docs/changes/SC-33.md).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

// Runs fn(0..tasks-1) on up to `threads` threads (the caller is one of them) and rethrows
// the first exception after every thread has stopped.
template <class F>
void parallelFor(size_t tasks, size_t threads, F&& fn) {
    threads = std::max<size_t>(1, std::min(threads, tasks));
    if (threads == 1) { for (size_t i = 0; i < tasks; ++i) fn(i); return; }
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr failure; std::mutex failureMutex;
    auto work = [&] {
        for (size_t i; !failed && (i = next.fetch_add(1)) < tasks;) {
            try { fn(i); }
            catch (...) { std::lock_guard<std::mutex> lock(failureMutex); if (!failure) failure = std::current_exception(); failed = true; }
        }
    };
    std::vector<std::thread> pool;
    try { for (size_t t = 1; t < threads; ++t) pool.emplace_back(work); }
    catch (...) { failed = true; for (auto& thread : pool) thread.join(); throw; }
    work();
    for (auto& thread : pool) thread.join();
    if (failure) std::rethrow_exception(failure);
}

// Content fingerprint. Up to 1 MiB it is plain FNV-1a; above, FNV-1a over the FNV-1a of each
// 1 MiB block, so blocks hash in parallel. The value never depends on the thread count.
inline uint64_t fnv1a(const char* data, size_t size, uint64_t hash = 14695981039346656037ULL) {
    for (size_t i = 0; i < size; ++i) { hash ^= static_cast<unsigned char>(data[i]); hash *= 1099511628211ULL; }
    return hash;
}
constexpr size_t kFingerprintBlock = size_t(1) << 20;
inline uint64_t fingerprintBytes(const char* data, size_t size, size_t threads = 1) {
    if (size <= kFingerprintBlock) return fnv1a(data, size);
    const size_t blocks = (size + kFingerprintBlock - 1) / kFingerprintBlock;
    std::vector<uint64_t> parts(blocks);
    parallelFor(blocks, threads, [&](size_t i) {
        const size_t start = i * kFingerprintBlock;
        parts[i] = fnv1a(data + start, std::min(kFingerprintBlock, size - start));
    });
    uint64_t hash = fnv1a(reinterpret_cast<const char*>(&size), sizeof size);
    return fnv1a(reinterpret_cast<const char*>(parts.data()), parts.size() * sizeof(uint64_t), hash);
}
