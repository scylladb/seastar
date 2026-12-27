/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
/*
 * Copyright (C) 2015 Scylladb, Ltd.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <type_traits>
#include <utility>
#include <seastar/core/unaligned.hh>

namespace seastar {

namespace internal {

static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big,
        "mixed-endian platforms are not supported");

// Types whose byte order can be converted. This doesn't depend on whether a
// particular conversion needs a swap, so that the set of supported types is the
// same on all platforms.
template <typename T>
concept byte_order_convertible = std::is_scoped_enum_v<T> || requires (T x) { std::byteswap(x); };

// Converts between the native byte order and Order, in either direction.
template <std::endian Order, byte_order_convertible T>
constexpr T convert_byte_order(T x) noexcept {
    if constexpr (Order == std::endian::native) {
        return x;
    } else if constexpr (std::is_scoped_enum_v<T>) {
        return static_cast<T>(std::byteswap(std::to_underlying(x)));
    } else {
        return std::byteswap(x);
    }
}

}

template <typename T>
inline T cpu_to_le(T x) noexcept {
  return internal::convert_byte_order<std::endian::little>(x);
}
template <typename T>
inline T le_to_cpu(T x) noexcept {
  return internal::convert_byte_order<std::endian::little>(x);
}

template <typename T>
inline T cpu_to_be(T x) noexcept {
  return internal::convert_byte_order<std::endian::big>(x);
}
template <typename T>
inline T be_to_cpu(T x) noexcept {
  return internal::convert_byte_order<std::endian::big>(x);
}

template <typename T>
inline T cpu_to_le(const unaligned<T>& v) noexcept {
    return cpu_to_le(T(v));
}

template <typename T>
inline T le_to_cpu(const unaligned<T>& v) noexcept {
    return le_to_cpu(T(v));
}

template <typename T>
inline
T
read_le(const char* p) noexcept {
    T datum;
    std::copy_n(p, sizeof(T), reinterpret_cast<char*>(&datum));
    return le_to_cpu(datum);
}

template <typename T>
inline
void
write_le(char* p, T datum) noexcept {
    datum = cpu_to_le(datum);
    std::copy_n(reinterpret_cast<const char*>(&datum), sizeof(T), p);
}

template <typename T>
inline
T
read_be(const char* p) noexcept {
    T datum;
    std::copy_n(p, sizeof(T), reinterpret_cast<char*>(&datum));
    return be_to_cpu(datum);
}

template <typename T>
inline
void
write_be(char* p, T datum) noexcept {
    datum = cpu_to_be(datum);
    std::copy_n(reinterpret_cast<const char*>(&datum), sizeof(T), p);
}

template <typename T>
inline
T
consume_be(const char*& p) noexcept {
    auto ret = read_be<T>(p);
    p += sizeof(T);
    return ret;
}

template <typename T>
inline
void
produce_be(char*& p, T datum) noexcept {
    write_be<T>(p, datum);
    p += sizeof(T);
}


}
