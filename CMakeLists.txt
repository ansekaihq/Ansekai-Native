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

FetchContent_MakeAvailable(mbedtls nlohmann_json mlkem_native)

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
target_link_libraries(anteiku PRIVATE mbedtls mbedx509 mbedcrypto anteiku_mlkem nlohmann_json::nlohmann_json Threads::Threads)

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
