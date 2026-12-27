// Shoal's admin API (version 13, and since version 16, the heap profile).
// The routes and the JSON objects come from api/admin.json, from which
// seastar-json2code.py generates admin.json.hh.
#include "admin.hh"
#include "admin.json.hh"
#include <seastar/core/coroutine.hh>
#include <seastar/core/map_reduce.hh>
#include <seastar/core/memory.hh>
#include <seastar/http/exception.hh>
#include <seastar/json/json_elements.hh>
#include <algorithm>
#include <charconv>
#include <functional>
#include <memory>
#include <vector>

namespace aj = httpd::admin_json;

namespace {

// snippet: get-info
// GET /v1/info: the keys and the memory of all the shards together.
future<json::json_return_type> get_info(sharded<store>& db) {
    struct totals {
        long keys = 0, used_memory = 0, maxmemory = 0, evicted_keys = 0;
    };
    auto t = co_await db.map_reduce0([] (store& s) {
        return totals{long(s.data.size()), long(s.used_memory),
                      long(s.maxmemory), long(s.evicted_keys)};
    }, totals{}, [] (totals a, totals b) {
        return totals{a.keys + b.keys, a.used_memory + b.used_memory,
                      a.maxmemory + b.maxmemory,
                      a.evicted_keys + b.evicted_keys};
    });
    aj::info info;
    info.shards = this_smp_shard_count();
    info.keys = t.keys;
    info.used_memory = t.used_memory;
    info.maxmemory = t.maxmemory;
    info.evicted_keys = t.evicted_keys;
    co_return info;
}
// end snippet: get-info

// GET /v1/shards: the keys and the memory of each shard. Each shard reports
// plain numbers, and this shard builds the JSON objects.
future<json::json_return_type> get_shards(sharded<store>& db) {
    struct numbers {
        long keys, used_memory;
    };
    auto per_shard = co_await db.map([] (store& s) {
        return numbers{long(s.data.size()), long(s.used_memory)};
    });
    std::vector<aj::shard_info> shards;
    for (shard_id i = 0; i < per_shard.size(); i++) {
        aj::shard_info info;
        info.shard = i;
        info.keys = per_shard[i].keys;
        info.used_memory = per_shard[i].used_memory;
        shards.push_back(std::move(info));
    }
    co_return shards;
}

// snippet: get-keys
// GET /v1/keys?pattern=...: the matching keys, as a JSON array, which is
// written to the connection a key at a time, rather than built whole.
future<json::json_return_type> get_keys(sharded<store>& db,
                                        std::unique_ptr<http::request> req) {
    auto pattern = req->get_query_param("pattern", "*");
    auto keys = co_await matching_keys(db, std::move(pattern));
    co_return json::stream_range_as_array(std::move(keys),
                                          [] (const sstring& key) {
        return key;
    });
}
// end snippet: get-keys

// snippet: delete-key
// DELETE /v1/keys/{key}: deletes the key, or answers 404 Not Found.
future<json::json_return_type> remove_key(sharded<store>& db,
                                          std::unique_ptr<http::request> req) {
    auto key = req->get_path_param("key");
    if (db.local().replica) {
        // As for a replica's clients: its keys change only as its
        // primary's do.
        throw httpd::base_exception("a replica's keys can't be deleted",
                                    http::reply::status_type::forbidden);
    }
    if (!co_await delete_key(db, key)) {
        throw httpd::not_found_exception(fmt::format("no key '{}'", key));
    }
    co_return json::json_void();
}

// POST /v1/rewrite: starts a rewrite of the logs, or answers 409 Conflict
// if one is in progress.
future<json::json_return_type> rewrite(sharded<store>& db) {
    if (!co_await start_rewrite(db)) {
        throw httpd::base_exception("a rewrite is already in progress",
                                    http::reply::status_type::conflict);
    }
    co_return json::json_void();
}
// end snippet: delete-key

// snippet: heap-profile
// GET /v1/heap_profile: the allocations that heap profiling sampled, and
// that are still alive, on every shard, the most memory first. Each shard
// reports plain values, with its backtraces as text.
future<json::json_return_type> get_heap_profile(sharded<store>& db) {
    struct site {
        shard_id shard;
        size_t count, size;
        sstring backtrace;
    };
    auto per_shard = co_await db.map([] (store&) {
        std::vector<site> sites;
        for (auto& s : memory::sampled_memory_profile()) {
            sites.push_back({this_shard_id(), s.count, s.size,
                             fmt::format("{}", s.backtrace)});
        }
        return sites;
    });
    std::vector<site> all;
    for (auto& sites : per_shard) {
        std::ranges::move(sites, std::back_inserter(all));
    }
    std::ranges::sort(all, std::greater{}, &site::size);
    std::vector<aj::allocation_site> result;
    for (auto& s : all) {
        aj::allocation_site a;
        a.shard = s.shard;
        a.count = s.count;
        a.size = s.size;
        a.backtrace = s.backtrace;
        result.push_back(std::move(a));
    }
    co_return result;
}
// end snippet: heap-profile

// POST /v1/heap_profile?interval=...: starts sampling about one
// allocation in so many bytes, on every shard, or stops if it's 0. Without
// heap profiling, which must be compiled into Seastar, Seastar only logs a
// warning, and the profile stays empty.
future<json::json_return_type> sample_allocations(
        sharded<store>& db, std::unique_ptr<http::request> req) {
    size_t interval;
    auto param = req->get_query_param("interval");
    auto [end, error] = std::from_chars(param.data(),
                                        param.data() + param.size(), interval);
    if (error != std::errc() || end != param.data() + param.size()) {
        throw httpd::bad_param_exception("interval must be a number of bytes");
    }
    co_await db.invoke_on_all([interval] (store&) {
        memory::set_heap_profiling_sampling_rate(interval);
    });
    co_return json::json_void();
}

} // anonymous namespace

// snippet: set-routes
void set_admin_routes(httpd::routes& r, sharded<store>& db) {
    // Each lambda only calls a coroutine function, and passes it what it
    // needs, so that no coroutine refers to a lambda's captures.
    aj::get_info.set(r, [&db] (std::unique_ptr<http::request>) {
        return get_info(db);
    });
    aj::get_shards.set(r, [&db] (std::unique_ptr<http::request>) {
        return get_shards(db);
    });
    aj::get_keys.set(r, [&db] (std::unique_ptr<http::request> req) {
        return get_keys(db, std::move(req));
    });
    aj::delete_key.set(r, [&db] (std::unique_ptr<http::request> req) {
        return remove_key(db, std::move(req));
    });
    aj::rewrite.set(r, [&db] (std::unique_ptr<http::request>) {
        return rewrite(db);
    });
    aj::get_heap_profile.set(r, [&db] (std::unique_ptr<http::request>) {
        return get_heap_profile(db);
    });
    aj::sample_allocations.set(r, [&db] (std::unique_ptr<http::request> req) {
        return sample_allocations(db, std::move(req));
    });
}
// end snippet: set-routes
