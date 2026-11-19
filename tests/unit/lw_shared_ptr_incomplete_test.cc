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
 * Copyright (C) 2026 ScyllaDB
 */

// Tests of lw_shared_ptr<T> where T is incomplete: this file sees only the
// declarations in lw_shared_ptr_incomplete.hh. The definitions are in
// lw_shared_ptr_incomplete_types.cc, which must be a separate file:
// compilers instantiate templates at the end of a file, where T would
// already be complete.

#define BOOST_TEST_MODULE core

#include <boost/test/unit_test.hpp>
#include <unordered_set>
#include <vector>

#include "lw_shared_ptr_incomplete.hh"

using namespace seastar;
using namespace incomplete;

BOOST_AUTO_TEST_CASE(test_incomplete_without_esft) {
    int before = destroyed;
    {
        auto p = make_plain(1);
        BOOST_REQUIRE(p != nullptr && nullptr != p);
        BOOST_REQUIRE(!(p == nullptr) && !(nullptr == p));
        auto q = p;
        lw_shared_ptr<const plain> c = p;
        std::vector<lw_shared_ptr<plain>> v{p, q};
        v.push_back(std::move(p));
        BOOST_REQUIRE(!p);
        BOOST_REQUIRE(p == nullptr && nullptr == p);
        BOOST_REQUIRE(!(p != nullptr) && !(nullptr != p));
        BOOST_REQUIRE_EQUAL(q.use_count(), 5);
        BOOST_REQUIRE(v[0] == q && c == q);
        v.clear();
        q = nullptr;
        BOOST_REQUIRE_EQUAL(value(c), 1);
        BOOST_REQUIRE_EQUAL(destroyed, before);
    }
    // The last pointer was an lw_shared_ptr<const plain>.
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

BOOST_AUTO_TEST_CASE(test_incomplete_with_esft) {
    int before = destroyed;
    {
        auto p = make_with_esft(2);
        auto q = shared_from_this(p);
        BOOST_REQUIRE(p == q);
        BOOST_REQUIRE_EQUAL(p.use_count(), 2);
        p = std::move(q);
        BOOST_REQUIRE_EQUAL(value(p), 2);
        BOOST_REQUIRE_EQUAL(destroyed, before);
    }
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

BOOST_AUTO_TEST_CASE(test_incomplete_dispose_hook) {
    int before = destroyed;
    int before_hooked = hooked_disposals;
    {
        auto p = make_hooked();
        lw_shared_ptr<const hooked> q = p;
    }
    BOOST_REQUIRE_EQUAL(hooked_disposals, before_hooked + 1);
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

// The unique_ptr that release() returns calls the disposal function too.
BOOST_AUTO_TEST_CASE(test_incomplete_release) {
    int before = destroyed;
    int before_hooked = hooked_disposals;
    {
        auto p = make_hooked();
        auto q = p;
        // Check that release() returns nothing while other pointers remain.
        BOOST_REQUIRE(!p.release());
        auto u = q.release();
        BOOST_REQUIRE(u);
        BOOST_REQUIRE_EQUAL(destroyed, before);
    }
    // Check that destroying the unique_ptr called the disposal function.
    BOOST_REQUIRE_EQUAL(hooked_disposals, before_hooked + 1);
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
    {
        lw_shared_ptr<const hooked> c = make_hooked();
        auto u = c.release();
        BOOST_REQUIRE(u);
    }
    // Check the same for lw_shared_ptr<const hooked>.
    BOOST_REQUIRE_EQUAL(hooked_disposals, before_hooked + 2);
    BOOST_REQUIRE_EQUAL(destroyed, before + 2);
    {
        auto u1 = make_plain(1).release();
        auto u2 = make_with_esft(2).release();
        BOOST_REQUIRE(u1 && u2);
    }
    // Check release() of types without a disposal function, in both layouts.
    BOOST_REQUIRE_EQUAL(destroyed, before + 4);
}

BOOST_AUTO_TEST_CASE(test_incomplete_hash_and_fmt_ptr) {
    auto p = make_plain(1);
    auto q = make_plain(2);
    std::unordered_set<lw_shared_ptr<plain>> s{p, p, q};
    // Check that equal pointers hash alike, and different ones are kept apart.
    BOOST_REQUIRE_EQUAL(s.size(), 2);
    BOOST_REQUIRE(s.contains(p) && s.contains(q));
    BOOST_REQUIRE(!s.contains(make_plain(1)));
    BOOST_REQUIRE(!s.contains(nullptr));
    // Check that the hash is of the object's address, which this file can't
    // compute itself (see test_lw_shared_ptr_hash_is_hash_of_get).
    BOOST_REQUIRE_EQUAL(std::hash<lw_shared_ptr<plain>>()(p), std::hash<plain*>()(address(p)));
    // Check fmt::ptr(), which also needs the object's address.
    BOOST_REQUIRE(fmt::ptr(p) == address(p));
    BOOST_REQUIRE(fmt::ptr(lw_shared_ptr<plain>()) == nullptr);
}

// The disposal function may revive the object with shared_from_this(), and
// is then called again when the new pointer goes away.
BOOST_AUTO_TEST_CASE(test_incomplete_revived) {
    int before = destroyed;
    int before_revived = revived_disposals;
    make_revived();
    // Check that the first call revived the object.
    BOOST_REQUIRE_EQUAL(revived_disposals, before_revived + 1);
    BOOST_REQUIRE_EQUAL(destroyed, before);
    drop_revived();
    // Check that dropping the new pointer called it again, and it destroyed the object.
    BOOST_REQUIRE_EQUAL(revived_disposals, before_revived + 2);
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

BOOST_AUTO_TEST_CASE(test_incomplete_deferred_dispose) {
    int before = destroyed;
    {
        auto p = make_deferred();
        auto q = p;
    }
    BOOST_REQUIRE_EQUAL(destroyed, before);
    dispose_deferred();
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

// The old way (see lw_shared_ptr_incomplete.hh).
BOOST_AUTO_TEST_CASE(test_incomplete_old_way) {
    int before = destroyed;
    {
        auto p = make_old_way();
        auto q = p;
        lw_shared_ptr<const old_way> c = q;
        BOOST_REQUIRE_EQUAL(p.use_count(), 3);
    }
    BOOST_REQUIRE_EQUAL(old_way_disposals, 1);
    BOOST_REQUIRE_EQUAL(destroyed, before + 1);
}

namespace complete {

// The hook also works for a complete type, without an explicit instantiation.
struct hooked {
    static inline int disposals = 0;
};

void lw_shared_ptr_dispose(hooked* p) noexcept {
    hooked::disposals++;
    lw_shared_ptr<hooked>::dispose(p);
}

}

BOOST_AUTO_TEST_CASE(test_complete_dispose_hook) {
    {
        auto p = make_lw_shared<complete::hooked>();
        auto q = p;
    }
    BOOST_REQUIRE_EQUAL(complete::hooked::disposals, 1);
    {
        auto p = make_lw_shared<complete::hooked>();
        auto u = p.release();
    }
    // Check that the unique_ptr that release() returns calls it too.
    BOOST_REQUIRE_EQUAL(complete::hooked::disposals, 2);
}

namespace hierarchy {

// A disposal function for a base class isn't used for a derived class.
struct base {
    static inline int disposals = 0;
};

void lw_shared_ptr_dispose(base* p) noexcept {
    base::disposals++;
    lw_shared_ptr<base>::dispose(p);
}

struct derived : base {
    static inline int destroyed = 0;
    ~derived() { destroyed++; }
};

// Another class, with a disposal function in the same namespace, mustn't
// change which function is used for the others.
struct other {
    static inline int disposals = 0;
};

void lw_shared_ptr_dispose(other* p) noexcept {
    other::disposals++;
    lw_shared_ptr<other>::dispose(p);
}

}

BOOST_AUTO_TEST_CASE(test_dispose_hook_not_inherited) {
    {
        auto p = make_lw_shared<hierarchy::derived>();
    }
    BOOST_REQUIRE_EQUAL(hierarchy::base::disposals, 0);
    BOOST_REQUIRE_EQUAL(hierarchy::derived::destroyed, 1);
    {
        auto p = make_lw_shared<hierarchy::base>();
    }
    BOOST_REQUIRE_EQUAL(hierarchy::base::disposals, 1);
    {
        auto p = make_lw_shared<hierarchy::other>();
    }
    BOOST_REQUIRE_EQUAL(hierarchy::other::disposals, 1);
    BOOST_REQUIRE_EQUAL(hierarchy::base::disposals, 1);
}
