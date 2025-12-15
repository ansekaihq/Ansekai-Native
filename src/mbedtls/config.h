// What the SDK adds to the default configuration of Mbed TLS, it is read after the default one
#pragma once

// Several threads of the SDK use TLS at once, they lock through the mutexes of the SDK on every platform
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_ALT

// The self tests are never run by the SDK, and their counter in the curve code is written by every thread without a lock
#undef MBEDTLS_SELF_TEST
