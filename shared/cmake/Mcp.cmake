include(FetchContent)
FetchContent_Declare(shin_mcp
    URL https://codeload.github.com/jesspig/modelcontextprotocol-cpp-sdk/tar.gz/2304f1bb43e37034f5abf51fd9bd44f555966942
    URL_HASH SHA256=66370718e998119f8bc17c1ac00c8e67d3e1b36ca8d88b84ef3d5aecbe468553
    SOURCE_SUBDIR shin-unused-upstream-build
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(shin_mcp)
find_package(Threads REQUIRED)

# The pinned SDK queues an unready future and polls every 10 ms. Wake the
# existing response worker when an async tool finishes, including errors.
# Only transform build-tree copies. Keep the fallback for other SDK handlers
# and re-review each insertion when updating the pin.
set(shin_mcp_overlay "${CMAKE_CURRENT_BINARY_DIR}/shin-mcp-sdk")
function(shin_mcp_overlay_source path anchor replacement)
    set(source "${shin_mcp_SOURCE_DIR}/${path}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" contents)
    string(REPLACE "\r\n" "\n" contents "${contents}")
    string(FIND "${contents}" "${anchor}" first)
    string(FIND "${contents}" "${anchor}" last REVERSE)
    if(first LESS 0 OR NOT first EQUAL last)
        message(FATAL_ERROR "Review the MCP response notification hook in ${path}")
    endif()
    string(REPLACE "${anchor}" "${replacement}" contents "${contents}")
    file(CONFIGURE OUTPUT "${shin_mcp_overlay}/${path}" CONTENT "${contents}" @ONLY)
endfunction()

shin_mcp_overlay_source(include/mcp/protocol/McpSessionHandler.hpp
    "void Start();" [=[void Start();
    void NotifyToolResponseReady() {
        // Serialize with the predicate-to-wait transition. The future
        // itself is the durable readiness flag, even before enqueue.
        { std::lock_guard<std::mutex> lock(response_queue_mutex_); }
        response_cv_.notify_one();
    }]=])
shin_mcp_overlay_source(src/protocol/McpSessionHandler.cpp
    "response_cv_.wait_for(lock, kResponsePollInterval, [this] {"
    [=[response_cv_.wait_for(lock, kResponsePollInterval, [this, &waiting] {
            for (const auto& item : waiting)
                if (item.future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
                    return true;]=])
shin_mcp_overlay_source(src/server/McpServer.cpp
    [=[[tool, ctx = std::move(ctx), captured_promise,
         request_state_key = std::move(request_state_key)]() mutable {]=]
    [=[[tool, ctx = std::move(ctx), captured_promise, session = handler_,
         request_state_key = std::move(request_state_key)]() mutable {
            struct Completion {
                std::shared_ptr<McpSessionHandler> owner;
                ~Completion() { owner->NotifyToolResponseReady(); }
            } completion{std::move(session)};]=])

# Compile the pinned protocol/server subset with our normal toolchain, without
# upstream auto-LTO, native-CPU flags, HTTP/client transports or examples.
add_library(shin-mcp-sdk STATIC
    ${shin_mcp_SOURCE_DIR}/src/core/JsonValue.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/JsonParser.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/JsonRpc.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/McpTypesTools.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/McpTypesResults.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/McpTypesNotifications.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/McpTypesTasks.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/McpTypesParams.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/Content.cpp
    ${shin_mcp_SOURCE_DIR}/src/core/Capabilities.cpp
    ${shin_mcp_SOURCE_DIR}/src/detail/AtomicJsonFile.cpp
    ${shin_mcp_SOURCE_DIR}/src/protocol/WireCodec.cpp
    ${shin_mcp_overlay}/src/protocol/McpSessionHandler.cpp
    ${shin_mcp_overlay}/src/server/McpServer.cpp
    ${shin_mcp_SOURCE_DIR}/src/server/FileTaskStore.cpp)
target_include_directories(shin-mcp-sdk SYSTEM PUBLIC ${shin_mcp_overlay}/include ${shin_mcp_SOURCE_DIR}/include)
target_include_directories(shin-mcp-sdk PRIVATE ${shin_mcp_SOURCE_DIR}/src)
# The SDK reports source locations through __FILE__. Keep those diagnostics
# useful while preventing a machine-specific FetchContent path from entering
# packaged binaries.
if(CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$")
    target_compile_options(shin-mcp-sdk PRIVATE
        "-fmacro-prefix-map=${shin_mcp_SOURCE_DIR}=shin-mcp-sdk"
        "-fmacro-prefix-map=${shin_mcp_overlay}=shin-mcp-sdk")
endif()
target_link_libraries(shin-mcp-sdk PUBLIC Threads::Threads)
if(WIN32)
    target_compile_definitions(shin-mcp-sdk PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
