
#include <atomic>
#include <new>
#include <cstdlib>
#include <cstdio>
namespace allocation_probe {
std::atomic<bool> enabled{false}, fail{false};
std::atomic<std::size_t> calls{0}, bytes{0}, failures{0};
void start(bool failure = false) {
    calls = 0;
    bytes = 0;
    failures = 0;
    fail = failure;
    enabled = true;
}
void stop() {
    enabled = false;
    fail = false;
}
} // namespace allocation_probe
void *operator new(std::size_t n) {
    if (allocation_probe::enabled) {
        ++allocation_probe::calls;
        allocation_probe::bytes += n;
        if (allocation_probe::fail.exchange(false)) {
            ++allocation_probe::failures;
            throw std::bad_alloc();
        }
    }
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
void require(bool ok, const char *what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(2);
    }
}
void registry() {
    auto &state = owner_borrowed_admissions();
    require(state.active.empty() && state.active.capacity() == 0, "fresh registry");
    allocation_probe::start();
    require(!acquire_owner_borrowed(1, 1, false), "first identity");
    allocation_probe::stop();
    require(allocation_probe::calls == 1, "first growth");
    const auto first_capacity = state.active.capacity();
    for (std::uint64_t i = 2; i <= first_capacity; ++i)
        require(!acquire_owner_borrowed(1, i, false), "fill first capacity");
    allocation_probe::start(true);
    auto error = acquire_owner_borrowed(1, first_capacity + 1, false);
    allocation_probe::stop();
    require(error == ENOMEM && allocation_probe::failures == 1 && state.active.size() == first_capacity,
            "failed growth is atomic");
    require(acquire_owner_borrowed(1, 1, false) == EAGAIN, "existing admission retained after failure");
    release_owner_borrowed(1, 1);
    allocation_probe::start(true);
    require(!acquire_owner_borrowed(1, first_capacity + 1, false), "reuse freed slot");
    allocation_probe::stop();
    require(allocation_probe::calls == 0, "reuse does not allocate");
    for (std::uint64_t i = 2; i <= first_capacity + 1; ++i)
        release_owner_borrowed(1, i);
    require(state.active.empty(), "registry empty after first cycle");
    for (std::uint64_t i = 1; i <= 65; ++i)
        require(!acquire_owner_borrowed(2, i, false), "grow above pool capacity");
    const auto high_water = state.active.capacity();
    for (std::uint64_t i = 66; i <= high_water; ++i)
        require(!acquire_owner_borrowed(2, i, false), "fill high water");
    allocation_probe::start(true);
    error = acquire_owner_borrowed(2, high_water + 1, false);
    allocation_probe::stop();
    require(error == ENOMEM && state.active.size() == high_water && allocation_probe::failures == 1,
            "high-water growth failure");
    release_owner_borrowed(2, 33);
    allocation_probe::start(true);
    require(!acquire_owner_borrowed(2, high_water + 1, false), "middle slot reused");
    allocation_probe::stop();
    require(allocation_probe::calls == 0, "middle reuse no allocation");
    for (std::uint64_t i = 1; i <= high_water + 1; ++i)
        if (i != 33)
            require(acquire_owner_borrowed(2, i, false) == EAGAIN, "swap/pop preserves other identities");
    std::atomic<bool> started{false}, acquired{false};
    int waited = -1;
    std::thread waiter([&] {
        started = true;
        waited = acquire_owner_borrowed(2, 17, true);
        acquired = true;
        if (!waited)
            release_owner_borrowed(2, 17);
    });
    while (!started) {
    };
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    require(!acquired, "waiter blocked");
    release_owner_borrowed(2, 18);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    require(!acquired, "unrelated release does not grant token");
    release_owner_borrowed(2, 17);
    waiter.join();
    require(!waited && acquired, "matching release wakes waiter");
    allocation_probe::start(true);
    for (std::uint64_t i = 1; i <= high_water + 1; ++i)
        if (i != 17 && i != 18 && i != 33)
            release_owner_borrowed(2, i);
    allocation_probe::stop();
    require(allocation_probe::calls == 0 && state.active.empty() && state.active.capacity() == high_water,
            "release retains high-water capacity without allocation");
    for (unsigned round = 0; round < 100; ++round) {
        allocation_probe::start(true);
        require(!acquire_owner_borrowed(3, round, false), "warm new identity");
        release_owner_borrowed(3, round);
        allocation_probe::stop();
        require(!allocation_probe::calls, "warm admissions no allocation");
    }
    std::puts(
        "PASS registry growth failure, active preservation, middle swap/pop, matching wakeup, capacity reuse");
}
void staging() {
    WritePlan empty;
    allocation_probe::start(true);
    auto zero = staged_layout(empty);
    allocation_probe::stop();
    require(!allocation_probe::calls && zero.pieces().empty() && zero.dirty == 0, "zero staging no allocation");
    std::array<std::byte, 8> payload{};
    WritePlan one;
    one.inline_write = true;
    one.single[0] = {7, payload, 0};
    allocation_probe::start(true);
    auto single = staged_layout(one);
    allocation_probe::stop();
    require(!allocation_probe::calls && single.pieces().size() == 1 && single.dirty == 8,
            "single staging inline");
    auto moved = std::move(single);
    single.single[0].output = 999;
    require(moved.pieces().data() == moved.single.data() && moved.pieces()[0].output == 7 &&
                moved.pieces()[0].payload == payload.data(),
            "moved single span refers to destination");
    WritePlan move;
    move.moves.push_back({3, 11, 9});
    auto move_layout = staged_layout(move);
    require(move_layout.pieces().size() == 1 && move_layout.pieces()[0].original == 3 && move_layout.dirty == 9,
            "one move inline");
    WritePlan clear;
    clear.zeroes.push_back({20, 24});
    auto clear_layout = staged_layout(clear);
    require(clear_layout.pieces().size() == 1 && !clear_layout.pieces()[0].payload &&
                !clear_layout.pieces()[0].original && clear_layout.dirty == 4,
            "one zero inline");
    WritePlan many;
    many.writes.push_back({0, payload, 0});
    many.writes.push_back({16, payload, 1});
    many.moves.push_back({32, 24, 8});
    many.zeroes.push_back({32, 40});
    allocation_probe::start();
    auto multi = staged_layout(many);
    allocation_probe::stop();
    require(allocation_probe::calls == 1 && allocation_probe::bytes == 4 * sizeof(StagedPiece),
            "exact multi-piece reservation");
    require(multi.pieces().size() == 4 && multi.dirty == 32, "multi staging shape");
    for (std::size_t i = 0; i < 4; ++i)
        require(multi.pieces()[i].scratch == i * 8, "scratch offsets preserved");
    auto moved_multi = std::move(multi);
    require(moved_multi.pieces().data() == moved_multi.multiple.data() && moved_multi.pieces().size() == 4,
            "moved multi span");
    allocation_probe::start(true);
    auto error = detail::as_error_code([&]() -> std::error_code {
        auto rejected = staged_layout(many);
        (void)rejected;
        return {};
    });
    allocation_probe::stop();
    require(error == std::errc::not_enough_memory && allocation_probe::failures == 1,
            "staging allocation failure returns error");
    std::puts("PASS zero/single/multi staging, move-safe spans, exact reservation and allocation failure");
}
int run_fixture(int, char **) {
    registry();
    staging();
    return 0;
}
