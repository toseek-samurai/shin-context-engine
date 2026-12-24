#include "source_syntax.h"

#include <iostream>
#include <stdexcept>
#include <string>

using shin::context::chunk_source_syntax;

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void compare_routing(const std::string& source, const std::string& path) {
    const auto expected = chunk_source_syntax(source, path);
    const auto facts = shin::context::inspect_source_syntax(source, path);
    shin::context::SyntaxChunking routing;
    const auto combined = shin::context::inspect_source_syntax(source, path, &routing);
    require(combined.supported == facts.supported && combined.language == facts.language &&
            combined.complete == facts.complete && combined.error_nodes == facts.error_nodes &&
            combined.declarations.size() == facts.declarations.size() &&
            combined.relations.size() == facts.relations.size() && combined.script.size() == facts.script.size(),
            "routing changed the syntax verdict or declaration traversal");
    require(routing.supported == expected.supported && routing.syntax_complete == expected.syntax_complete &&
            routing.reusable_text_fallback == expected.reusable_text_fallback &&
            routing.coverage_complete == expected.coverage_complete && routing.visited_nodes == expected.visited_nodes &&
            routing.chunks.size() == expected.chunks.size(), "shared parsing changed routing coverage or budgets");
    for (std::size_t i = 0; i < routing.chunks.size(); ++i) {
        const auto& got = routing.chunks[i];
        const auto& want = expected.chunks[i];
        require(got.begin == want.begin && got.end == want.end && got.fallback == want.fallback,
                "shared parsing changed a routing window");
    }
}
void cover(const std::string& source, const std::string& extension, std::size_t budget) {
    const auto plan = chunk_source_syntax(source, extension, budget);
    require(plan.coverage_complete, "source coverage lost");
    std::string restored;
    for (const auto& part : plan.chunks) {
        require(part.begin == restored.size() && part.end > part.begin && part.end <= source.size(), "invalid partition");
        require(part.end - part.begin <= budget, "chunk budget exceeded");
        if (part.begin) require((static_cast<unsigned char>(source[part.begin]) & 0xc0) != 0x80, "split UTF8 code point");
        restored += source.substr(part.begin, part.end - part.begin);
    }
    require(restored == source, "source round trip differs");
}
}

int main() {
    try {
        for (const auto* extension : {".cpp", ".java", ".ts", ".tsx", ".sql", ".css", ".scss", ".html", ".htm", ".razor", ".cshtml"}) {
            for (const auto budget : {4U, 32U, 128U, 1024U})
                cover("// prefix\r\nclass A {\r\n int one() { return 1; }\r\n int two() { return 2; }\r\n}; // suffix\r\n", extension, budget);
        }
        const std::string units = "int a() { return 1; }\nint b() { return 2; }\nint c() { return 3; }\n";
        const auto parsed = chunk_source_syntax(units, ".cpp", 32);
        require(parsed.supported && parsed.syntax_complete && parsed.coverage_complete &&
                !parsed.reusable_text_fallback, "valid C++ not parsed");
        require(parsed.chunks.size() == 3, "fitting declarations split");
        for (const auto& part : parsed.chunks) require(!part.fallback, "fitting syntax fell back");
        cover(units, ".cpp", 32);
        const auto padded = std::string(100, ' ') + units + std::string(100, ' ');
        cover(padded, ".cpp", 32);
        const auto padded_plan = chunk_source_syntax(padded, ".cpp", 32);
        for (const auto* name : {"int a() { return 1; }", "int b() { return 2; }", "int c() { return 3; }"}) {
            bool found = false;
            for (const auto& part : padded_plan.chunks)
                found = found || padded.substr(part.begin, part.end - part.begin).find(name) != std::string::npos;
            require(found, "surrounding whitespace split fitting declaration");
        }
        std::string long_line = "export const text = \"";
        for (int i = 0; i < 2000; ++i) long_line += "\xd0\xb6\xf0\x9f\x8c\x90";
        long_line += "\";\n";
        compare_routing(long_line, "src/large.ts");
        compare_routing("@interface Demo : NSObject\n- (void)run;\n@end\n", "src/View.h");
        compare_routing("int broken( {", "src/broken.cpp");
        compare_routing("class Foo { void run() { work(); } }", "src/Foo.java");
        compare_routing("unstructured text", "note.custom");
        compare_routing(std::string(1048577, 'a'), "src/oversize.cpp");
        compare_routing(std::string(2097153, 'a'), "src/beyond-routing.cpp");
        cover(long_line, ".ts", 33);
        const auto long_plan = chunk_source_syntax(long_line, ".ts", 33);
        bool has_fallback = false;
        for (const auto& part : long_plan.chunks) has_fallback = has_fallback || part.fallback;
        require(has_fallback, "oversized leaf not marked fallback");
        const auto capped = chunk_source_syntax(units, ".cpp", 16, 1);
        require(!capped.coverage_complete && capped.chunks.size() == 1 && capped.chunks[0].end < units.size(), "cap hidden");
        const auto unsupported = chunk_source_syntax("select a from b;", ".custom", 8);
        require(!unsupported.supported && !unsupported.syntax_complete && unsupported.coverage_complete, "unsupported claims syntax");
        for (const auto& part : unsupported.chunks) require(part.fallback, "unsupported not marked fallback");
        const std::string web = "/* keyboard focus */\r\n.lookup:focus-within { outline: 2px solid var(--accent); }\r\n"
            "<section class=\"lookup\" @onclick=\"Select\">Поиск 🌐</section>\r\n";
        for (const auto* extension : {".css", ".scss", ".html", ".htm", ".razor", ".cshtml"}) {
            const auto plan = chunk_source_syntax(web, extension, 64);
            require(plan.supported == (std::string_view(extension) == ".css") &&
                    !plan.syntax_complete && plan.coverage_complete, "mixed web text loses fallback");
            for (const auto& part : plan.chunks) require(part.fallback, "web text lost fallback provenance");
            cover(web, extension, 64);
            const auto truncated = chunk_source_syntax(web, extension, 16, 1);
            require(!truncated.coverage_complete, "web text cap hidden");
        }
        const std::pair<const char*, const char*> new_formats[] = {
            {"ops/task.py", "class Policy:\n    def retry(self):\n        return 1\n"},
            {"Jenkinsfile", "pipeline {\n agent any\n stages { stage('verify') { steps { echo 'ok' } } }\n}\n"},
            {"ops/Worker.cs", "public class Worker { public int Count() => 1; }\n"},
            {"ui/focus.css", ":focus-visible { outline: var(--ring); }\n"},
            {".gitlab-ci.yml", "verify:\n  script: [echo verified]\n"},
            {"infra/core.tf", "variable \"region\" { type = string }\n"},
            {"edge/templates/deployment.yaml", "replicas: {{ .Values.rollout.replicas }}\n"},
            {"worker.c", "int work(int argc) { return argc; }\n"},
            {"app/Handler.kt", "class Handler {\n    fun work(input: Int): Int = input\n}\n"},
            {"migrations/table.sql", "CREATE TABLE inventory.widgets (id bigint PRIMARY KEY);\n"},
            {"Dockerfile", "FROM alpine AS build\nFROM scratch\nCOPY --from=build /out /in\n"},
            {"scripts/verify.sh", "verify() { echo ok; }\n"},
            {"gradle/libs.versions.toml", "[libraries]\nhttp-client = \"example:client:1\"\n"}
        };
        for (const auto& [path, code] : new_formats) {
            compare_routing(code, path);
            const auto plan = chunk_source_syntax(code, path, 128);
            if (!plan.supported || !plan.syntax_complete || !plan.coverage_complete)
                throw std::runtime_error(std::string("Grammar failed to parse representative source: ") + path);
            cover(code, path, 128);
        }
        cover("class Handler { fun work(input: Int): Int = input }\n", "app/Handler.kt", 32);
        const auto broken = chunk_source_syntax("int main( { ???", ".cpp", 8);
        require(broken.supported && !broken.syntax_complete && broken.coverage_complete &&
                broken.reusable_text_fallback, "completed error tree must keep only the fallback ranges");
        for (const auto& part : broken.chunks) require(part.fallback, "error tree produced a syntax range");
        const auto incomplete = chunk_source_syntax("int main( { ???", ".cpp", 8, 1);
        require(!incomplete.coverage_complete && !incomplete.reusable_text_fallback, "cached a truncated partition");
        cover("int main( { ???", ".cpp", 8);
        cover("", ".cpp", 8);
        cover("  \n\r\n\t", ".ts", 4);
        const auto large = chunk_source_syntax(std::string(1048577, 'a'), ".cpp");
        require(large.supported && !large.syntax_complete && large.coverage_complete && !large.reusable_text_fallback,
                "larger text windows must not claim syntax parsing");
        for (const auto& part : large.chunks) require(part.fallback, "large input lost fallback provenance");
        const auto over_budget = chunk_source_syntax(std::string(2097153, 'a'), ".cpp");
        require(over_budget.chunks.empty() && !over_budget.coverage_complete, "file budget bypass");
        std::string nested = "int f() { return ";
        nested += std::string(100, '(') + "123456789" + std::string(100, ')') + "; }";
        cover(nested, ".cpp", 4);
        const auto depth_capped = chunk_source_syntax(nested, ".cpp", 4);
        require(!depth_capped.syntax_complete && !depth_capped.reusable_text_fallback, "depth cap hidden");
        for (const auto budget : {0U, 3U, 65537U}) {
            bool rejected = false;
            try { (void)chunk_source_syntax(units, ".cpp", budget); }
            catch (const std::invalid_argument&) { rejected = true; }
            require(rejected, "invalid byte budget admitted");
        }
        const auto repeat = chunk_source_syntax(units, ".cpp", 32);
        require(repeat.chunks.size() == parsed.chunks.size(), "nondeterministic chunk count");
        for (std::size_t i = 0; i < repeat.chunks.size(); ++i)
            require(repeat.chunks[i].begin == parsed.chunks[i].begin && repeat.chunks[i].end == parsed.chunks[i].end,
                    "nondeterministic chunk boundary");
        std::cout << "Structural chunking: language/budget matrix, exact coverage, UTF8, syntax, fallback and caps passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
