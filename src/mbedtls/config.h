// What the SDK adds to the default configuration of Mbed TLS, it is read after the default one
#pragma once

// Several threads of the SDK use TLS at once, they lock through the mutexes of the SDK on every platform
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_ALT

// The self tests are never run by the SDK, and their counter in the curve code is written by every thread without a lock
#undef MBEDTLS_SELF_TEST

// The crypto runs inside the game, no other process shares its buffers, so PSA works on them in place
// picotls gives SIZE_MAX as the room of an output, a copy of the buffer that size can't be made
#define MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS
