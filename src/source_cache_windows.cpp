#include "source_cache.h"
#include "context_internal.h"
#include "shin/windows/file.h"
#include <system_error>
#include <windows.h>

namespace shin::context {
namespace {
[[noreturn]] void cache_error(const char* code) {
    throw CliError(code, "source-cache", "Private source cache is unavailable or unsafe.",
                   1, false, "Uncached source search remains available; unsafe cache data is not reused.");
}
template<class Action> auto checked(Action&& action, const char* code) {
    try { return action(); }
    catch (const CliError&) { throw; }
    catch (const std::system_error& error) {
        if (error.code().category() == std::system_category() && error.code().value() == ERROR_SHARING_VIOLATION)
            cache_error("source-cache-busy");
        cache_error(code);
    }
    catch (const std::runtime_error&) { cache_error(code); }
}
}
struct SourceCache::Impl {
    std::unique_ptr<windows::PrivateCache> cache;
};
SourceCache::SourceCache(const fs::path& directory, const std::string& key, Open mode)
    : read_only_(mode == Open::existing), impl_(std::make_unique<Impl>()) {
    impl_->cache = checked([&] { return std::make_unique<windows::PrivateCache>(directory, key,
                                   mode == Open::recover, mode != Open::existing); },
                           "source-cache-invalid-directory");
}
SourceCache::~SourceCache() = default;
std::optional<SourceCache::ReaderImage> SourceCache::clone_for_reader(SteadyClock::time_point) const {
    return std::nullopt;
}
bool SourceCache::read_image(const ReadImage& visit) const {
    return checked([&] { return impl_->cache->read_image(maximum_bytes, visit); }, "source-cache-unsafe-file");
}
void SourceCache::save_image(std::size_t size, const WriteImage& produce, Update* update) const {
    if (read_only_) cache_error("source-cache-io");
    if (size > maximum_bytes) cache_error("source-cache-io");
    checked([&] { impl_->cache->save_image(size, produce); }, "source-cache-unsafe-file");
    if (update) *update = {size, 0};
}
}
