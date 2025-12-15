cmake_minimum_required(VERSION 3.24)

project(anteiku_native VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The static parts end up inside a shared library, an engine loads it at run time
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(ANTEIKU_SHARED "Build the SDK as a shared library, iOS and consoles want it static" ON)
option(ANTEIKU_EXAMPLES "Build the examples" ON)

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

add_library(anteiku_quic STATIC
    "${CMAKE_CURRENT_BINARY_DIR}/generated/ngtcp2_crypto_mbedtls.c"
    "${ngtcp2_SOURCE_DIR}/crypto/shared.c"
    "${picotls_SOURCE_DIR}/lib/picotls.c"
    "${picotls_SOURCE_DIR}/lib/hpke.c"
    "${picotls_SOURCE_DIR}/lib/pembase64.c"
    "${picotls_SOURCE_DIR}/lib/mbedtls.c"
)
target_include_directories(anteiku_quic SYSTEM PUBLIC "${ngtcp2_SOURCE_DIR}/crypto/includes" "${picotls_SOURCE_DIR}/include")
target_include_directories(anteiku_quic
    PRIVATE "${ngtcp2_SOURCE_DIR}/crypto" "${ngtcp2_SOURCE_DIR}/lib" "${ngtcp2_BINARY_DIR}"
)
target_compile_definitions(anteiku_quic PRIVATE HAVE_CONFIG_H)
target_link_libraries(anteiku_quic PUBLIC ngtcp2_static nghttp3_static mbedtls mbedx509 mbedcrypto)
set_target_properties(anteiku_quic PROPERTIES C_VISIBILITY_PRESET hidden)

foreach(part ngtcp2_static nghttp3_static)
    set_target_properties(${part} PROPERTIES C_VISIBILITY_PRESET hidden)
endforeach()

# The three levels in one static part, its functions stay inside the SDK
add_library(anteiku_mlkem STATIC src/mlkem/all.c)
target_include_directories(anteiku_mlkem PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/mlkem" "${mlkem_native_SOURCE_DIR}/mlkem")
target_compile_definitions(anteiku_mlkem PUBLIC MLK_CONFIG_FILE="mlkem_config.h")
set_target_properties(anteiku_mlkem PROPERTIES C_STANDARD 99 C_VISIBILITY_PRESET hidden)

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
    "const unsigned char anteiku::tls::kRoots[] = {${bundle} 0x00};\n"
    "const std::size_t anteiku::tls::kRootsSize = sizeof(anteiku::tls::kRoots);\n")

set(sources
    src/capi.cpp
    src/client.cpp
    src/http.cpp
    src/kem.cpp
    src/link.cpp
    src/net.cpp
    src/realtime.cpp
    src/rooms.cpp
    src/siv.cpp
    src/storage.cpp
    src/tls.cpp
    src/webtransport.cpp
    src/websocket.cpp
    src/wire.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/generated/roots.cpp"
)

if(ANTEIKU_SHARED)
    add_library(anteiku SHARED ${sources})
    target_compile_definitions(anteiku PRIVATE ANTEIKU_BUILDING PUBLIC ANTEIKU_SHARED)
else()
    add_library(anteiku STATIC ${sources})
endif()

target_include_directories(anteiku
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

# Only the C API leaves the library, everything else stays inside
set_target_properties(anteiku PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# A shared library shows only the C API, an engine that brings its own Mbed TLS keeps it
if(ANTEIKU_SHARED AND APPLE)
    target_link_options(anteiku PRIVATE "LINKER:-exported_symbol,_anteiku_*")
elseif(ANTEIKU_SHARED AND NOT WIN32)
    target_link_options(anteiku PRIVATE "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map" "LINKER:--exclude-libs,ALL")
endif()

find_package(Threads REQUIRED)
target_link_libraries(anteiku PRIVATE anteiku_quic mbedtls mbedx509 mbedcrypto anteiku_mlkem nlohmann_json::nlohmann_json Threads::Threads)

if(WIN32)
    target_link_libraries(anteiku PRIVATE ws2_32 bcrypt)
endif()

if(MSVC)
    target_compile_options(anteiku PRIVATE /W4 /utf-8)
else()
    target_compile_options(anteiku PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Programs the end to end tests of the backend run against a real server
if(ANTEIKU_EXAMPLES)
    foreach(example smoke rooms live links)
        add_executable(anteiku_${example} examples/${example}.c)
        target_link_libraries(anteiku_${example} PRIVATE anteiku)

        if(NOT WIN32)
            target_link_libraries(anteiku_${example} PRIVATE m)
        endif()
    endforeach()

    # The mode of RFC 8452 against vectors of another implementation, it reaches inside the library
    add_executable(anteiku_siv tests/siv.cpp src/siv.cpp)
    target_include_directories(anteiku_siv PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(anteiku_siv PRIVATE mbedcrypto)
endif()
