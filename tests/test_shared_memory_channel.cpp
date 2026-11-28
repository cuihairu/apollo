// SharedMemoryRingBuffer regressions (audit P0#4 fix, 2026-11-12).
// (1) Non-atomic allocate+memcpy+commit -> torn concurrent writes (write()
//     serializes on writeMutex_, FlatBufferChannel::send now goes via write()).
// (2) open() did not validate capacity -> read/write ends addressed out of
//     bounds using their own size. (3) Off-by-one at the wrap boundary
//     (readPos==totalSize, an exact boundary touch, was wrongly rejected).
#include "apollo/ipc/shared_memory_channel.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

namespace {

using apollo::ipc::SharedMemoryRingBuffer;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// write()/read()/consume() basic loop + type propagation + oversize rejection
bool test_write_read_roundtrip() {
    SharedMemoryRingBuffer buf("/apollo_p04_roundtrip", 4096);
    TEST_ASSERT(buf.create(), "create");
    TEST_ASSERT(buf.isValid(), "valid");

    const char payload[] = "apollo-shm-payload-0123456789";
    TEST_ASSERT(buf.write(payload, sizeof(payload), 42), "write");
    TEST_ASSERT(buf.count() == 1, "count 1");
    TEST_ASSERT(!buf.isEmpty(), "not empty");

    SharedMemoryRingBuffer::ReadResult r{};
    TEST_ASSERT(buf.read(r), "read");
    TEST_ASSERT(r.size == sizeof(payload), "size matches");
    TEST_ASSERT(r.type == 42, "type matches");
    TEST_ASSERT(r.timestamp != 0, "timestamp set");
    TEST_ASSERT(std::memcmp(r.data, payload, sizeof(payload)) == 0, "payload intact");

    buf.consume();
    TEST_ASSERT(buf.isEmpty(), "empty after consume");
    TEST_ASSERT(buf.count() == 0, "count 0 after consume");

    // Oversize: rejected with state unchanged
    std::vector<char> big(8192, 'x');
    TEST_ASSERT(!buf.write(big.data(), big.size(), 1), "oversize write rejected");
    TEST_ASSERT(buf.isEmpty(), "state unchanged after reject");
    return true;
}

// audit P0#4(2): opening a same-name channel with a mismatched capacity must
// be rejected (otherwise the two ends address by their own size -> out-of-bounds
// writes / SIGBUS). Before the fix open() only checked magic, not capacity.
bool test_open_capacity_mismatch_rejected() {
    SharedMemoryRingBuffer server("/apollo_p04_capmis", 4096);
    TEST_ASSERT(server.create(), "server create 4096");

    SharedMemoryRingBuffer clientWrong("/apollo_p04_capmis", 8192);
    TEST_ASSERT(!clientWrong.open(), "open with wrong capacity rejected");
    TEST_ASSERT(!clientWrong.isValid(), "wrong-capacity open leaves invalid");

    SharedMemoryRingBuffer clientRight("/apollo_p04_capmis", 4096);
    TEST_ASSERT(clientRight.open(), "open with matching capacity ok");
    return true;
}

// audit P0#4(3): off-by-one at the wrap boundary -- readPos == totalSize
// (exact boundary touch) must permit wrap-around writes. With a 4096 capacity
// and two 16+2040=2056 messages: after writing and consuming A,
// readPos=writePos=2056; writing B wraps and totalSize(2056)==readPos(2056),
// which the old `<=` check wrongly rejected.
bool test_wrap_boundary_exact_fit() {
    constexpr size_t kCap = 4096;
    constexpr size_t kMsg = 2040;  // 16 + 2040 = 2056
    static_assert(sizeof(SharedMemoryRingBuffer::MessageBlock) == 16,
                  "boundary arithmetic assumes 16-byte MessageBlock");
    SharedMemoryRingBuffer buf("/apollo_p04_wrap", kCap);
    TEST_ASSERT(buf.create(), "create");

    std::vector<char> a(kMsg, 'A'), b(kMsg, 'B');
    TEST_ASSERT(buf.write(a.data(), a.size(), 1), "write A");
    {
        SharedMemoryRingBuffer::ReadResult r{};
        TEST_ASSERT(buf.read(r), "read A");
        TEST_ASSERT(r.size == kMsg && r.type == 1, "A header");
        TEST_ASSERT(std::memcmp(r.data, a.data(), a.size()) == 0, "A payload");
        buf.consume();
    }
    TEST_ASSERT(buf.isEmpty(), "empty before wrap write");

    TEST_ASSERT(buf.write(b.data(), b.size(), 2),
                "write B wraps at exact boundary (old <= check rejected)");
    {
        SharedMemoryRingBuffer::ReadResult r{};
        TEST_ASSERT(buf.read(r), "read B after wrap");
        TEST_ASSERT(r.size == kMsg && r.type == 2, "B header");
        TEST_ASSERT(std::memcmp(r.data, b.data(), b.size()) == 0, "B payload");
        buf.consume();
    }
    TEST_ASSERT(buf.isEmpty() && buf.count() == 0, "drained after wrap");
    return true;
}

// audit P0#4(1) core: concurrent write() from multiple writers. Before the fix,
// allocate/commit each did a relaxed read of writePos -> multiple writers took
// the same slot, overlapping memcpy and torn publication. After the fix the
// whole path holds writeMutex_ for serialization, and every message is intact
// (size matches its fill pattern one-to-one). Single reader follows the
// channel's single-consumer contract.
bool test_multi_writer_no_tear() {
    constexpr size_t kCap = 128 * 1024;
    constexpr int kWriters = 4;
    constexpr int kMsgsPerWriter = 400;
    const size_t sizes[kWriters] = {128, 192, 256, 320};  // distinct size + fill pattern per writer
    const char fills[kWriters] = {0x11, 0x22, 0x33, 0x44};

    SharedMemoryRingBuffer buf("/apollo_p04_multi", kCap);
    TEST_ASSERT(buf.create(), "create");

    std::atomic<int> consumed{0};
    std::atomic<bool> stopReader{false};
    std::atomic<bool> readerOk{true};

    std::thread reader([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        const int expected = kWriters * kMsgsPerWriter;
        while (consumed.load() < expected) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::cerr << "reader deadline: consumed=" << consumed.load()
                          << "/" << expected << std::endl;
                readerOk = false; break;
            }
            SharedMemoryRingBuffer::ReadResult r{};
            if (!buf.read(r)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            bool ok = false;
            for (int w = 0; w < kWriters; ++w) {
                if (r.size == sizes[w]) {
                    const auto* p = static_cast<const char*>(r.data);
                    ok = true;
                    for (size_t i = 0; i < r.size; ++i) {
                        if (p[i] != fills[w]) { ok = false; break; }
                    }
                    break;
                }
            }
            if (!ok) {  // tear/overlap -> size/fill-pattern mismatch
                const auto* p = static_cast<const unsigned char*>(r.data);
                std::cerr << "tear: size=" << r.size << " type=" << r.type
                          << " byte0=" << (r.size ? (int)p[0] : -1)
                          << " byte1=" << (r.size > 1 ? (int)p[1] : -1)
                          << " consumed=" << consumed.load() << std::endl;
                readerOk = false; break;
            }
            buf.consume();
            consumed.fetch_add(1);
        }
        stopReader = true;
    });

    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            std::vector<char> msg(sizes[w], fills[w]);
            for (int i = 0; i < kMsgsPerWriter && readerOk.load(); ++i) {
                while (!buf.write(msg.data(), msg.size(), static_cast<uint32_t>(w + 1))) {
                    if (!readerOk.load() || stopReader.load()) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });
    }
    for (auto& t : writers) t.join();
    reader.join();

    TEST_ASSERT(readerOk.load(), "reader validated all messages intact (tear/overlap would fail)");
    TEST_ASSERT(consumed.load() == kWriters * kMsgsPerWriter, "all messages delivered");
    TEST_ASSERT(buf.isEmpty() && buf.count() == 0, "buffer drained");
    return true;
}

