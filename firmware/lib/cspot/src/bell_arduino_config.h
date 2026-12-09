// STLink: options the cspot/bell CMake passed with -D (Arduino does not allow defining them per library)
#pragma once
#ifndef PB_ENABLE_MALLOC
#define PB_ENABLE_MALLOC 1
#endif
#ifndef PB_FIELD_32BIT
#define PB_FIELD_32BIT 1
#endif
#ifndef BELL_ONLY_CJSON
#define BELL_ONLY_CJSON 1
#endif
#ifndef BELL_DISABLE_FMT
#define BELL_DISABLE_FMT 1
#endif
#ifndef BELL_DISABLE_REGEX
#define BELL_DISABLE_REGEX 1
#endif
#ifndef BELL_DISABLE_CODECS
#define BELL_DISABLE_CODECS 1
#endif
#ifndef USE_DEFAULT_STDLIB
#define USE_DEFAULT_STDLIB 1
#endif
#ifndef TARGET_OS_IPHONE
#define TARGET_OS_IPHONE 0
#endif
