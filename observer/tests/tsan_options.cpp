// The worker launcher strips TSAN_OPTIONS and directs stderr to /dev/null.
// Use the runtime's defaults hook so each worker writes its own report.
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
