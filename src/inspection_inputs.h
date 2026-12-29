#pragma once

#include "source_read.h"

namespace shin::context {

// A traversal borrows only scanned manifest bindings from this publication.
// The live reader verifies the entire dependency set again before delivery.
struct InspectionInputs {
    std::map<std::string, const Json*> bindings;
    fs::path root;
    BoundSourceReader reader;
    std::map<std::string, FileMetadata> opened;
    std::size_t remaining = 4 * 1024 * 1024;

    InspectionInputs(const fs::path& root, const Json& manifest);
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
    void add(Json item);
};

void inspect_symbols(const RuntimeOptions& options, InspectionInputs& files, const std::string& path,
                     const std::string& symbol, const Json& analysis, InspectionRows& rows);
void inspect_script_surface(InspectionInputs& files, const std::string& path, InspectionRows& rows);
void inspect_contracts(InspectionInputs& files, const std::string& path, InspectionRows& rows);
void inspect_retool_contracts(const std::string& path, const std::string& content, InspectionRows& rows);

} // namespace shin::context
