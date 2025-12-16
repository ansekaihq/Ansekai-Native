// The mutex of Mbed TLS is a std::mutex of the SDK, so no platform needs pthread
#pragma once

typedef struct mbedtls_threading_mutex_t
{
    void *mutex;
    char is_valid;
} mbedtls_threading_mutex_t;
