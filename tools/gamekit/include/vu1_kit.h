// What ps2_vu1_impl.inl needs when it is compiled into game.dll.
#pragma once
#include "game_abi.h"
#include <immintrin.h>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

extern const LdHost *g_host;

namespace std
{
    inline const char *getenv(const char *) { return nullptr; } // the study switches are the program's
    template <class T> constexpr const T &max(const T &a, const T &b) { return a < b ? b : a; }
    template <class T> constexpr const T &min(const T &a, const T &b) { return b < a ? b : a; }
    template <class T> void copy(const T *from, const T *end, T *to) { while (from != end) *to++ = *from++; }
}

static inline void noteVu0DataAddress(bool, uint32_t) {} // only counts for the program's own check

#include "ps2_vu1.h"
#include "ps2_vu1_detail.h"
