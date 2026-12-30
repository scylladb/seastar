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
 * Copyright (C) 2016 Cloudius Systems, Ltd.
 */
#pragma once

#include <ostream>
#include <seastar/core/internal/fmt.hh>

/// \addtogroup logging
/// @{

namespace seastar {

/// \brief This class is a wrapper for a lazy evaluation of a value.
///
/// The value is evaluated by a functor that gets no parameters, which is
/// provided to a lazy_value constructor.
///
/// The instance may be created only using seastar::value_of helper function.
///
/// The evaluation is triggered by operator().
template<typename Func>
class lazy_eval {
private:
    Func _func;

private:
    lazy_eval(Func&& f) : _func(std::forward<Func>(f)) {}

public:
    /// \brief Evaluate a value.
    ///
    /// \return the evaluated value
    auto operator()() {
        return _func();
    }

    /// \brief Evaluate a value (const version).
    ///
    /// \return the evaluated value
    auto operator()() const {
        return _func();
    }

    template <typename F>
    friend lazy_eval<F> value_of(F&& func);

    /// Output operator for a seastar::lazy_eval<Func>
    /// This would allow printing a seastar::lazy_eval<Func> as if it's a regular
    /// value.
    ///
    /// For example:
    ///
    /// `logger.debug("heavy eval result:{}", seastar::value_of([&] { return <heavy evaluation>; }));`
    ///
    /// (If a logging level is lower than "debug" the evaluation will not take place.)
    ///
    /// \param os ostream to print to
    /// \param lf a reference to a lazy_eval<Func> to be printed
    ///
    /// \return os
    friend std::ostream& operator<<(std::ostream& os, const lazy_eval& lf) {
        return os << lf();
    }

    friend std::ostream& operator<<(std::ostream& os, lazy_eval& lf) {
        return os << lf();
    }

    friend std::ostream& operator<<(std::ostream& os, lazy_eval&& lf) {
        return os << lf();
    }
};


/// Create a seastar::lazy_eval object that will use a given functor for
/// evaluating a value when the evaluation is triggered.
///
/// The actual evaluation is triggered by applying a () operator on a
/// returned object.
///
/// \param func a functor to evaluate the value
///
/// \return a lazy_eval object that may be used for evaluating a value
template <typename Func>
inline lazy_eval<Func> value_of(Func&& func) {
    return lazy_eval<Func>(std::forward<Func>(func));
}

/// \brief This struct is a wrapper for lazy dereferencing a pointer.
///
/// In particular this is to be used in situations where the value of a
/// pointer has to be converted to string in a lazy manner. Since
/// pointers can be null adding a check at the point of calling the
/// log function for example, will introduce an unnecessary branch in
/// potentially useless code. Using lazy_deref this check can be
/// deferred to the point where the code is actually evaluated.
template <typename T>
struct lazy_deref_wrapper {
    const T& p;

    constexpr lazy_deref_wrapper(const T& p) : p(p) {
    }

    friend std::ostream& operator<<(std::ostream& os, lazy_deref_wrapper ld) {
        if (ld.p) {
            return os << *ld.p;
        }

        return os << "null";
    }
};

/// Create a seastar::lazy_deref_wrapper object.
///
/// The actual dereferencing will happen when the object is inserted
/// into a stream. The pointer is not copied, only a reference is saved
/// to it. Smart pointers are supported as well.
///
/// \param p a raw pointer or a smart pointer
///
/// \return a lazy_deref_wrapper object
template <typename T>
lazy_deref_wrapper<T>
lazy_deref(const T& p) {
    return lazy_deref_wrapper<T>(p);
}

// Deprecated: operator<< is a hidden friend of lazy_eval and
// lazy_deref_wrapper. These overloads only keep code that names them (as in
// `seastar::operator<<(os, v)`) compiling during the transition; an operator
// expression prefers the friends.
template <typename Func>
[[deprecated("hidden friend: use the operator in an expression instead of naming it")]]
std::ostream& operator<<(std::ostream& os, const lazy_eval<Func>& lf) {
    return os << lf;
}

template <typename Func>
[[deprecated("hidden friend: use the operator in an expression instead of naming it")]]
std::ostream& operator<<(std::ostream& os, lazy_eval<Func>& lf) {
    return os << lf;
}

template <typename Func>
[[deprecated("hidden friend: use the operator in an expression instead of naming it")]]
std::ostream& operator<<(std::ostream& os, lazy_eval<Func>&& lf) {
    return os << std::move(lf);
}

template <typename T>
[[deprecated("hidden friend: use the operator in an expression instead of naming it")]]
std::ostream& operator<<(std::ostream& os, lazy_deref_wrapper<T> ld) {
    return os << ld;
}

}

template <typename Func>
struct fmt::formatter<seastar::lazy_eval<Func>> : fmt::formatter<string_view> {
    template <typename FormatContext>
    auto format(const seastar::lazy_eval<Func>& lf, FormatContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", lf());
    }
};

template <typename T>
struct fmt::formatter<seastar::lazy_deref_wrapper<T>> : fmt::formatter<string_view> {
    template <typename FormatContext>
    auto format(const seastar::lazy_deref_wrapper<T>& ld, FormatContext& ctx) const {
        if (ld.p) {
            return fmt::format_to(ctx.out(), "{}", *ld.p);
        } else {
            return fmt::format_to(ctx.out(), "null");
        }
    }
};

/// @}
