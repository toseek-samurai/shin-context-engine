#pragma once

#include "context_internal.h"
#include "generated_io.h"
#include "source_discovery.h"

#include <chrono>

namespace shin::context::discovery_test {
inline void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<typename Callback> void rejected(Callback callback, const std::string& code = "") {
    try { callback(); } catch (const CliError& error) {
        expect(code.empty() || error.code() == code, "unexpected refusal code");
        return;
    }
    throw std::runtime_error("expected source discovery refusal");
}
class Fixture {
public:
    explicit Fixture(const fs::path& parent) : base(parent / ("source-discovery-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()))) {
        options.root = fs::absolute(base / "root");
        options.out_root = fs::absolute(base / "index");
        options.profile.id = "source-discovery-fixture";
        options.profile.config_hash = "source-discovery-fixture-v1";
        options.profile.root_files = {"README.md"};
        options.profile.source_fact_roots = {"src"};
        options.profile.source_fact_extensions = {".cpp", ".sql", ".rsx"};
        options.profile.source_fact_extractors = {"language"};
        options.profile.source_fact_max_file_bytes = 2 * 1024 * 1024;
        write("README.md", "# Authentication boundary reference\n\nneedleExactMarker document only.\n");
    }
    ~Fixture() { std::error_code error; fs::remove_all(base, error); }
    void write(const std::string& path, const std::string& text) {
        fs::create_directories((options.root / path).parent_path());
        std::ofstream stream(options.root / path, std::ios::binary);
        stream << text;
        stream.close();
        expect(!stream.fail(), "write fixture");
    }
    void publish() {
        const auto generated = generate_outputs(options.profile, options.root);
        shin::generated_io::IndexLock lock(options.out_root, shin::generated_io::LockMode::exclusive,
                                           shin::generated_io::LockTarget::writer);
        shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, generated.files);
    }
    fs::path base;
    RuntimeOptions options;
};

void guard_checks(const fs::path& parent);
void action_checks(const fs::path& parent);
void add_action_routes(Fixture& fixture);
void check_action_routes(SourceDiscoveryIndex& reader, const RuntimeOptions& binding);
void add_dispatch_routes(Fixture& fixture);
void check_dispatch_routes(SourceDiscoveryIndex& reader, const RuntimeOptions& binding);
void property_write_checks(const fs::path& parent);
void add_property_routes(Fixture& fixture);
Json check_property_routes(Fixture& fixture, SourceDiscoveryIndex& index, const RuntimeOptions& binding);
} // namespace shin::context::discovery_test
