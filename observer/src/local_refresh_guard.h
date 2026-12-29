#pragma once
#include "context_internal.h"
#include "shin/observer/io.h"
#include "shin/observer/local_changes.h"
#include "shin/observer/local_refresh_stages.h"
#include <functional>
#include <mutex>

namespace shin::observer {
// Core's strict quality verdict remains intact. Only its independently
// computed retrieval verdict can admit a safe, current generation.
inline bool local_retrieval_ready(const Json& result) {
    return result.value("retrieval_ready", result.value("ready", result.value("ok", Json(false)))) == true;
}

inline Json local_quality_warning(const Json& result) {
    if (!local_retrieval_ready(result) || result.value("ready", result.value("ok", Json(false))) == true)
        return nullptr;
    return Json{{"state", "degraded"}, {"diagnostic", result.contains("steps") ?
        readiness_diagnostic(result) : validation_diagnostic(result)}};
}

// Local bootstrap promises verified context, not perfect documentation.
// Keep strict Core verdicts intact and accept only their known link-only
// diagnostic. Permanent routes and every other failure retain strict behavior.
inline bool local_gate_ready(bool bootstrap, std::string_view id, const Json& detail) {
    if (!detail.is_object()) return false;
    if (detail.value("ok", Json()) == true) return true;
    if (!bootstrap || detail.value("ok", Json()) != false || detail.value("strict", Json()) != true) return false;
    if (detail.contains("error") && !detail.at("error").is_null()) return false;
    if (id == "doctor") {
        const auto counts = detail.value("counts", Json::object());
        if (!counts.is_object()) return false;
        const auto links = counts.value("broken_links", Json());
        if (!links.is_number_integer() || links <= 0 || counts.value("errors", Json()) != 0 ||
            counts.value("warnings", Json()) != links) return false;
        const auto issues = detail.value("issues", Json());
        if (!issues.is_array() || issues.empty()) return false;
        return std::any_of(issues.begin(), issues.end(), [](const Json& issue) {
            return issue.is_object() && issue.value("severity", Json()) == "warning" &&
                issue.value("id", Json()) == "broken-local-link";
        }) && std::all_of(issues.begin(), issues.end(), [](const Json& issue) {
            return issue.is_object() && (issue.value("severity", Json()) == "info" ||
                (issue.value("severity", Json()) == "warning" && issue.value("id", Json()) == "broken-local-link"));
        });
    }
    if (id == "vacuum") {
        const auto summary = detail.value("summary", Json::object());
        if (!summary.is_object()) return false;
        const auto links = summary.value("broken_local_links", Json());
        const auto expected = summary.value("expected_files", Json());
        return detail.value("apply", Json()) == false && links.is_number_integer() && links > 0 &&
            summary.value("changes_needed", Json()) == false && summary.value("changes_remaining", Json()) == false &&
            summary.value("missing_files", Json()) == 0 && summary.value("stale_files", Json()) == 0 &&
            summary.value("orphan_files", Json()) == 0 && expected.is_number_integer() && expected > 0 &&
            summary.value("current_files", Json()) == expected;
    }
    return false;
}

// An asset outside the text inventory can change a documentation link
// without changing a single indexed byte. This verdict permits a fresh
// candidate only. The published generation still failed verification.
inline bool needs_derived_output_rebuild(const Json& readiness) {
    if (readiness.contains("error") || !readiness.contains("gates") ||
        !readiness.contains("quality_reuse") || !readiness.contains("freshness")) return false;
    const auto& gates = readiness.at("gates");
    const auto& reuse = readiness.at("quality_reuse");
    const auto& freshness = readiness.at("freshness");
    if (!gates.is_array() || gates.size() != 4 || !reuse.is_object() || !freshness.is_object() ||
        reuse.value("reused", Json()) != false || freshness.value("mode", Json()) != "full-generated-output" ||
        freshness.value("current", Json()) != false || freshness.value("missing_files", Json()) != 0) return false;

    const auto status = reuse.value("cache_status", Json());
    const bool absent = status == "missing" || status == "invalid";
    if (!absent && status != "miss") return false;
    const auto count = freshness.value("stale_files", Json());
    const auto manifest = (shin::context::kGeneratedDir / "manifest.json").generic_string();
    // Omission counters alone can drift after a lost receipt. Link changes
    // also invalidate an existing receipt through its dependency fingerprint.
    Json expected = Json::array();
    if (count == 2) expected.push_back((shin::context::kGeneratedDir / "links.jsonl").generic_string());
    else if (count != 1 || !absent) return false;
    expected.push_back(manifest);

    bool profile = false, doctor = false, check = false, vacuum = false;
    for (const auto& gate : gates) {
        if (!gate.is_object() || gate.contains("error") || gate.value("attempted", Json()) != true) return false;
        const auto id = gate.value("id", Json());
        const auto state = gate.value("status", Json());
        if (id == "profile-check") profile = state == "passed";
        else if (id == "doctor") doctor = state == "passed";
        else {
            if (state != "failed" || !gate.contains("result")) return false;
            const auto& result = gate.at("result");
            if (!result.is_object() || result.contains("error") || result.value("ok", Json()) != false) return false;
            if (id == "check" && result.contains("drift")) {
                const auto& drift = result.at("drift");
                check = drift.is_object() && drift.value("missing_files", Json()) == Json::array() &&
                    drift.value("stale_files", Json()) == expected;
            } else if (id == "vacuum" && result.contains("summary")) {
                const auto& summary = result.at("summary");
                vacuum = result.value("apply", Json()) == false && summary.is_object() &&
                    summary.value("missing_files", Json()) == 0 && summary.value("orphan_files", Json()) == 0 &&
                    summary.value("stale_files", Json()) == count;
            }
        }
    }
    return profile && doctor && check && vacuum;
}

inline void refresh_progress(const std::function<void(const std::string&)>& progress, const char* stage) noexcept {
    if (!progress) return;
    try { progress(stage); } catch (...) { return; /* Diagnostics never grant or revoke authority. */ }
}

template<class Request>
inline void refresh_stage(const Request& request, const char* stage) noexcept {
    if (request.command == "_refresh" || request.query_session)
        refresh_progress(request.maintenance_progress, stage);
}

inline Json envelope(const std::string& command, bool ok) {
    return {{"schema_version", "shin.ce-response.v1"}, {"tool", "shin-ce"},
            {"version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION},
            {"command", command}, {"ok", ok}, {"mode", "offline"},
            {"delivery_performed", false}, {"daemon_started", false}, {"consumer_mutated", false}};
}

// A persistent refresh worker may retain one binary hash per process, never a
// receipt imported from storage. One-shot admission keeps a stable full read,
// avoiding native stream startup and delivery fences for short-lived commands.
// Native events plus file identity, size, mtime and platform change time fence
// every reuse. A replaced named executable must still change the key even while
// the old image runs. Loss/unavailability of native events restores full hashing.
inline std::string qualification_image_read(const fs::path& executable,
        const shin::context::FileMetadata& before, const std::string& image,
        const std::string& expected_hash = {}) {
    const auto hash = digest_file(executable, 128U * 1024U * 1024U).sha256;
    if (shin::context::file_metadata(executable) != before || executing_image_identity() != image ||
        (!expected_hash.empty() && hash != expected_hash))
        throw Error("qualification-engine-changed", "The executing image changed during qualification admission.");
    return hash;
}

inline std::string qualification_image_digest(const fs::path& executable, bool retain = false) {
    const auto full_read = [&] {
        const auto before = shin::context::file_metadata(executable);
        const auto image = executing_image_identity();
        return qualification_image_read(executable, before, image);
    };
    if (!retain) return full_read();
    struct CachedImage {
        fs::path path;
        shin::context::FileMetadata metadata;
        std::string image, digest;
        std::uint64_t epoch;
    };
    static std::mutex mutex;
    static std::optional<CachedImage> cached;
    static fs::path watched;
    static std::unique_ptr<LocalChanges> changes;
    const std::lock_guard<std::mutex> lock(mutex);
    if (!changes || watched != executable || !changes->healthy()) {
        cached.reset(); watched = executable;
        changes = std::make_unique<LocalChanges>(std::vector<fs::path>{executable.parent_path()},
            [executable](const fs::path& path, bool directory) {
                return path == executable || (directory &&
                    std::mismatch(executable.begin(), executable.end(), path.begin(), path.end()).second == path.end());
            }, std::function<void()>{}, std::vector<fs::path>{}, LocalChanges::Start::optional);
    }
    const auto epoch = changes->sequence();
    // Native delivery is optional for this cache only. On macOS the
    // existing bounded drain can time out behind unrelated filesystem work.
    // Never let a late completion authorize this or a subsequent reuse.
    if (changes->membership_since(epoch) != LocalChanges::Membership::quiet) {
        cached.reset();
        return full_read();
    }
    const auto image = executing_image_identity();
    const auto before = shin::context::file_metadata(executable);
    if (cached && changes->healthy() && cached->epoch == epoch &&
        cached->path == executable && cached->metadata == before && cached->image == image) {
        if (changes->membership_since(epoch) == LocalChanges::Membership::quiet) return cached->digest;
        cached.reset();
        return qualification_image_read(executable, before, image);
    }
    const auto hash = qualification_image_read(executable, before, image);
    const auto closing = changes->membership_since(epoch);
    if (shin::context::file_metadata(executable) != before || executing_image_identity() != image)
        throw Error("qualification-engine-changed", "The executing image changed during qualification admission.");
    if (closing != LocalChanges::Membership::quiet || !changes->healthy() || changes->sequence() != epoch) {
        // Directory invalidations can arrive after stream startup or coalesce
        // unrelated metadata edits. Discard cached proof and perform one full
        // stable read against the ORIGINAL identity/stamps, not a new baseline.
        // An actual edit/replacement or differing bytes still refuses admission.
        cached.reset();
        return qualification_image_read(executable, before, image, hash);
    }
    cached = CachedImage{executable, before, image, hash, epoch};
    return hash;
}

inline std::string qualification_key(Json binding, const std::string& profile_hash,
                              const std::optional<std::string>& marker_hash = std::nullopt,
                              bool retain_image = false) {
    fs::path executable;
    try { executable = current_executable_path(); }
    catch (const Error& error) {
        if (error.code != "installation-unavailable") throw;
        throw Error("qualification-engine-changed", "The executing image is unavailable; restart with one matched kit.");
    }
    const auto binary = qualification_image_digest(executable, retain_image);
    binding.erase("prepared_snapshot");
    binding["profile_config_hash"] = profile_hash;
    if (marker_hash) binding["marker_hash"] = *marker_hash;
    binding["core_version"] = SHIN_VERSION;
    binding["generator_version"] = shin::context::kGeneratorVersion;
    binding["observer_version"] = SHIN_OBSERVER_VERSION;
    binding["executing_core_version"] = SHIN_VERSION;
    binding["executing_generator"] = shin::context::kGeneratorVersion;
    binding["executable_sha256"] = binary;
    binding["executing_image"] = executing_image_identity();
    binding["qualification_policy"] = "verified-generation-live-safety-v3";
    return digest(binding.dump());
}

struct RefreshMeasurements {
    Json values = Json::object();
    std::function<void(const std::string&)> progress;
    template<class F> auto measure(const char* name, F&& action) {
        std::string stage(name);
        if (stage.starts_with("qualification_") && stage.ends_with("_ms")) {
            stage.resize(stage.size() - 3);
            std::replace(stage.begin(), stage.end(), '_', '-');
            if (local_refresh_stage(stage)) refresh_progress(progress, stage.c_str());
        }
        struct Finish {
            Json& values; const char* name; shin::context::SteadyClock::time_point start;
            ~Finish() noexcept {
                try { values[name] = values.value(name, 0.0) + shin::context::elapsed_ms_since(start); }
                catch (...) { return; } // Optional diagnostics must not replace the operation's result.
            }
        } finish{values, name, shin::context::SteadyClock::now()};
        return action();
    }
};

inline Json source_observation_error(const Json& observation, const Json& tick_error = Json()) {
    auto reason = validation_identifier(observation.value("reason_code", Json()));
    if (reason.empty() && tick_error.is_object())
        reason = validation_identifier(tick_error.value("code", Json()));
    auto diagnostic = observation.value("diagnostic", Json());
    if (diagnostic.is_null() && tick_error.is_object())
        diagnostic = tick_error.value("diagnostic", Json());
    return error_json(Error(reason.empty() ? "project-observation-failed" : reason,
        "Source observation failed; the previous index is preserved.", diagnostic));
}

inline bool failed_source_observation_tick(const Json& tick) {
    if (!tick.is_object() || tick.value("phase", "") != "blocked") return false;
    const auto ok = tick.find("ok");
    if (ok == tick.end() || !ok->is_boolean() || ok->get<bool>()) return false;
    const auto observation = tick.find("observation");
    if (observation == tick.end() || !observation->is_object()) return false;
    const auto status = observation->value("status", "");
    if (status.empty() || status == "current" || status == "stale" || status == "unpublished") return false;

    // A generated observation error duplicates its typed reason at the tick
    // level. Keep any conflicting top-level error as the hard refusal it is.
    if (tick.contains("error")) {
        const auto error = tick.find("error");
        if (!error->is_object()) return false;
        const auto tick_code = validation_identifier(error->value("code", Json()));
        const auto observation_code = validation_identifier(observation->value("reason_code", Json()));
        if (tick_code.empty() || observation_code.empty() || tick_code != observation_code) return false;
    }
    return true;
}

inline Json classified_source_observation_tick(Json tick, const Json& classification,
                                               const std::string& phase) {
    tick["ok"] = false;
    tick["phase"] = phase;
    if (classification.contains("retry_reason")) tick["retry_reason"] = classification.at("retry_reason");
    else tick.erase("retry_reason");
    if (classification.contains("diagnostic")) tick["diagnostic"] = classification.at("diagnostic");
    else tick.erase("diagnostic");
    if (classification.contains("error")) tick["error"] = classification.at("error");
    else tick.erase("error");
    return tick;
}

inline int validate_refresh_candidate(const shin::context::RuntimeOptions& input, const fs::path& profiles,
    const std::vector<std::string>& args, const std::function<void()>& authority,
    const std::function<void()>& source_fence, const std::function<void(const std::string&)>& progress = {}) {
    // Keep cancellation invocation-local. A source/authority refusal escapes
    // before the next gate; it never becomes a successful quality decision.
    auto options = input;
    options.validation_checkpoint = [&] { authority(); source_fence(); };
    return shin::context::run_validate(options, profiles, args, [&](const std::string& id) {
        refresh_progress(progress, ("validation-" + id).c_str());
    });
}

// A source-binding error alone does not prove a race: unchanged input must
// retain the original failure, and changed authority always takes precedence.
template<class Authority, class Verify, class Prepare>
auto prepare_with_source_fence(Authority&& authority, Verify&& verify_source,
                               Prepare&& prepare) -> decltype(prepare()) {
    try { return prepare(); }
    catch (const shin::context::CliError& error) {
        if (error.code() == "file-changed-during-verification") authority();
        else if (error.code() == "source-read-hash-mismatch" || error.code() == "stale-index") {
            authority();
            verify_source();
        }
        throw;
    } catch (const Error& error) {
        if (error.code == "qualification-inputs-changed") {
            authority();
            verify_source();
        }
        throw;
    }
}
} // namespace shin::observer
