# Third-party components

The project license applies to Shin's code. Dependencies keep their original
licenses and copyright notices. The exact source pins and archive hashes are in
the referenced build files; system-library versions depend on the build host.

| Component | Source selection | License notices |
| --- | --- | --- |
| nlohmann JSON | Vendored 3.12.0 | `third_party/nlohmann/LICENSE.MIT` |
| simdjson | Vendored 5.4.1 | `third_party/simdjson/LICENSE-MIT`, `LICENSE-APACHE-2.0` |
| pugixml | Vendored 1.16 | `third_party/pugixml/LICENSE.MIT` |
| Tree-sitter runtime | Vendored 0.27.3 | Runtime MIT; Unicode notice in `src/unicode/LICENSE` |
| Java, C++, TypeScript/TSX grammars | 0.23.5, 0.23.4, 0.23.2 | Each grammar's `LICENSE` and `UPSTREAM.json` |
| Objective-C/Objective-C++ grammar | Vendored 0.1.0, `third_party/tree-sitter-objcpp/UPSTREAM.json` | Upstream MIT `LICENSE` |
| Python, Groovy, C# and CSS grammars | Pinned in each grammar's `UPSTREAM.json` under `third_party/` | Each grammar's MIT `LICENSE` |
| YAML, HCL and Go template grammars | Pinned in each grammar's `UPSTREAM.json` under `third_party/` | Each grammar's MIT `LICENSE` |
| C, Kotlin and SQL grammars | 0.24.2, 1.1.0 and 0.3.13 | Each grammar's MIT `LICENSE` and `UPSTREAM.json` |
| Dockerfile, Bash and TOML grammars | 0.2.0, 0.25.1 and 0.7.0 | Each grammar's MIT `LICENSE` and `UPSTREAM.json` |
| utf8proc | Vendored 2.12.0, `third_party/utf8proc/UPSTREAM.json` | MIT and Unicode data notices in `LICENSE.md` |
| RE2 | 2025-11-05, `shared/cmake/Regex.cmake` | Upstream BSD-3-Clause `LICENSE` |
| Abseil | 20260817.0, `shared/cmake/Regex.cmake` | Upstream Apache-2.0 `LICENSE` |
| MCP C++ SDK | Commit pinned in `shared/cmake/Mcp.cmake` | Upstream MIT `LICENSE` |
| toml++ | 3.4.0, `observer/cmake/ClientConfig.cmake` | Upstream MIT `LICENSE` |
| LibYAML | 0.2.5, `observer/cmake/ClientConfig.cmake` | Upstream MIT `License` |
| Dear ImGui | 1.93.0, `observer/tray/CMakeLists.txt` | Upstream MIT `LICENSE.txt` |
| FTXUI | 7.0.3, `shared/cmake/Ftxui.cmake` | Upstream MIT `LICENSE` |
| SQLite | 3.54.1, `shared/cmake/SQLite.cmake` | Upstream public-domain dedication: https://www.sqlite.org/copyright.html |
| libuv | 1.53.0, `shared/cmake/Coordinator.cmake` | Upstream MIT `LICENSE` and `LICENSE-extra` |
| mimalloc | Optional Linux 3.6.1, `shared/cmake/CoreAllocator.cmake` | Upstream MIT `LICENSE` |

The vendored Tree-sitter source also includes its wasm libc license files.
Preserve them when redistributing those sources, even when that code is not
compiled by the native build.

SQLite is compiled statically from the same checksum-pinned amalgamation on every
platform, with FTS5 and thread safety enabled. OpenSSL Crypto is selected through
the component build configuration. Record actual versions and linkage for each
release. The macOS local kit copies its runtime Crypto dependency and its license;
other component packages may require provisioned system libraries. Do not assume
that one package's dependency inventory describes another package.

The macOS/Linux Sand terminal monitor links FTXUI statically; it needs no
curses/ncurses or terminfo runtime library. Native installations include FTXUI's
MIT notice at `share/shin-observer/licenses/ftxui/LICENSE`.

CMake installs applicable license texts below each component's `share` directory.
The [portable distribution contract](docs/machine/portable-distribution-v1.json)
lists the notices in the default Core installation. The optional Linux allocator
has its own entry. Core links RE2 and Abseil statically and installs their
notices under both component license directories.
Package qualification checks the extracted payload, including notices and dynamic
library dependencies. This source inventory does not claim a vulnerability audit
or qualification of an unbuilt platform.

The MCP SDK stays on its existing protocol-only commit. The reviewed 0.3.11
server subset requires HTTP trigger/webhook symbols. Adopting it needs a separate
transport review. The [build](shared/cmake/Mcp.cmake) applies a local change to
build-tree copies of the session handler and server. Completed tool calls wake
the response worker immediately. The build verifies each insertion point and
keeps the original MIT notice. This change affects the MCP adapter contract.
Reconnect an older running Shin adapter after updating the kit.
