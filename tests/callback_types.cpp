#include <mapped_file_io.hpp>
using namespace mapped_file_io;
template <class F, class... A>
concept CanAdd = requires(ReadBatch b, F f, A &&...a) { b.add(f, std::forward<A>(a)...); };
std::error_code scalar(MappedFileBytes, int) noexcept;
std::error_code span_value(MappedFileBytes, std::span<std::byte>) noexcept;
std::error_code shared_value(MappedFileBytes, std::shared_ptr<int>) noexcept;
std::error_code shared_ref(MappedFileBytes, std::shared_ptr<int> &) noexcept;
std::error_code shared_const_ref(MappedFileBytes, const std::shared_ptr<int> &) noexcept;
struct Destructor {
    ~Destructor() {};
};
struct Copy {
    Copy() = default;
    Copy(const Copy &) noexcept {};
};
std::error_code nontrivial_destructor(MappedFileBytes, Destructor) noexcept;
std::error_code nontrivial_copy(MappedFileBytes, Copy) noexcept;
static_assert(CanAdd<decltype(&scalar), int>);
static_assert(CanAdd<decltype(&span_value), std::span<std::byte>>);
static_assert(!CanAdd<decltype(&shared_value), std::shared_ptr<int> &>);
static_assert(!CanAdd<decltype(&nontrivial_destructor), Destructor &>);
static_assert(!CanAdd<decltype(&nontrivial_copy), Copy &>);
static_assert(CanAdd<decltype(&shared_ref), std::shared_ptr<int> &>);
static_assert(CanAdd<decltype(&shared_const_ref), std::shared_ptr<int> &>);
static_assert(!CanAdd<decltype(&shared_const_ref), std::shared_ptr<int>>);
struct MutableCopy {
    MutableCopy() = default;
    MutableCopy(const MutableCopy &) = default;
    MutableCopy(MutableCopy &) { throw 42; }
};
struct MutableCleanupCopy {
    MutableCleanupCopy() = default;
    MutableCleanupCopy(const MutableCleanupCopy &) = default;
    MutableCleanupCopy(MutableCleanupCopy &) noexcept {}
};
std::error_code mutable_copy(MappedFileBytes, MutableCopy) noexcept;
std::error_code mutable_cleanup_copy(MappedFileBytes, MutableCleanupCopy) noexcept;
static_assert(!CanAdd<decltype(&mutable_copy), const MutableCopy &>);
static_assert(!CanAdd<decltype(&mutable_cleanup_copy), const MutableCleanupCopy &>);
int main() {}

struct IntegerLike {
    operator int() const noexcept;
};

template <class T>
concept ReadFile = requires(T t, ReadBatch &b) { run(t, b); };
template <class T>
concept WriteFile = requires(T t, WriteBatch &b) { run(t, b); };
template <class T>
concept AtomicFile = requires(T t, MappedFileBytes bytes) { atomic_overwrite(t, bytes, 0); };
template <class T>
concept BackupFd = requires(T t, WriteBatch &b) { run("path", b, t); };
#ifdef _WIN32
static_assert(!ReadFile<int> && !WriteFile<int> && !AtomicFile<int> && !BackupFd<int>);
#else
static_assert(ReadFile<int> && WriteFile<int> && AtomicFile<int> && BackupFd<int>);
static_assert(ReadFile<IntegerLike> && WriteFile<IntegerLike> && !AtomicFile<IntegerLike> &&
              !BackupFd<IntegerLike>);
#endif
