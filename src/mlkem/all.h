/*
 * The API of every level of ML-KEM, the way mlkem-native shows for a build with all of them
 * SPDX-License-Identifier: Apache-2.0 OR ISC OR MIT
 */
#ifndef ANTEIKU_MLKEM_ALL_H
#define ANTEIKU_MLKEM_ALL_H

#define MLK_CONFIG_PARAMETER_SET 512
#include <mlkem_native.h>
#undef MLK_CONFIG_PARAMETER_SET
#undef MLK_H

#define MLK_CONFIG_PARAMETER_SET 768
#include <mlkem_native.h>
#undef MLK_CONFIG_PARAMETER_SET
#undef MLK_H

#define MLK_CONFIG_PARAMETER_SET 1024
#include <mlkem_native.h>
#undef MLK_CONFIG_PARAMETER_SET
#undef MLK_H

#endif
