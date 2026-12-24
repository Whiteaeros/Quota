// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// tsm_util.h - small helpers the plugin needs that are not part of the loader
// ABI. Written for this repository; nothing here is taken from the loader.

#ifndef TSM_UTIL_H
#define TSM_UTIL_H

#include <stddef.h>

// Strips ASCII blanks from both ends of a NUL-terminated string, in place.
// Leading run: spaces, tabs and carriage returns. Trailing run: the same plus
// newlines (a line read from a text file still carries its terminator).
// Safe on an empty string and on a string that is entirely blank.
void Trim(char* s);

// Copies a NUL-terminated printable-ASCII string out of memory the plugin does
// not own - a pointer read from a game structure, which may be stale.
//
// Contract, in order:
//   * out[0] is cleared first, so out is always a valid C string afterwards.
//   * A null p, an unreadable page, or a reserved/guarded page yields false.
//   * Reading stops at the end of the containing memory region, so a string
//     running up to a page boundary can never fault.
//   * At most n-1 characters are stored and the result is always terminated.
//   * Any byte outside the printable range 32..126 makes the whole call fail
//     and return false. That test is what separates a real name from a pointer
//     that happens to still be mapped.
//   * Returns true only when at least one character was copied; an empty string
//     counts as failure.
bool SafeReadStr(const void* p, char* out, size_t n);

#endif // TSM_UTIL_H
