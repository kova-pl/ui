#pragma once

#if (defined(KOVA_SDK_USE_KEEL_ABI) && KOVA_SDK_USE_KEEL_ABI) || \
    (!defined(KOVA_SDK_USE_KEEL_ABI) && !__has_include("kova/runtime/rt_types.h") && __has_include("keel/runtime/rt_types.h"))
#include "keel/runtime/rt_types.h"

typedef keel_str_t kova_str_t;

#ifndef KOVA_STR_TAG_SSO
#define KOVA_STR_TAG_SSO KEEL_STR_TAG_SSO
#define KOVA_STR_TAG_STATIC KEEL_STR_TAG_STATIC
#define KOVA_STR_TAG_ISLAND KEEL_STR_TAG_ISLAND
#define KOVA_STR_TAG_MASK KEEL_STR_TAG_MASK
#define KOVA_STR_INLINE_CAP KEEL_STR_INLINE_CAP
#endif

#ifndef kova_str_from_utf8
#define kova_str_from_utf8 keel_str_from_utf8
#define kova_str_from_static keel_str_from_static
#define kova_str_len keel_str_len
#define kova_str_data keel_str_data
#endif
#else
#include "kova/runtime/rt_types.h"
#endif