// Same root as audit P0#4(3) (reproduced under concurrent stress): when a
// message exactly fills capacity, the writer's commit and reader's consume
// must agree on the wrap convention (both go back to 0). Old commit set
// totalSize while the reader set 0: the writer's next message landed at
// totalSize, but the reader reread stale bytes from the previous lap starting
// at 0 and overran the writer's frontier, tearing subsequent messages.
bool test_exact_fill_wrap_consistency() {
    // Scenario 1: a single message exactly fills the ring (4096 = 16 + 4080),
    // two write/read laps
    {
        SharedMemoryRingBuffer buf("/apollo_p04_exact1", 4096);
        TEST_ASSERT(buf.create(), "create");
        std::vector<char> a(4080, 'a'), b(4080, 'b');
        TEST_ASSERT(buf.write(a.data(), a.size(), 1), "write full-ring A");
        SharedMemoryRingBuffer::ReadResult r{};
        TEST_ASSERT(buf.read(r), "read A");
        TEST_ASSERT(r.size == a.size() && std::memcmp(r.data, a.data(), a.size()) == 0,
                    "A intact");
        buf.consume();
        TEST_ASSERT(buf.isEmpty(), "empty after A");
        TEST_ASSERT(buf.write(b.data(), b.size(), 2), "write B after exact fill");
        TEST_ASSERT(buf.read(r), "read B");
        TEST_ASSERT(r.size == b.size() && r.type == 2 &&
                    std::memcmp(r.data, b.data(), b.size()) == 0, "B intact");
        buf.consume();
        TEST_ASSERT(buf.isEmpty(), "empty after B");
    }
    // Scenario 2: the tail message exactly hits capacity (2016+2080=4096),
    // then write/read C. If the wrap convention splits, C lands at 2080 while
    // the reader is at 0 and reads stale bytes of A.
    {
        SharedMemoryRingBuffer buf("/apollo_p04_exact2", 4096);
        TEST_ASSERT(buf.create(), "create");
        std::vector<char> a(2000, 'a'), b(2064, 'b'), c(2000, 'c');
        TEST_ASSERT(buf.write(a.data(), a.size(), 1), "write A");
        {
            SharedMemoryRingBuffer::ReadResult r{};
            TEST_ASSERT(buf.read(r), "read A");
            TEST_ASSERT(std::memcmp(r.data, a.data(), a.size()) == 0, "A intact");
            buf.consume();
        }
        TEST_ASSERT(buf.write(b.data(), b.size(), 2), "write B exact-fills tail");
        {
            SharedMemoryRingBuffer::ReadResult r{};
            TEST_ASSERT(buf.read(r), "read B");
            TEST_ASSERT(r.type == 2 && std::memcmp(r.data, b.data(), b.size()) == 0,
                        "B intact");
            buf.consume();
        }
        TEST_ASSERT(buf.isEmpty(), "empty after B");
        TEST_ASSERT(buf.write(c.data(), c.size(), 3), "write C after tail exact fill");
        SharedMemoryRingBuffer::ReadResult r{};
        TEST_ASSERT(buf.read(r), "read C");
        TEST_ASSERT(r.type == 3 && std::memcmp(r.data, c.data(), c.size()) == 0,
                    "C intact (wrap convention split would return stale A bytes)");
        buf.consume();
        TEST_ASSERT(buf.isEmpty() && buf.count() == 0, "drained");
    }
    return true;
}

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
    run("test_write_read_roundtrip", test_write_read_roundtrip);
    run("test_open_capacity_mismatch_rejected", test_open_capacity_mismatch_rejected);
    run("test_wrap_boundary_exact_fit", test_wrap_boundary_exact_fit);
    run("test_exact_fill_wrap_consistency", test_exact_fill_wrap_consistency);
    run("test_multi_writer_no_tear", test_multi_writer_no_tear);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
