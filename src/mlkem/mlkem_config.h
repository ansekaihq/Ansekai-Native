/*
 * What the SDK asks of mlkem-native, read in place of its own configuration
 * SPDX-License-Identifier: Apache-2.0 OR ISC OR MIT
 */
#ifndef MLK_CONFIG_H
#define MLK_CONFIG_H

/* All three levels in one build, each under anteiku_mlkem512_, anteiku_mlkem768_ or anteiku_mlkem1024_ */
#define MLK_CONFIG_NAMESPACE_PREFIX anteiku_mlkem
#define MLK_CONFIG_MULTILEVEL_BUILD

/* Only the functions that take their randomness from the caller, the SDK draws it from Mbed TLS on every platform */
#define MLK_CONFIG_NO_RANDOMIZED_API

/* Nothing of the inside is visible outside the one file that builds it */
#if defined(MLK_BUILD_INTERNAL)
#define MLK_CONFIG_INTERNAL_API_QUALIFIER static
#endif

#endif /* !MLK_CONFIG_H */
