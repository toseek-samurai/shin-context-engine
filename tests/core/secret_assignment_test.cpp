#include "context_internal.h"
#include "source_read.h"
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    const std::string opaque = "kV8mQ2xL9sN4" "pT6wY3dR7jC5";
    const std::string role = "support-operator-admin";
    const std::string install = "installation-release-integrity";
    const std::string schemas = "#/components/schemas/";
    const std::string pointer = schemas + "AccessRecord";
    const std::string link = "[issue credentials](#operation/createAccessRecord)";
    const std::string manifest =
        "\napiVersion: v1\nkind: Secret\nmetadata: {name: workflow-runtime-settings-secrets}\n"
        "stringData: {SERVICE_CONFIG: placeholder}\n";
    const std::vector<std::string> safe = {
        "token: { $ref: '" + pointer + "' }",
        "access_token:\r\n  $ref: \"" + pointer + "\"\r\n",
        "password:\n  '$ref': '#/definitions/AccessRecord'",
        "api_key: { $ref: '#/$defs/" "AccessRecordV2' }",
        R"({"token":{"$ref":")" + pointer + R"("}})",
        "authToken:\n  description: 'See " + link + "'\n  type: string",
        "clientSecret: { description: \"See " + link + "\" }",
        "SAMPLE_SERVICE_AUTH_JWT_SECRET: local-development-auth-jwt-secret",
        "var token = IssueForRole(services, key, \"" + role + "\", \"" + install + "\");",
        "const token = await issuer.issue(\"" + install + "\");",
        "password = provider.current(\"" + role + "\");",
        "to" "ken = AcquireVersion2AccessTokenForAccount (\"" + install + "\");",
        "token = <supplied by issuer>",
        "token = (IssueForRole(services, \"" + install + "\"));",
        "var token = \"cursor1:\" + Convert.ToBase64String(JsonSerializer.SerializeToUtf8Bytes(cursor));",
        "token = EncodeCursorV2(cursor) + \"suffix\";",
        "token = \"pre\" + (codec.EncodeCursorV2(cursor)) + \"post\";",
        "export const credentialSecretProviderReadSecret = async (request: CredentialRequest, options?: RequestInit): Promise<CredentialResponse> => {",
        "const getSecret = (options?: RequestInit): Promise<Response42> => {",
        "Authorization: Bearer ${{ secrets.DEPLOYMENT_ACCESS_TOKEN }}",
        "Authorization: Bearer ${DEPLOYMENT_ACCESS_TOKEN}",
        "Authorization: Bearer <supplied-by-credential-provider>",
        "export const getToken = (token: string): Promise<AuthorizationHeadersVersion2> => {\n"
        "  return buildHeaders(token);\n}\n",
        "const token = makeToken();\nconst version = AuthorizationHeadersVersion2;\n",
        "const password = process.env.DEPLOYMENT_PASSWORD;",
        "const secret = readSecret(); // AuthorizationHeadersVersion2",
        "const description = 'This API returns a secret or token';",
        "fetch(`/api/continue?token=${token}`);\nconst mode = AuthorizationHeadersVersion2;\n",
        "expect(url).toBe('https://service.test/continue?api_token=hello');\n",
        "fetch('https://service.test/continue?token=undefined');\nconst mode = AuthorizationHeadersVersion2;\n",
        "\"SENTRY_AUTH_TOKEN\": \"${SENTRY_AUTH_TOKEN}\"",
        "append(\"&next_token=\")\nappend(URLEncoder.encode(nextToken, StandardCharsets.UTF_8))\n"
        "val response = get(url, headers)\nreturn workflowRuntimeSettings\n",
        "append('?next_token=');\nconst mode = AuthorizationHeadersVersion2;\n",
        "append(`&next_to" "ken=`)\nconst mode = AuthorizationHeadersVersion2;\n",
        "private const string Secret = \"\"\"" + manifest + "\"\"\";",
        "String key = \"-----" "BEGIN PRIVATE KEY-----\\n\" + encoder.encode(generateNewKey());",
        "String key = \"-----" "BEGIN RSA PRIVATE KEY-----\";",
        "const nodes = values.map((token, i) => i % 2 === 0 ? token : (\n"
        "  <span className={token.startsWith(\"\\\"\")\n"
        "    ? token.trimEnd().endsWith(\":\") ? \"syntax-highlight-property\" : \"syntax-highlight-string\"\n"
        "    : \"syntax-highlight-literal\"}>{token}</span>));",
    };
    const std::vector<std::string> blocked = {
        "token: '" + pointer + "'",
        "token: '" + link + "'",
        "token: { value: '" + pointer + "' }",
        "token: { $ref: '" + pointer + "'",
        "token: { $ref: '" + pointer + "?key=" + opaque + "' }",
        "token: { $ref: '" + pointer + "' + '" + opaque + "' }",
        "token: { $ref: '" + pointer + "', example: '" + opaque + "' }",
        "token: { $ref: 'https://host.test/" + opaque + "' }",
        "token: { $ref: '" + schemas + "sk-" + opaque + "' }",
        "token: { $ref: '" + pointer + "' }\npassword: '" + opaque + "'",
        "token:\n  default: '" + pointer + "'",
        "token:\n  description: 'See " + link + " " + opaque + "'",
        "token:\n  description: '[credentials](https://host.test/" + opaque + ")'",
        "token = { $ref: '" + pointer + "' }",
        "token = \"local-development-" + opaque + "\";",
        "const getSecret = (token = \"" + opaque + "\"): Promise<Response42> => {",
        "const getSecret = (options?: RequestInit): Promise<Response42> => { const key = \"" + opaque + "\"; }",
        "token = \"" + opaque + "\";",
        "password: '" + opaque + "'",
        "api_key=" + opaque,
        "{\"access_token\":\"" + opaque + "\"}",
        "var token = @\"" + opaque + "\";",
        "var token = $\"" + opaque + "\";",
        "const token = `" + opaque + "`;",
        "token = \"" + install + "\";",
        "token = \"prefix " + opaque + "\";",
        "token = \"\"\"" + opaque + "\"\"\"",
        "token = @\"prefix \"\"" + opaque + "\"\"\";",
        "password = \"prefix\\\" " + opaque + "\";",
        "token = \"" + opaque,
        "token = (\"" + opaque + "\");",
        "token = ((string) \"" + opaque + "\");",
        "token = (System.String)\"" + opaque + "\";",
        "token = (string)@\"" + opaque + "\";",
        "token = (\"prefix\") + \"" + opaque + "\";",
        "token = (condition) ? \"" + opaque + "\" : fallback;",
        "token = GetPrefix() + \"" + opaque + "\";",
        "token = GetPrefix() + WithSuffix(\"" + opaque + "\");",
        "token = \"prefix\" + Convert.ToBase64String(\"" + opaque + "\");",
        "token = \"Convert.ToBase64String\";",
        "token = \"prefix\" + Convert.ToBase64String(cursor",
        "token = GetPrefix(); password = \"" + opaque + "\";",
        "token = static_cast<const char*>(\"" + opaque + "\");",
        "token = \"prefix\" + \"" + opaque + "\";",
        "append(\"&next_token=" + opaque + "\");",
        "append(\"&next_token=\" + \"" + opaque + "\");",
        "const url = (\"?next_token=\") + \"" + opaque + "\";",
        "append(\"&next_token=\"\n + \"" + opaque + "\");",
        "append(\"&next_token=\");\nconst password = \"" + opaque + "\";",
        "private const string Secret = \"\"\"" + manifest + "password: " + opaque + "\n\"\"\";",
        "private const string Secret = \"\"\"\napiVersion: v1\nkind: Secret\n"
        "metadata: {name: workflow-runtime-settings-secrets}\nstringData: {SERVICE_CONFIG: " + opaque + "}\n\"\"\";",
        "private const string Secret = \"\"\"\napiVersion: v1\nkind: Secret\n"
        "metadata: {name: workflow-runtime-settings-secrets}\nstringData: {SERVICE_CONFIG: " + install + "}\n\"\"\";",
        "token = \"workflow-runtime-settings-secrets\";",
        "private const string Secret = \"\"\"\napiVersion: v1\nkind: Secret\n"
        "metadata: {name: sk-" + opaque + "}\nstringData: {SERVICE_CONFIG: placeholder}\n\"\"\";",
        "private const string Secret = \"\"\"\nmetadata: {name: workflow-runtime-settings-secrets}\n\"\"\";",
        "token = condition ? \"" + opaque + "\" : fallback;",
        "Authorization: Bearer ${{ secrets.DEPLOYMENT_ACCESS_TOKEN }}\nAuthorization: Bearer " + opaque,
        "const harmless = 1;\nconst api_key = \"" + opaque + "\";",
        "const getSecret = (options?: RequestInit): Promise<Response42> => {\n"
        "  const password = \"" + opaque + "\";\n}\n",
        "password =\n  \"" + opaque + "\";",
        "token = GetPrefix() +\n WithSuffix(\"" + opaque + "\");",
        "authorization = Bearer\t" + opaque,
        "const password = process.env.DEPLOYMENT_PASSWORD; const api_key = \"" + opaque + "\";",
        "const url = 'https://service.test/continue?token=" + opaque + "';",
        "export ACCESS_KEY=ASIA" + std::string(16, 'Z'),
        std::string("-----") + "BEGIN RSA PRIVATE KEY-----\nopaque\n-----END RSA PRIVATE KEY-----",
        "var value = IssueForRole(\"sk-" + opaque + "\");",
        "var token = IssueForRole(\"sk-" + opaque + "\");",
        "authorization = Bearer " + opaque,
        "authorization = bEaReR " + opaque,
        "token = IssueForRole(\"AKIA" + std::string(16, 'Z') + "\");",
        "token = IssueForRole(\"eyJ" + std::string(20, 'a') + "." + std::string(20, 'b') + "." + std::string(20, 'c') + "\");",
        "const value = flag ? token : fallback; password = \"" + opaque + "\";",
        "const value = flag ? {token: \"" + opaque + "\"} : fallback;",
        "const value = flag ? {password: \"" + opaque + "\"} : {token: fallback};",
        "const url = \"https://service.test/?token=" + opaque + "\";",
        std::string("-----") + "BEGIN PRIVATE KEY-----\n" + std::string(64, 'A'),
        std::string("-----") + "BEGIN RSA PRIVATE KEY-----\\n" + opaque + "\\n-----END RSA PRIVATE KEY-----",
        std::string("const pem = \"-----") + "BEGIN PRIVATE KEY-----\\n\" +\n \"" + std::string(64, 'A') + "\\n\" + \"-----END PRIVATE KEY-----\";",
        std::string("const pem = \"-----") + "BEGIN PRIVATE KEY-----\\n\"\n \"" + std::string(64, 'A') + "\\n-----END PRIVATE KEY-----\";",
        "? token : \"" + opaque + "\"\n",
        "String header = \"-----" "BEGIN PRIVATE KEY-----\";\nconst api_key = \"" + opaque + "\";",
        std::string("-----") + "BEGIN PRIVATE KEY-----\\\\n" + std::string(64, 'A') + "\\\\n-----END PRIVATE KEY-----",
    };
    for (const auto& line : safe) {
        if (shin::context::detect_secret_like_text(line, false).found) {
            std::cerr << "Unexpected assignment finding for case " << &line - safe.data() << '\n';
            return 1;
        }
    }
    for (const auto& line : blocked) {
        if (!shin::context::detect_secret_like_text(line, false).found) {
            std::cerr << "Missing secret finding for case " << &line - blocked.data() << '\n';
            return 1;
        }
    }
    {
        // A real assignment elsewhere still protects its copies inside links.
        auto source = "token: { $ref: '" + schemas + opaque + "' }\n"
                      "password: '" + opaque + "'\n";
        const auto redaction = shin::context::redact_source(source, "schema.yaml");
        if (source.find(opaque) != std::string::npos || redaction.ranges.size() != 2 ||
            !redaction.ranges.front().copied_rules || !redaction.ranges.back().rules) {
            std::cerr << "A local reference bypassed a confirmed credential copy\n";
            return 1;
        }
    }
    // The cheap separator check must admit every assignment suffix,
    // including a quoted key, mixed case and the optional Value ending.
    for (const auto* key : {"aPi_KeY", "aPiKeY", "seCRet", "passWorD", "toKeN", "access_KEY", "private_key"}) {
        for (const auto* suffix : {"", "vAlUe"}) {
            for (const auto* separator : {":", "="}) {
                const auto line = std::string("status = 7;\r\n\"app_") + key + suffix +
                    "\" \t " + separator + " \"" + opaque + "\";";
                auto masked = line;
                const auto hit = shin::context::source_range_secret(line, "fixture.js");
                const auto redaction = shin::context::redact_source(masked, "fixture.js");
                if (!hit.found || hit.kind != redaction.reason || redaction.ranges.size() != 1 ||
                    redaction.ranges.front().begin != line.find('\n') + 1 || masked.find(opaque) != line.npos) {
                    std::cerr << "Assignment prefilter lost a sensitive key or changed the range\n";
                    return 1;
                }
            }
        }
    }
    const auto suppressed = "token = \"" + opaque + "\"; // GiTlEaKs:AlLoW";
    if (shin::context::detect_secret_like_text(suppressed, true).found ||
        !shin::context::detect_secret_like_text(suppressed, false).found) return 1;
    for (const std::string newline : {"\n", "\r\n"}) {
        // A complete call can be safe while its first physical line exposes
        // a literal. Absence of a whole-file finding cannot skip that line.
        const auto line = "service.To" "ken = issue(\"" + opaque + "\"";
        auto split = "before" + newline + line + newline + ");" + newline + "after";
        const auto prefix = "before" + newline;
        const auto suffix = newline + ");" + newline + "after";
        if (shin::context::detect_secret_like_text(split, false).found ||
            !shin::context::source_range_secret(split, "service.js").found ||
            shin::context::redact_source(split, "service.js").ranges.empty() ||
            split != prefix + std::string(line.size(), ' ') + suffix) {
            std::cerr << "A raw assignment candidate did not receive physical-line review\n";
            return 1;
        }
        // Token signatures still apply to lines without assignment punctuation.
        auto header = prefix + "bEaReR " + opaque + newline;
        if (!shin::context::source_range_secret(header, "headers").found ||
            shin::context::redact_source(header, "headers").ranges.empty() ||
            header.find(opaque) != std::string::npos) return 1;
        const auto empty_secret = "APP_CLIENT" "SECRET=" + newline;
        const auto template_content = empty_secret + "APP_INSTALLATIONID=enterprise-scope-18" + newline;
        constexpr std::string_view template_path = "deploy/service.env.example";
        using shin::context::source_range_secret;
        if (source_range_secret(template_content, template_path).found ||
            !source_range_secret(template_content, "config.js").found ||
            !source_range_secret(template_content + "APP_API_" "TOKEN=" + opaque, template_path).found ||
            !source_range_secret(empty_secret + "\"" + opaque + "\"", template_path).found ||
            !source_range_secret("APP_API_" "TOKEN=" + opaque + newline + template_content, template_path).found ||
            !source_range_secret(template_content + "HEADER=Bearer " + opaque, template_path).found) {
            std::cerr << "dotenv empty assignment or secret detection regressed\n";
            return 1;
        }
    }
    {
        using shin::context::redact_source;
        const std::string left = "safe preamble\r\n";
        const std::string right = "safe conclusion\r\n";
        const std::string bearer = "F9H2m7K5z1w3" "V4u0r6Q8T9x2";
        const std::string pem_payload(64, 'A');
        const std::string middle = "password =\r\n  \"" + opaque + "\";\r\n" +
            "consume(\"" + opaque + "\");\r\n" +
            "Authorization: Bearer " + bearer + "\r\n" +
            "consume(\"" + bearer + "\");\r\n" +
            "-----" "BEGIN PRIVATE KEY-----\r\n" + pem_payload + "\r\n-----END PRIVATE KEY-----\r\n";
        const auto original = left + middle + right;
        auto projected = original;
        const auto redaction = redact_source(projected, "credentials.ts");
        if (redaction.ranges.empty() || projected.size() != original.size() ||
            shin::context::source_line_offsets(projected) != shin::context::source_line_offsets(original) ||
            !projected.starts_with(left) || !projected.ends_with(right) ||
            redaction.intersects(0, left.size()) || !redaction.intersects(left.size(), left.size() + middle.size()) ||
            projected.find(opaque) != std::string::npos || projected.find(bearer) != std::string::npos ||
            projected.find(pem_payload) != std::string::npos) {
            std::cerr << "Whole-source projection changed safe bytes or retained secret material\n";
            return 1;
        }
    }
    // Neither long safe prefixes nor non-UTF-8 source bytes waive later findings.
    const auto large = std::string(1024 * 1024, 'x') + "\n";
    if (shin::context::detect_secret_like_text(large, false).found ||
        !shin::context::detect_secret_like_text(large + "password = \"" + opaque + "\";", false).found ||
        !shin::context::detect_secret_like_text(std::string(1, static_cast<char>(0xff)) +
            "\nauthorization = Bearer " + opaque, false).found) return 1;
    // Synthetic credentials must still be detected at runtime without making
    // these fixture sources themselves look like stored project credentials.
    for (int i = 1; i < argc; ++i) {
        if (shin::context::detect_secret_like_text(shin::context::read_file(argv[i]), false).found) {
            std::cerr << "Secret scanner matched fixture source at argument " << i << '\n';
            return 1;
        }
    }
    std::cout << safe.size() + blocked.size() << " secret assignment cases passed\n";
}
