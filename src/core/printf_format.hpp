// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Marks a printf-style function so the compiler checks its calls. MinGW's GCC checks the plain `printf` archetype
// against Microsoft's old printf, which has no %zu or %lld; the C99 formats used here are checked as gnu_printf there
// (the UCRT's vsnprintf takes them).
#if defined(__MINGW32__)
#  define TM_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(gnu_printf, fmt_index, first_arg)))
#else
#  define TM_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(printf, fmt_index, first_arg)))
#endif
