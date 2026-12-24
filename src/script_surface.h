#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace shin::context {

// Request-local, top-level ESM syntax only. Never retained by an indexed reader.
struct ScriptExport {
    std::string name, original, module, kind;
    int line, end_line;
    bool type_only;
};
struct ScriptInterface {
    std::vector<ScriptExport> locals, exports;
    bool complete = true;
};
struct SyntaxFacts;
SyntaxFacts inspection_declarations(std::string_view content, std::string_view path);
ScriptInterface script_interface(std::string_view source, std::string_view path);

} // namespace shin::context
