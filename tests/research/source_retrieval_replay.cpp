// Test-only recorder. Expected paths and lines belong to a separate evaluator.
#include "context_internal.h"
#include "source_discovery.h"
#include "source_read.h"
#include "source_view.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <set>

namespace {
using shin::context::Json;

Json span(const Json& row) {
    return Json::array({row.at("path"), row.at("start_line"), row.at("end_line")});
}

// A syntax partition can start on just the newline of the preceding
// statement. Record how much of each cut line was present, without exporting
// source text. Adjacent partitions can then prove a line together.
class LineEdges {
public:
    explicit LineEdges(const shin::context::RuntimeOptions& options) : root(options.root) {}

    Json operator()(const Json& row, Json* candidate_hidden = nullptr) {
        using namespace shin::context;
        const auto& path = row.at("path").get_ref<const std::string&>();
        const auto& hash = row.at("source_content_hash").get_ref<const std::string&>();
        auto [it, fresh] = files.try_emplace(path);
        auto& file = it->second;
        if (fresh) {
            file.hash = hash;
            file.text = read_bound_source(root, path, hash, 4 * 1024 * 1024);
            file.redaction = redact_source(file.text, path);
            file.lines = source_line_offsets(file.text);
        }
        const auto begin = row.at("byte_start").get<std::size_t>();
        const auto end = row.at("byte_end").get<std::size_t>();
        if (file.hash != hash || begin > end || end > file.text.size())
            throw std::runtime_error("Unbound replay span");
        const auto bytes = std::string_view(file.text).substr(begin, end - begin);
        if (row.at("span_hash") != fnv1a64(bytes) ||
            (row.contains("text") && row.at("text").is_string() &&
             row.at("text").get_ref<const std::string&>() != bytes))
            throw std::runtime_error("Replay span differs from its masked source");
        if (candidate_hidden && file.redaction.intersects(begin, end)) {
            Json annotation;
            file.redaction.annotate_body(annotation, file.lines, begin, end);
            for (const auto& range : annotation.at("redacted_line_ranges"))
                candidate_hidden->push_back(Json::array({range.at("start_line"), range.at("end_line")}));
        }
        const auto count = [&](std::size_t a, std::size_t b) {
            const auto part = std::string_view(file.text).substr(a, b - a);
            return std::count_if(part.begin(), part.end(), [](unsigned char c) { return !is_ascii_space(c); });
        };
        Json edges = Json::array();
        const auto check = [&](std::size_t line) {
            const auto start = file.lines.at(line - 1);
            const auto stop = line < file.lines.size() ? file.lines[line] : file.text.size();
            const auto left = std::max(start, begin), right = std::min(stop, end);
            if (left > right) throw std::runtime_error("Invalid replay line");
            if (left == start && right == stop) return;
            const auto missing_left = count(start, left), missing_right = count(right, stop);
            if (missing_left || missing_right) {
                const auto through = missing_left + count(left, right);
                edges.push_back(Json::array({line, missing_left, through, through + missing_right}));
            }
        };
        const auto first = row.at("start_line").get<std::size_t>(), last = row.at("end_line").get<std::size_t>();
        check(first);
        if (first != last) check(last);
        return edges;
    }

private:
    struct File {
        std::string hash, text;
        std::vector<std::size_t> lines;
        shin::context::SourceRedaction redaction;
    };
    const shin::context::fs::path& root;
    std::map<std::string, File> files;
};

Json record(const Json& result, const std::string& project, const std::string& id,
            const shin::context::RuntimeOptions& options) {
    const auto& query = result.at("results").at(0);
    Json candidates = Json::array(), bodies = Json::array();
    LineEdges edges(options);
    Json cuts{{"candidates", Json::array()}, {"bodies", Json::array()}};
    for (const auto& row : query.at("candidates")) {
        candidates.push_back(span(row));
        Json hidden = Json::array();
        cuts["candidates"].push_back(edges(row, &hidden));
        if (!hidden.empty()) cuts["candidate_hidden"][std::to_string(candidates.size())] = std::move(hidden);
    }
    for (const auto& row : result.at("context").at("bodies")) {
        cuts["bodies"].push_back(edges(row));
        Json hidden = Json::array();
        if (!row.at("text").is_string() || (row.at("state") != "complete" && row.at("state") != "redacted")) {
            hidden.push_back(Json::array({row.at("start_line"), row.at("end_line")}));
        } else if (row.at("state") == "redacted") {
            for (const auto& interval : row.at("redacted_line_ranges"))
                hidden.push_back(Json::array({interval.at("start_line"), interval.at("end_line")}));
        }
        bodies.push_back({{"range", span(row)}, {"hidden", std::move(hidden)}});
    }
    // context() checks the live inputs on both sides of the query. Fixed
    // width fixture IDs reproduce Observer's envelope without any grants.
    const auto view = shin::observer::project_source_view({
        {"schema_version", "shin.observer-source-context.v1"}, {"live_source_verified", true},
        {"project_id", std::string(64, '1')}, {"workspace_id", "local"},
        {"binding_key", std::string(64, '2')}, {"source_context", result}}, 8192);
    return {{"id", id}, {"project", project}, {"snapshot", result.at("snapshot_id")},
            {"question_sha256", shin::observer::digest(query.at("query").get<std::string>())},
            {"candidates", std::move(candidates)}, {"bodies", std::move(bodies)}, {"line_edges", std::move(cuts)},
            {"shown", view.receipt.at("shown")}, {"response_bytes", view.text.size()}};
}
} // namespace

int main(int argc, char** argv) {
    using namespace shin::context;
    try {
        if (argc != 6 || !fs::is_regular_file(argv[5]) || fs::file_size(argv[5]) > 256 * 1024)
            throw std::runtime_error("Expected ROOT INDEX PROFILE_DIR PROFILE REQUEST_JSON");
        const auto request = Json::parse(read_file(argv[5]));
        const auto project = request.at("project").get<std::string>();
        const auto& questions = request.at("questions");
        if (request.size() != 2 || project.empty() || !questions.is_array() || questions.empty() || questions.size() > 512)
            throw std::runtime_error("Invalid request");
        RuntimeOptions options;
        options.root = fs::canonical(argv[1]);
        options.out_root = fs::canonical(argv[2]);
        options.profile = make_profile(argv[4], fs::canonical(argv[3]));
        SourceDiscoveryIndex index(options);
        std::set<std::string> ids;
        Json output = Json::array();
        for (const auto& item : questions) {
            const auto id = item.at("id").get<std::string>();
            if (item.size() != 2 || id.empty() || !ids.insert(id).second)
                throw std::runtime_error("Unexpected question fields or duplicate ID");
            output.push_back(record(index.context(options, item.at("question").get<std::string>()), project, id, options));
        }
        std::cout << output.dump() << '\n';
        return 0;
    } catch (const CliError& error) {
        std::cerr << error.code() << '\n';
    } catch (const std::exception&) {
        std::cerr << "Invalid source replay. Expected ROOT INDEX PROFILE_DIR PROFILE REQUEST_JSON\n";
    }
    return 1;
}
