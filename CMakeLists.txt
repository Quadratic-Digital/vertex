cmake_minimum_required(VERSION 3.16)
project(smart-alb VERSION 0.3.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ── Dependencies ──────────────────────────────────────────────────────
find_package(CURL REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

include(FetchContent)
FetchContent_Declare(cjson
    GIT_REPOSITORY https://github.com/DaveGamble/cJSON.git
    GIT_TAG        v1.7.17
)
set(ENABLE_CJSON_TEST OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_AND_STATIC_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(cjson)

# ── Core daemon ───────────────────────────────────────────────────────
add_executable(smart-alb
    core/src/main.c
    core/src/config.c
    core/src/state.c
    core/src/router.c
    core/src/ingestion.c
    core/src/proxy.c
    core/src/monitor.c
    core/src/plugin.c
    core/src/http_parse.c
    core/src/tls_ctx.c
    core/src/conn_pool.c
    core/src/circuit.c
    core/src/rate_limit.c
    core/src/prom.c
    core/src/access_log.c
    core/src/worker.c
    core/src/route_table.c
    core/src/healthcheck.c
    core/src/admin.c
)

target_include_directories(smart-alb PRIVATE
    core/include
    ${cjson_SOURCE_DIR}
)

target_link_libraries(smart-alb PRIVATE
    CURL::libcurl
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    ${CMAKE_DL_LIBS}
    cjson
    m
)

# ── Unit tests ────────────────────────────────────────────────────────
add_executable(smart-alb-tests
    tests/test_main.c
    core/src/http_parse.c
    core/src/circuit.c
    core/src/rate_limit.c
    core/src/conn_pool.c
    core/src/route_table.c
    core/src/prom.c
    core/src/access_log.c
)

target_include_directories(smart-alb-tests PRIVATE
    core/include
    ${cjson_SOURCE_DIR}
)

target_link_libraries(smart-alb-tests PRIVATE
    Threads::Threads
    cjson
    m
)

target_compile_definitions(smart-alb-tests PRIVATE ALB_TEST_BUILD)

# ── Plugin helper macro ──────────────────────────────────────────────
set(PLUGIN_COMMON_SRCS
    plugins/common/http.c
    plugins/common/k8s.c
)
set(PLUGIN_COMMON_INCLUDES
    core/include
    plugins/common
    ${cjson_SOURCE_DIR}
)

function(add_plugin name)
    cmake_parse_arguments(PLUGIN "" "" "SOURCES;EXTRA_LIBS" ${ARGN})
    add_library(plugin-${name} SHARED ${PLUGIN_SOURCES} ${PLUGIN_COMMON_SRCS})
    target_include_directories(plugin-${name} PRIVATE ${PLUGIN_COMMON_INCLUDES})
    target_link_libraries(plugin-${name} PRIVATE CURL::libcurl cjson ${PLUGIN_EXTRA_LIBS})
    set_target_properties(plugin-${name} PROPERTIES
        PREFIX "lib"
        OUTPUT_NAME "plugin-${name}"
    )
endfunction()

add_plugin(aws-ecs SOURCES plugins/aws/ecs.c)
add_plugin(azure-aci SOURCES plugins/azure/aci.c)
add_plugin(azure-aks SOURCES plugins/azure/aks.c)
add_plugin(gcp-cloudrun SOURCES plugins/gcp/cloudrun.c EXTRA_LIBS OpenSSL::SSL OpenSSL::Crypto)
add_plugin(gcp-gke     SOURCES plugins/gcp/gke.c     EXTRA_LIBS OpenSSL::SSL OpenSSL::Crypto)

# ── Agent sidecar ─────────────────────────────────────────────────────
add_executable(alb-agent agent/agent.c)
target_include_directories(alb-agent PRIVATE core/include ${cjson_SOURCE_DIR})
target_link_libraries(alb-agent PRIVATE cjson)

# ── Install ───────────────────────────────────────────────────────────
install(TARGETS smart-alb alb-agent RUNTIME DESTINATION bin)
install(TARGETS
    plugin-aws-ecs plugin-azure-aci plugin-azure-aks
    plugin-gcp-cloudrun plugin-gcp-gke
    LIBRARY DESTINATION lib/smart-alb/plugins
)
install(FILES config/alb.json DESTINATION etc/smart-alb)
