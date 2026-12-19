#include <sanitizer/common_interface_defs.h>
#include <cstdlib>

// The worker launcher strips TSAN_OPTIONS and directs stderr to /dev/null.
#if defined(__clang__)
#if !__has_feature(thread_sanitizer)
#error "The TSan service tests require an instrumented binary"
#endif
#elif !defined(__SANITIZE_THREAD__)
#error "The TSan service tests require an instrumented binary"
#endif

extern "C" __attribute__((visibility("default"))) const char* __tsan_default_options() {
    return "halt_on_error=1:log_path='" SHIN_TSAN_LOG "'";
}

namespace {
// Keep early defaults, but also set the path explicitly before starting any
// service workers. The probe exercises the runtime's real file writer.
struct ReportPath {
    ReportPath() {
        __sanitizer_set_report_path(SHIN_TSAN_LOG);
        if (std::getenv("SHIN_TSAN_PROBE")) __sanitizer_print_stack_trace();
    }
};
const ReportPath report_path;
} // namespace
