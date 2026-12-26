cmake_minimum_required(VERSION 3.24)

project(ansekai_native VERSION 1.4.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The static parts end up inside a shared library, an engine loads it at run time
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(ANSEKAI_SHARED "Build the SDK as a shared library, iOS and consoles want it static" ON)
option(ANSEKAI_EXAMPLES "Build the examples" ON)

include(FetchContent)

# TLS and crypto: the same library on every platform, so a game behaves the same on a phone and on a desktop
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/config.h" CACHE FILEPATH "" FORCE)

FetchContent_Declare(
    mbedtls
    URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.7/mbedtls-3.6.7.tar.bz2
    URL_HASH SHA256=a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# ML-KEM for the key exchanges that don't trust TLS alone, built below from its sources
FetchContent_Declare(
    mlkem_native
    URL https://github.com/pq-code-package/mlkem-native/archive/refs/tags/v2.0.0.tar.gz
    URL_HASH SHA256=76bf71771f09a25f30463218974ae10752d72bca34bbc470c7f6f8655f51d622
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# WebTransport: QUIC from ngtcp2, HTTP/3 from nghttp3, the TLS 1.3 of QUIC from picotls on top of the same Mbed TLS
set(ENABLE_LIB_ONLY ON CACHE BOOL "" FORCE)
set(ENABLE_STATIC_LIB ON CACHE BOOL "" FORCE)
set(ENABLE_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    ngtcp2
    URL https://github.com/ngtcp2/ngtcp2/releases/download/v1.25.0/ngtcp2-1.25.0.tar.xz
    URL_HASH SHA256=2a34d2484ba17847a5d11965704e9dd0fac4c6d8efc75ffe1ec7de66d8c6b6fb
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_Declare(
    nghttp3
    URL https://github.com/ngtcp2/nghttp3/releases/download/v1.18.0/nghttp3-1.18.0.tar.xz
    URL_HASH SHA256=aad782c23d3f01bd4bb52c8bac7a553b631ef8115fd1612703df6183449fef19
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    PATCH_COMMAND ${CMAKE_COMMAND} -DFILE=<SOURCE_DIR>/CMakeLists.txt -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/no_check.cmake"
)

# picotls has no releases, a commit of its main branch
FetchContent_Declare(
    picotls
    URL https://github.com/h2o/picotls/archive/1ecbc754fc0a7064b321177175fa0c79e4edcc5e.tar.gz
    URL_HASH SHA256=bf3124ec6e1247983839e1b78839b36f7cea803c6d66e3653926c2dcd65765f5
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR none # Only its sources are used, its build wants OpenSSL
)

FetchContent_MakeAvailable(mbedtls nlohmann_json mlkem_native ngtcp2 nghttp3 picotls)

# The picotls glue of ngtcp2 names the OpenSSL backend of picotls, the Mbed TLS one has the same algorithms under other names
file(READ "${ngtcp2_SOURCE_DIR}/crypto/picotls/picotls.c" glue)
string(REPLACE "#include <picotls/openssl.h>" "#include <picotls/mbedtls.h>\n#define PTLS_OPENSSL_HAVE_CHACHA20_POLY1305 1" glue "${glue}")
string(REPLACE "ptls_openssl_" "ptls_mbedtls_" glue "${glue}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/ngtcp2_crypto_mbedtls.c" "${glue}")

add_library(ansekai_quic STATIC
    "${CMAKE_CURRENT_BINARY_DIR}/generated/ngtcp2_crypto_mbedtls.c"
    "${ngtcp2_SOURCE_DIR}/crypto/shared.c"
    "${picotls_SOURCE_DIR}/lib/picotls.c"
    "${picotls_SOURCE_DIR}/lib/hpke.c"
    "${picotls_SOURCE_DIR}/lib/pembase64.c"
    "${picotls_SOURCE_DIR}/lib/mbedtls.c"
)
# nghttp3 gives its headers only to an installed copy, a machine without nghttp3 of its own needs them from here
# and one with it must not take those of the system, they can be of another version
target_include_directories(ansekai_quic SYSTEM PUBLIC "${ngtcp2_SOURCE_DIR}/crypto/includes" "${picotls_SOURCE_DIR}/include" "${nghttp3_BINARY_DIR}/lib/includes"
                                                      "${nghttp3_SOURCE_DIR}/lib/includes")
target_include_directories(ansekai_quic
    PRIVATE "${ngtcp2_SOURCE_DIR}/crypto" "${ngtcp2_SOURCE_DIR}/lib" "${ngtcp2_BINARY_DIR}"
)
target_compile_definitions(ansekai_quic PRIVATE HAVE_CONFIG_H)
# The log of picotls keeps a state for the whole process that its threads touch without a lock, the SDK never reads it
target_compile_definitions(ansekai_quic PUBLIC PTLS_HAVE_LOG=0)
target_link_libraries(ansekai_quic PUBLIC ngtcp2_static nghttp3_static mbedtls mbedx509 mbedcrypto)
# The glue of ngtcp2 picks its max and min with _Generic, Visual Studio needs C11 for it
set_target_properties(ansekai_quic PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden)

# On Windows picotls keeps what it misses of POSIX next to its Visual Studio project, its headers bring windows.h along
if(WIN32)
    target_sources(ansekai_quic PRIVATE "${picotls_SOURCE_DIR}/picotlsvs/picotls/wintimeofday.c")
    target_include_directories(ansekai_quic SYSTEM PUBLIC "${picotls_SOURCE_DIR}/picotlsvs/picotls")
    target_compile_definitions(ansekai_quic PUBLIC _WINDOWS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

foreach(part ngtcp2_static nghttp3_static)
    set_target_properties(${part} PROPERTIES C_VISIBILITY_PRESET hidden)
endforeach()

# The three levels in one static part, its functions stay inside the SDK
add_library(ansekai_mlkem STATIC src/mlkem/all.c)
target_include_directories(ansekai_mlkem PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/mlkem" "${mlkem_native_SOURCE_DIR}/mlkem")
target_compile_definitions(ansekai_mlkem PUBLIC MLK_CONFIG_FILE="mlkem_config.h")
set_target_properties(ansekai_mlkem PROPERTIES C_STANDARD 99 C_VISIBILITY_PRESET hidden)

# Its threads lock through our mutexes, the same code runs where there is no pthread
foreach(part mbedcrypto mbedx509 mbedtls)
    target_include_directories(${part} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls")
endforeach()

# The roots that a server certificate is checked against, built into the library
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cacert.pem" bundle HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bundle "${bundle}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/roots.cpp"
    "// Generated from third_party/cacert.pem, the Mozilla roots as curl publishes them\n"
    "#include \"roots.hpp\"\n"
    "const unsigned char ansekai::tls::kRoots[] = {${bundle} 0x00};\n"
    "const std::size_t ansekai::tls::kRootsSize = sizeof(ansekai::tls::kRoots);\n")

set(sources
    src/capi.cpp
    src/client.cpp
    src/fields.cpp
    src/http.cpp
    src/kem.cpp
    src/link.cpp
    src/net.cpp
    src/pico.cpp
    src/realtime.cpp
    src/rooms.cpp
    src/siv.cpp
    src/storage.cpp
    src/timeline.cpp
    src/tls.cpp
    src/webtransport.cpp
    src/websocket.cpp
    src/websocket_file.cpp
    src/wire.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/generated/roots.cpp"
)

if(ANSEKAI_SHARED)
    add_library(ansekai SHARED ${sources})
    target_compile_definitions(ansekai PRIVATE ANSEKAI_BUILDING PUBLIC ANSEKAI_SHARED)
else()
    add_library(ansekai STATIC ${sources})
endif()

target_compile_definitions(ansekai PRIVATE ANSEKAI_SDK_VERSION="${PROJECT_VERSION}")

target_include_directories(ansekai
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

# Only the C API leaves the library, everything else stays inside
set_target_properties(ansekai PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# A shared library shows only the C API, an engine that brings its own Mbed TLS keeps it
if(ANSEKAI_SHARED AND APPLE)
    target_link_options(ansekai PRIVATE "LINKER:-exported_symbol,_ansekai_*")
elseif(ANSEKAI_SHARED AND NOT WIN32)
    target_link_options(ansekai PRIVATE "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map" "LINKER:--exclude-libs,ALL")
endif()

find_package(Threads REQUIRED)
target_link_libraries(ansekai PRIVATE ansekai_quic mbedtls mbedx509 mbedcrypto ansekai_mlkem nlohmann_json::nlohmann_json Threads::Threads)

if(WIN32)
    target_link_libraries(ansekai PRIVATE ws2_32 bcrypt)
endif()

if(MSVC)
    target_compile_options(ansekai PRIVATE /W4 /utf-8)
else()
    target_compile_options(ansekai PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Programs the end to end tests of the backend run against a real server
if(ANSEKAI_EXAMPLES)
    foreach(example smoke rooms live links files sync)
        add_executable(ansekai_${example} examples/${example}.c)
        target_link_libraries(ansekai_${example} PRIVATE ansekai)

        if(NOT WIN32)
            target_link_libraries(ansekai_${example} PRIVATE m)
        endif()
    endforeach()

    # The timeline of the C API, it needs no server
    add_executable(ansekai_timeline tests/timeline.c)
    target_link_libraries(ansekai_timeline PRIVATE ansekai)

    if(NOT WIN32)
        target_link_libraries(ansekai_timeline PRIVATE m)
    endif()

    # Faults of the network for the tests on Linux: a name that never resolves and ports that refuse
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(ansekai_dns examples/dns.c)
        target_link_libraries(ansekai_dns PRIVATE ansekai)

        add_library(ansekai_netfault SHARED tests/netfault.c)
        target_link_libraries(ansekai_netfault PRIVATE ${CMAKE_DL_LIBS})
    endif()

    # Which key exchange a connection agreed on, it reaches inside the library
    add_executable(ansekai_tls_group tests/tls_group.cpp src/tls.cpp src/pico.cpp src/net.cpp src/kem.cpp src/fields.cpp src/webtransport.cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/roots.cpp")
    target_include_directories(ansekai_tls_group PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_link_libraries(ansekai_tls_group PRIVATE ansekai_quic mbedtls mbedx509 mbedcrypto ansekai_mlkem nlohmann_json::nlohmann_json Threads::Threads)

    if(WIN32)
        target_link_libraries(ansekai_tls_group PRIVATE ws2_32 bcrypt)
    endif()

    # The mode of RFC 8452 against vectors of another implementation, it reaches inside the library
    add_executable(ansekai_siv tests/siv.cpp src/siv.cpp)
    target_include_directories(ansekai_siv PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(ansekai_siv PRIVATE mbedcrypto)

    # Who can read the session file, it reaches inside the library
    if(NOT WIN32)
        add_executable(ansekai_storage tests/storage.cpp src/storage.cpp src/fields.cpp)
        target_include_directories(ansekai_storage PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(ansekai_storage PRIVATE nlohmann_json::nlohmann_json)

        # The parts of the library against a small server of the tests on this machine, they reach inside it and share one build of it
        add_library(ansekai_inside STATIC ${sources} tests/server.cpp)
        target_compile_definitions(ansekai_inside PRIVATE ANSEKAI_SDK_VERSION="${PROJECT_VERSION}")
        target_include_directories(ansekai_inside PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_link_libraries(ansekai_inside PUBLIC ansekai_quic mbedtls mbedx509 mbedcrypto ansekai_mlkem nlohmann_json::nlohmann_json Threads::Threads)
        target_compile_options(ansekai_inside PRIVATE -Wall -Wextra)

        foreach(test wire http roads client calls)
            add_executable(ansekai_test_${test} tests/${test}.cpp)
            target_link_libraries(ansekai_test_${test} PRIVATE ansekai_inside)
        endforeach()
    endif()
endif()
