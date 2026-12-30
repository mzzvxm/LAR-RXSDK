/**
 * @file        base/stack_reservation.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstddef>

namespace rex::platform {

// The address space to set aside for a Windows thread or fiber stack of the asked size. 0 keeps the
// executable's default. A small request still gets 1 MiB, the usual default: reserved pages cost
// no memory until the stack reaches them.
constexpr size_t StackReservation(size_t stack_size) {
  return stack_size == 0 ? 0 : std::max(stack_size, size_t{1} << 20);
}

}  // namespace rex::platform
