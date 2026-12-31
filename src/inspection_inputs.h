#pragma once

#include "source_read.h"

namespace shin::context {

// A traversal borrows only scanned manifest bindings from this publication.
// The live reader verifies the entire dependency set again before delivery.
struct InspectionInputs {
    std::optional<ScannedSourceDirectory> local;
    const ScannedSourceDirectory& bindings;
    fs::path root;
    BoundSourceReader reader;
    std::map<std::string, FileMetadata> opened;
    std::size_t remaining = 4 * 1024 * 1024;

    InspectionInputs(const RuntimeOptions& options, const Json& manifest);
    InspectionInputs(const InspectionInputs&) = delete;
    InspectionInputs& operator=(const InspectionInputs&) = delete;
    std::string read(const std::string& path);
    bool available(const std::string& path) const;
};

struct InspectionRows {
    Json summary = Json::object();
    Json items = Json::array();
    std::set<std::string> gaps;
    // Keep a single page of payloads even for broad graphs. Continue counting
    // so a caller can tell page truncation from incomplete static analysis.
    std::size_t offset = 0, total = 0, page_limit = 16;
    // Optional filter for the second project, applied before pagination.
    const Json* contract_keys = nullptr;
    std::string_view contract_path;
    // A comparison consumes one page. Reserve space for each requested
    // endpoint and a second potentially conflicting definition.
    bool distinct_first = false;
    std::size_t first_sites = 0, priority_sites = 0;
    void add_contract_site(Json item);
    // At most two complementary HTTP roles per requested literal name.
    // A different verb must not consume a match slot.
    std::set<std::pair<std::string, std::string>> other_http_methods;
    void add(Json item);
};

void inspect_symbols(const RuntimeOptions& options, InspectionInputs& files, const std::string& path,
                     const std::string& symbol, const Json& analysis, InspectionRows& rows);
void inspect_script_surface(InspectionInputs& files, const std::string& path, InspectionRows& rows);
void inspect_contracts(InspectionInputs& files, const std::string& path, InspectionRows& rows);
void inspect_retool_contracts(const std::string& path, const std::string& content, InspectionRows& rows);

} // namespace shin::context
