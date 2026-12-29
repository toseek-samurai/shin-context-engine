#pragma once

#include <cstddef>
#include <memory_resource>
#include <new>
#ifdef __APPLE__
#include <sys/mman.h>
#endif

namespace shin::context {

// Large short-lived allocations can remain in the macOS heap throughout
// validation and publication. Release their pages when the owning container
// dies. This resource retains no project data and has no file-backed spill.
inline std::pmr::memory_resource* build_scratch_storage() {
#ifdef __APPLE__
    class Pages final : public std::pmr::memory_resource {
        static constexpr bool large(std::size_t bytes, std::size_t alignment) {
            return bytes >= 128 * 1024 && alignment <= alignof(std::max_align_t);
        }
        void* do_allocate(std::size_t bytes, std::size_t alignment) override {
            if (!large(bytes, alignment)) return std::pmr::new_delete_resource()->allocate(bytes, alignment);
            auto* data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (data == MAP_FAILED) throw std::bad_alloc();
            return data;
        }
        void do_deallocate(void* data, std::size_t bytes, std::size_t alignment) override {
            if (large(bytes, alignment)) munmap(data, bytes);
            else std::pmr::new_delete_resource()->deallocate(data, bytes, alignment);
        }
        bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
    };
    static Pages pages;
    return &pages;
#else
    return std::pmr::new_delete_resource();
#endif
}

}  // namespace shin::context
