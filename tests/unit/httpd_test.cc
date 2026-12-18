/*
 * Copyright 2015 Cloudius Systems
 */

#include <algorithm>
#include <ranges>
#include <seastar/http/function_handlers.hh>
#include <seastar/http/httpd.hh>
#include <seastar/http/handlers.hh>
#include <seastar/http/common.hh>
#include <seastar/http/file_handler.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/fstream.hh>
#include <seastar/util/memory-data-sink.hh>
#include <seastar/http/matcher.hh>
#include <seastar/http/matchrules.hh>
#include <seastar/http/reply.hh>
#include <seastar/http/routes.hh>
#include <seastar/http/exception.hh>
#include <seastar/http/transformers.hh>
#include <seastar/json/formatter.hh>
#include <seastar/core/do_with.hh>
#include <seastar/core/future.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/scheduling.hh>
#include <seastar/core/when_all.hh>
#include <seastar/core/units.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include "loopback_socket.hh"
#include "memory-data-sink.hh"
#include "tmpdir.hh"
#include <boost/dll.hpp>
#include <seastar/core/thread.hh>
#include <seastar/core/with_scheduling_group.hh>
#include <seastar/util/noncopyable_function.hh>
#include <seastar/http/json_path.hh>
#include <seastar/http/response_parser.hh>
#include <sstream>
#include <seastar/core/shared_future.hh>
#include <seastar/http/client.hh>
#include <seastar/http/url.hh>
#include <seastar/util/assert.hh>
#include <seastar/util/later.hh>
#include <seastar/util/defer.hh>
#include <seastar/util/short_streams.hh>
#include <seastar/util/string_utils.hh>
#include <seastar/http/internal/content_source.hh>
#include <seastar/core/abort_on_expiry.hh>
#include <seastar/core/with_timeout.hh>
#include <seastar/util/closeable.hh>
#include <seastar/util/defer.hh>
#include <seastar/net/tls.hh>

using namespace seastar;
using namespace httpd;

static std::string certfile(const std::string& file) {
    return (boost::dll::program_location().parent_path() / file).string();
}

class handl : public httpd::handler_base {
public:
    virtual future<std::unique_ptr<http::reply> > handle(const sstring& path,
            std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) {
        rep->set_content_type("html");
        return make_ready_future<std::unique_ptr<http::reply>>(std::move(rep));
    }
};

class loopback_http_factory : public http::connection_factory {
    loopback_socket_impl lsi;
public:
    explicit loopback_http_factory(loopback_connection_factory& f) : lsi(f) {}
    virtual future<connected_socket> make(abort_source* as) override {
        return lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr()));
    }
};

// NOTE: Remove this once `query_parameters` is removed
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
std::unordered_map<sstring, sstring>& deprecated_query_parameters(http::request& r) noexcept {
    return r.query_parameters;
}
#pragma GCC diagnostic pop

SEASTAR_TEST_CASE(test_reply)
{
    http::reply r;
    r.set_content_type("txt");
    BOOST_REQUIRE_EQUAL(r._headers["Content-Type"], sstring("text/plain"));
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_str_matcher)
{

    str_matcher m("/hello");
    parameters param;
    BOOST_REQUIRE_EQUAL(m.match("/abc/hello", 4, param), 10u);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_param_matcher)
{

    param_matcher m("param");
    parameters param;
    BOOST_REQUIRE_EQUAL(m.match("/abc/hello", 4, param), 10u);
    BOOST_REQUIRE_EQUAL(param.path("param"), "/hello");
    BOOST_REQUIRE_EQUAL(param.get_decoded_param("param"), "hello");
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_match_rule)
{

    parameters param;
    handl* h = new handl();
    match_rule mr(h);
    mr.add_str("/hello").add_param("param");
    httpd::handler_base* res = mr.get("/hello/val1", param);
    BOOST_REQUIRE_EQUAL(res, h);
    BOOST_REQUIRE_EQUAL(param.get_decoded_param("param"), "val1");
    res = mr.get("/hell/val1", param);
    httpd::handler_base* nl = nullptr;
    BOOST_REQUIRE_EQUAL(res, nl);

    // Test that URL decoding happens correctly on the path part of
    // the URL. Reproduces issue #725.
    res = mr.get("/hello/hello%21hi", param);
    BOOST_REQUIRE_EQUAL(param.get_decoded_param("param"), "hello!hi");

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_match_rule_order)
{
    parameters param;
    routes route;

    handl* h1 = new handl();
    route.add(operation_type::GET, url("/hello"), h1);

    handl* h2 = new handl();
    route.add(operation_type::GET, url("/hello"), h2);

    auto rh = route.get_handler(GET, "/hello", param);
    BOOST_REQUIRE_EQUAL(rh, h1);

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_put_drop_rule)
{
    routes rts;
    auto h = std::make_unique<handl>();
    parameters params;

    {
        auto reg = handler_registration(rts, *h, "/hello", operation_type::GET);
        auto res = rts.get_handler(operation_type::GET, "/hello", params);
        BOOST_REQUIRE_EQUAL(res, h.get());
    }

    auto res = rts.get_handler(operation_type::GET, "/hello", params);
    httpd::handler_base* nl = nullptr;
    BOOST_REQUIRE_EQUAL(res, nl);
    return make_ready_future<>();
}

// Putting a duplicated exact rule would result
// in a memory leak due to the fact that rules are implemented
// as raw pointers. In order to prevent such leaks,
// an exception is thrown if somebody tries to put
// a duplicated rule without removing the old one first.
// The interface demands that the callee allocates the handle,
// so it should also expect the callee to free it before
// overwriting.
SEASTAR_TEST_CASE(test_duplicated_exact_rule)
{
    parameters param;
    routes route;

    handl* h1 = new handl;
    route.put(operation_type::GET, "/hello", h1);

    handl* h2 = new handl;
    BOOST_REQUIRE_THROW(route.put(operation_type::GET, "/hello", h2), std::runtime_error);

    delete route.drop(operation_type::GET, "/hello");
    route.put(operation_type::GET, "/hello", h2);

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_add_del_cookie)
{
    routes rts;
    handl* h = new handl();
    match_rule mr(h);
    mr.add_str("/hello");
    parameters params;

    {
        auto reg = rule_registration(rts, mr, operation_type::GET);
        auto res = rts.get_handler(operation_type::GET, "/hello", params);
        BOOST_REQUIRE_EQUAL(res, h);
    }

    auto res = rts.get_handler(operation_type::GET, "/hello", params);
    httpd::handler_base* nl = nullptr;
    BOOST_REQUIRE_EQUAL(res, nl);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_formatter)
{
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(true), "true");
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(false), "false");
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(1), "1");
    const char* txt = "efg";
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(txt), "\"efg\"");
    sstring str = "abc";
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(str), "\"abc\"");
    float f = 1;
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(f), "1");
    f = 1.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(f), std::out_of_range);
    f = -1.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(f), std::out_of_range);
    f = 0.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(f), std::invalid_argument);
    double d = -1;
    BOOST_REQUIRE_EQUAL(json::formatter::to_json(d), "-1");
    d = 1.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(d), std::out_of_range);
    d = -1.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(d), std::out_of_range);
    d = 0.0/0.0;
    BOOST_CHECK_THROW(json::formatter::to_json(d), std::invalid_argument);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_decode_url) {
    http::request req;
    req._url = "/a?q=%23%24%23";
    sstring url = req.parse_query_param();
    const auto& query_parameters = deprecated_query_parameters(req);
    BOOST_REQUIRE_EQUAL(url, "/a");
    BOOST_REQUIRE_EQUAL(req.get_query_param("q"), "#$#");
    BOOST_REQUIRE_EQUAL(query_parameters.at("q"), "#$#");
    req._url = "/a?a=%23%24%23&b=%22%26%22";
    req.parse_query_param();
    BOOST_REQUIRE_EQUAL(req.get_query_param("a"), "#$#");
    BOOST_REQUIRE_EQUAL(query_parameters.at("a"), "#$#");
    BOOST_REQUIRE_EQUAL(req.get_query_param("b"), "\"&\"");
    BOOST_REQUIRE_EQUAL(query_parameters.at("b"), "\"&\"");
    req._url = "/a?b=%22%26%22&a=%21&b=%23%24%23&a=%23%24%23";
    req.parse_query_param();
    const auto& b = req.get_query_param_array("b");
    auto expected_b = std::vector<sstring>{"\"&\"", "#$#"};
    BOOST_REQUIRE(b == expected_b);
    const auto& a = req.get_query_param_array("a");
    auto expected_a = std::vector<sstring>{"!", "#$#"};
    BOOST_REQUIRE(a == expected_a);
    req._url = "/a?q=%25%s%1G";
    req.parse_query_param();
    BOOST_REQUIRE_EQUAL(req.get_query_param("q"), "%%s%1G");
    req._url = "/a?q=%2g";
    req.parse_query_param();
    BOOST_REQUIRE_EQUAL(req.get_query_param("q"), "%2g");
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_decode_path) {
    http::request req;
    req.param = httpd::parameters();
    req.param.set("param1", "/a+b");
    req.param.set("param2", "/same%2Ba%2Bb");
    req.param.set("param3", "/another_param");
    req.param.set("param4", "/yet%20another");
    req.param.set("incomplete_escape", "/%2");

    BOOST_REQUIRE_EQUAL(req.get_path_param("param1"), "a+b");
    BOOST_REQUIRE_EQUAL(req.get_path_param("param2"), "same+a+b");
    BOOST_REQUIRE_EQUAL(req.get_path_param("param3"), "another_param");
    BOOST_REQUIRE_EQUAL(req.get_path_param("param4"), "yet another");
    BOOST_REQUIRE_EQUAL(req.get_path_param("incomplete_escape"), "%2");
    BOOST_REQUIRE_EQUAL(req.get_path_param("missing_param"), "");
    return make_ready_future<>();
}

// Exhaustive table of WHATWG percent-decoding edge cases, exercised directly
// against url_decode/path_decode. Both always succeed now: an invalid or
// incomplete escape is emitted literally rather than failing the decode.
SEASTAR_TEST_CASE(test_url_decode_edge_cases) {
    struct { std::string_view in; std::string_view url; std::string_view path; } cases[] = {
        // input            url_decode (+ -> space)   path_decode (+ kept)
        {"",                "",                        ""},
        {"abc",             "abc",                     "abc"},
        {"%41",             "A",                       "A"},
        {"%4a",             "J",                       "J"},        // lower-case hex
        {"%4A",             "J",                       "J"},        // upper-case hex
        {"a+b",             "a b",                     "a+b"},      // '+' only decoded by url_decode
        {"%2g",             "%2g",                     "%2g"},      // bad 2nd nibble -> literal
        {"%g2",             "%g2",                     "%g2"},      // bad 1st nibble -> literal
        {"%gg",             "%gg",                     "%gg"},
        {"%",               "%",                       "%"},        // trailing '%'
        {"%2",              "%2",                      "%2"},       // trailing single hex digit
        {"%%41",            "%A",                      "%A"},       // literal '%' then a real escape
        {"%25%s%1G",        "%%s%1G",                  "%%s%1G"},   // WHATWG spec example
    };
    for (auto& c : cases) {
        sstring out;
        BOOST_REQUIRE(seastar::http::internal::url_decode(c.in, out));
        BOOST_REQUIRE_EQUAL(out, sstring(c.url));
        BOOST_REQUIRE(seastar::http::internal::path_decode(c.in, out));
        BOOST_REQUIRE_EQUAL(out, sstring(c.path));
    }
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_file_handler_redirect_preserves_query) {
    file_handler handler("");

    struct redirect_case {
        std::string_view target;
        std::string_view location;
    };
    const redirect_case cases[] = {
        {"/docs?lang=zh",  "http://xx.yy/docs/?lang=zh"},
        {"/docs?next=/",   "http://xx.yy/docs/?next=/"},
        {"/docs?lang=zh/", "http://xx.yy/docs/?lang=zh/"},
        {"/doc", "http://xx.yy/doc/"},
    };

    for (const auto& c : cases) {
        http::request req;
        req._headers["Host"] = "xx.yy";
        req._url = sstring(c.target);
        http::reply rep;

        BOOST_REQUIRE(handler.redirect_if_needed(req, rep));
        BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::moved_permanently);
        BOOST_REQUIRE_EQUAL(rep._headers["Location"], sstring(c.location));
    }

    // A slash at the end of the path prevents a redirect regardless of the
    // contents of the query component.
    http::request req;
    req._headers["Host"] = "xx.yy";
    req._url = "/docs/?lang=zh";
    http::reply rep;
    BOOST_REQUIRE(!handler.redirect_if_needed(req, rep));
    BOOST_REQUIRE(!rep._headers.contains("Location"));

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_file_handler_get_extension) {
    struct extension_case {
        std::string_view path;
        std::string_view extension;
    };
    const extension_case cases[] = {
        {"index.html",        "html"},
        {"./index.html",      "html"},
        {"dir/index.HTML",    "html"},
        {"dir.name/index",    ""},
        {"index",             ""},
        {".html",             "html"},
        {"./.html",           "html"},
        {"archive.tar.gz",    "gz"},
    };

    for (const auto& c : cases) {
        BOOST_CHECK_EQUAL(file_handler::get_extension(sstring(c.path)), c.extension);
    }
    return make_ready_future<>();
}

// A directory_handler must never serve a file outside its doc_root. Both raw
// ("../") and percent-encoded ("%2e%2e%2f") traversal are rejected before the
// filesystem is touched, so a "secret" sibling of doc_root stays unreachable
// even though it exists on disk. See issue #3475.
SEASTAR_THREAD_TEST_CASE(test_directory_handler_path_traversal) {
    tmpdir tmp;
    auto doc_root = tmp.path() / "public";
    touch_directory(doc_root.native()).get();

    auto write_file = [] (const std::filesystem::path& p, sstring content) {
        auto f = open_file_dma(p.native(), open_flags::create | open_flags::wo).get();
        auto os = make_file_output_stream(f).get();
        os.write(std::move(content)).get();
        os.flush().get();
        os.close().get();
    };
    write_file(doc_root / "index.html", "public");
    // A file sitting next to doc_root that traversal would try to reach.
    write_file(tmp.path() / "secret", "secret");

    // doc_root ends with '/': get_decoded_param() strips the path matcher's
    // leading '/' from the param, so the handler concatenates doc_root + name.
    directory_handler handler(doc_root.native() + "/");

    auto handle = [&handler] (sstring param) {
        auto req = std::make_unique<http::request>();
        req->param.set("path", std::move(param));
        auto rep = std::make_unique<http::reply>();
        return handler.handle("", std::move(req), std::move(rep)).get();
    };

    // A legitimate request inside doc_root is served.
    BOOST_REQUIRE_EQUAL((int)handle("/index.html")->_status,
                        (int)http::reply::status_type::ok);

    // Raw and percent-encoded traversal must not escape doc_root.
    for (sstring param : {"/../secret", "/%2e%2e%2fsecret", "/subdir/../../secret"}) {
        BOOST_REQUIRE_EQUAL((int)handle(param)->_status,
                            (int)http::reply::status_type::not_found);
    }
}

SEASTAR_TEST_CASE(test_routes) {
    handl* h1 = new handl();
    handl* h2 = new handl();
    routes route;
    route.add(operation_type::GET, url("/api").remainder("path"), h1);
    route.add(operation_type::GET, url("/"), h2);
    std::unique_ptr<http::request> req = std::make_unique<http::request>();
    std::unique_ptr<http::reply> rep = std::make_unique<http::reply>();

    auto f1 =
            route.handle("/api", std::move(req), std::move(rep)).then(
                    [] (std::unique_ptr<http::reply> rep) {
                        BOOST_REQUIRE_EQUAL((int )rep->_status, (int )http::reply::status_type::ok);
                    });
    req.reset(new http::request);
    rep.reset(new http::reply);

    auto f2 =
            route.handle("/", std::move(req), std::move(rep)).then(
                    [] (std::unique_ptr<http::reply> rep) {
                        BOOST_REQUIRE_EQUAL((int )rep->_status, (int )http::reply::status_type::ok);
                    });
    req.reset(new http::request);
    rep.reset(new http::reply);
    auto f3 =
            route.handle("/api/abc", std::move(req), std::move(rep)).then(
                    [] (std::unique_ptr<http::reply> rep) {
                    });
    req.reset(new http::request);
    rep.reset(new http::reply);
    auto f4 =
            route.handle("/ap", std::move(req), std::move(rep)).then(
                    [] (std::unique_ptr<http::reply> rep) {
                        BOOST_REQUIRE_EQUAL((int )rep->_status,
                                            (int )http::reply::status_type::not_found);
                    });
    return when_all(std::move(f1), std::move(f2), std::move(f3), std::move(f4))
            .then([] (std::tuple<future<>, future<>, future<>, future<>> fs) {
        std::get<0>(fs).get();
        std::get<1>(fs).get();
        std::get<2>(fs).get();
        std::get<3>(fs).get();
    });
}

SEASTAR_THREAD_TEST_CASE(test_text_route) {
    routes route;
    route.add(operation_type::GET, url("/hello"), new function_handler([](const_req req) {
        return "hello, you";
    }, "txt"));

    auto reply = route.handle("/hello", std::make_unique<http::request>(),
            std::make_unique<http::reply>()).get();

    BOOST_CHECK_EQUAL((int )reply->_status, (int )http::reply::status_type::ok);
    BOOST_CHECK_EQUAL(reply->_headers["Content-Type"], "text/plain");
    BOOST_CHECK_EQUAL(reply->_content, "hello, you");
}

SEASTAR_TEST_CASE(test_json_path) {
    shared_ptr<bool> res1 = make_shared<bool>(false);
    shared_ptr<bool> res2 = make_shared<bool>(false);
    shared_ptr<bool> res3 = make_shared<bool>(false);
    shared_ptr<bool> res4 = make_shared<bool>(false);
    shared_ptr<routes> route = make_shared<routes>();
    path_description path1("/my/path",GET,"path1",
        {{"param1", path_description::url_component_type::PARAM}
        ,{"/text", path_description::url_component_type::FIXED_STRING}},{});
    path_description path2("/my/path",GET,"path2",
            {{"param1", path_description::url_component_type::PARAM}
            ,{"param2", path_description::url_component_type::PARAM}},{});
    path_description path3("/my/path",GET,"path3",
            {{"param1", path_description::url_component_type::PARAM}
            ,{"param2", path_description::url_component_type::PARAM_UNTIL_END_OF_PATH}},{});
    path_description path4("/double/encoded",GET,"path4",
            {{"param1", path_description::url_component_type::PARAM_UNTIL_END_OF_PATH}},{});

    path1.set(*route, [res1] (const_req req) {
        (*res1) = true;
        BOOST_REQUIRE_EQUAL(req.get_path_param("param1"), "value1");
        return "";
    });

    path2.set(*route, [res2] (const_req req) {
        (*res2) = true;
        BOOST_REQUIRE_EQUAL(req.get_path_param("param1"), "value4+value4 value4");

        BOOST_REQUIRE_EQUAL(req.get_path_param("param2"), "text4+text4");
        return "";
    });

    path3.set(*route, [res3] (const_req req) {
        (*res3) = true;
        BOOST_REQUIRE_EQUAL(req.get_path_param("param1"), "value3");

        BOOST_REQUIRE_EQUAL(req.get_path_param("param2"), "text2/text3");
        return "";
    });

    path4.set(*route, [res4] (const_req req) {
        (*res4) = true;
        BOOST_REQUIRE_EQUAL(req.get_path_param("param1"), "example%20");
        return "";
    });

    auto check_handler = [route](auto raw_url, auto res) {
        http::request req;
        req._url = raw_url;
        sstring url = req.parse_query_param();
        return route->handle(url, std::make_unique<http::request>(), std::make_unique<http::reply>()).then([res, route] (auto f) {
            BOOST_REQUIRE_EQUAL(*res, true);
        });
    };

    auto f1 = check_handler("/my/path/value1/text", res1);
    auto f2 = check_handler("/my/path/value4+value4%20value4/text4%2Btext4", res2);
    auto f3 = check_handler("/my/path/value3/text2/text3", res3);
    auto f4 = check_handler("/double/encoded/example%2520", res4);

    return when_all(std::move(f1), std::move(f2), std::move(f3), std::move(f4))
                .then([] (auto fs) {
            std::get<0>(fs).get();
            std::get<1>(fs).get();
            std::get<2>(fs).get();
            std::get<3>(fs).get();
    });
}

SEASTAR_TEST_CASE(test_match_rule_order_with_param) {
    parameters param;
    routes route;

    handl* h1 = new handl();
    handl* h2 = new handl();
    handl* h3 = new handl();
    handl* h4 = new handl();

    route.add(operation_type::GET, url("/draw"), h1);
    route.add(operation_type::GET, url("/draw").remainder("path"), h2);
    route.add(operation_type::GET, url("/ward").remainder("path"), h3);
    route.add(operation_type::GET, url("/ward"), h4);

    BOOST_REQUIRE_EQUAL(route.get_handler(GET, "/draw", param), h1);
    BOOST_REQUIRE_EQUAL(route.get_handler(GET, "/ward", param), h3); // ATTN: it's NOT h4

    return make_ready_future<>();
}

static future<> test_transformer_stream(std::stringstream& ss, content_replace& cr, std::vector<sstring> buffer_parts) {
    auto req = std::make_unique<seastar::http::request>();
    ss.str("");
    req->_headers["Host"] = "localhost";
    output_stream_options opts;
    opts.trim_to_size = true;
    output_stream<char> os(cr.transform(std::move(req), "json", output_stream<char>(testing::memory_data_sink(ss), 32000, opts)));
    for (auto& part : buffer_parts) {
        co_await os.write(part);
    }
    co_await os.close();
}

SEASTAR_TEST_CASE(test_transformer) {
    std::stringstream ss;
    content_replace cr("json");

    output_stream_options opts;
    opts.trim_to_size = true;
    output_stream<char> os(cr.transform(std::make_unique<seastar::http::request>(), "html", output_stream<char>(testing::memory_data_sink(ss), 32000, opts)));
    co_await os.write(sstring("hello-{{Protocol}}-xyz-{{Host}}"));
    co_await os.close();

    BOOST_REQUIRE_EQUAL(ss.str(), "hello-{{Protocol}}-xyz-{{Host}}");
    co_await test_transformer_stream(ss, cr, {"hell", "o-{", "{Pro", "tocol}}-xyz-{{Ho", "st}}{{Pr"});
    BOOST_REQUIRE_EQUAL(ss.str(), "hello-http-xyz-localhost{{Pr");
    co_await test_transformer_stream(ss, cr, {"hell", "o-{{", "Pro", "tocol}}{{Protocol}}-{{Protoxyz-{{Ho", "st}}{{Pr"});
    BOOST_REQUIRE_EQUAL(ss.str(), "hello-httphttp-{{Protoxyz-localhost{{Pr");
    co_await test_transformer_stream(ss, cr, {"hell", "o-{{Pro", "t{{Protocol}}ocol}}", "{{Host}}"});
    BOOST_REQUIRE_EQUAL(ss.str(), "hello-{{Prothttpocol}}localhost");
}


class test_client_server {
public:
    static future<> write_request(output_stream<char>& output) {
        return output.write(sstring("GET /test HTTP/1.1\r\nHost: myhost.org\r\n\r\n")).then([&output]{
                return output.flush();
        });
    }

    static input_stream<char> make_response_body_stream(input_stream<char>& input, http::reply& resp) {
        if (seastar::internal::case_insensitive_cmp()(resp.get_header("Transfer-Encoding"), "chunked")) {
            return input_stream<char>(data_source(std::make_unique<httpd::internal::chunked_source_impl>(
                input, resp.chunk_extensions, resp.trailing_headers)));
        }
        return input_stream<char>(data_source(std::make_unique<httpd::internal::content_length_source_impl>(
            input, resp.content_length)));
    }

    static size_t response_body_size(input_stream<char>& input) {
        http_response_parser parser;
        parser.init();
        input.consume(parser).get();
        auto resp = parser.get_parsed_response();
        resp->content_length = strtol(resp->get_header("Content-Length").c_str(), nullptr, 10);
        auto body_stream = make_response_body_stream(input, *resp);
        size_t body_size = 0;
        body_stream.consume([&body_size] (temporary_buffer<char> buf) {
            body_size += buf.size();
            return make_ready_future<consumption_result<char>>(continue_consuming{});
        }).get();
        body_stream.close().get();
        return body_size;
    }

    static future<> run_test(json::json_return_type::body_writer_type&& write_func, std::function<bool(size_t, size_t)> reader) {
        return do_with(loopback_connection_factory(1), foreign_ptr<shared_ptr<http_server>>(make_shared<http_server>("test")),
                [reader, &write_func] (loopback_connection_factory& lcf, auto& server) {
            return do_with(loopback_socket_impl(lcf), [&server, &lcf, reader, &write_func](loopback_socket_impl& lsi) {
                auto client = seastar::async([&lsi, reader] {
                    connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
                    input_stream<char> input(c_socket.input());
                    output_stream<char> output(c_socket.output());
                    bool more = true;
                    size_t count = 0;
                    while (more) {
                        write_request(output).get();
                        size_t body_size = response_body_size(input);
                        more = reader(count, body_size);
                        count++;
                    }
                    if (input.eof()) {
                        input.close().get();
                    }
                });

                auto server_setup = seastar::async([&server, &lcf, &write_func] {
                    class test_handler : public handler_base {
                        size_t count = 0;
                        http_server& _server;
                        json::json_return_type::body_writer_type _write_func;
                        promise<> _all_message_sent;
                    public:
                        test_handler(http_server& server, json::json_return_type::body_writer_type&& write_func) : _server(server), _write_func(std::move(write_func)) {
                        }
                        future<std::unique_ptr<http::reply>> handle(const sstring& path,
                                std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) override {
                            rep->write_body("json", std::move(_write_func));
                            count++;
                            _all_message_sent.set_value();
                            return make_ready_future<std::unique_ptr<http::reply>>(std::move(rep));
                        }
                        future<> wait_for_message() {
                            return _all_message_sent.get_future();
                        }
                    };
                    auto handler = new test_handler(*server, std::move(write_func));
                    server->_routes.put(GET, "/test", handler);
                    // Accepting starts here, once the route is in place, so that a request
                    // cannot arrive before there is something to answer it.
                    server->listen(lcf.get_server_socket()).get();
                    handler->wait_for_message().get();
                });
                return when_all(std::move(client), std::move(server_setup));
            }).discard_result().then_wrapped([&server] (auto f) {
                f.ignore_ready_future();
                return server->stop();
            });
        });
    }
    static future<> run(std::vector<std::tuple<bool, size_t>> tests) {
        return do_with(loopback_connection_factory(1), foreign_ptr<shared_ptr<http_server>>(make_shared<http_server>("test")),
                [tests] (loopback_connection_factory& lcf, auto& server) {
            return do_with(loopback_socket_impl(lcf), [&server, &lcf, tests](loopback_socket_impl& lsi) {
                auto client = seastar::async([&lsi, tests] {
                    connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
                    input_stream<char> input(c_socket.input());
                    output_stream<char> output(c_socket.output());
                    bool more = true;
                    size_t count = 0;
                    while (more) {
                        write_request(output).get();
                        if (std::get<bool>(tests[count])) {
                            BOOST_REQUIRE_EQUAL(response_body_size(input), std::get<size_t>(tests[count]));
                        } else {
                            // The handler throws part way through the body, so the last
                            // chunk never arrives and the response stream says so instead
                            // of passing the cut-off body off as a complete one.
                            BOOST_REQUIRE_EXCEPTION(response_body_size(input), std::system_error, [] (const std::system_error& e) {
                                return e.code() == std::errc::protocol_error;
                            });
                            BOOST_REQUIRE_EQUAL(input.eof(), true);
                            more = false;
                        }
                        count++;
                        if (count == tests.size()) {
                            more = false;
                        }
                    }
                    if (input.eof()) {
                        input.close().get();
                    }
                });

                auto server_setup = seastar::async([&server, &lcf, tests] {
                    class test_handler : public handler_base {
                        size_t count = 0;
                        http_server& _server;
                        std::vector<std::tuple<bool, size_t>> _tests;
                        promise<> _all_message_sent;
                    public:
                        test_handler(http_server& server, const std::vector<std::tuple<bool, size_t>>& tests) : _server(server), _tests(tests) {
                        }
                        future<std::unique_ptr<http::reply>> handle(const sstring& path,
                                std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) override {
                            rep->write_body("txt", make_writer(std::get<size_t>(_tests[count]), std::get<bool>(_tests[count])));
                            count++;
                            if (count == _tests.size()) {
                                _all_message_sent.set_value();
                            }
                            return make_ready_future<std::unique_ptr<http::reply>>(std::move(rep));
                        }
                        future<> wait_for_message() {
                            return _all_message_sent.get_future();
                        }
                    };
                    auto handler = new test_handler(*server, tests);
                    server->_routes.put(GET, "/test", handler);
                    // Accepting starts here, once the route is in place, so that a request
                    // cannot arrive before there is something to answer it.
                    server->listen(lcf.get_server_socket()).get();
                    handler->wait_for_message().get();
                });
                return when_all(std::move(client), std::move(server_setup));
            }).discard_result().then_wrapped([&server] (auto f) {
                f.ignore_ready_future();
                return server->stop();
            });
        });
    }

    static noncopyable_function<future<>(output_stream<char>&& o_stream)> make_writer(size_t len, bool success) {
        return [len, success] (output_stream<char>&& o_stream) mutable {
            return do_with(output_stream<char>(std::move(o_stream)), uint32_t(len/10), [success](output_stream<char>& str, uint32_t& remain) {
                if (remain == 0) {
                    if (success) {
                        return str.close();
                    } else {
                        throw std::runtime_error("Throwing exception before writing");
                    }
                }
                return repeat([&str, &remain] () mutable {
                    return str.write("1234567890").then([&remain]() mutable {
                        remain--;
                        return (remain == 0)? make_ready_future<stop_iteration>(stop_iteration::yes) : make_ready_future<stop_iteration>(stop_iteration::no);
                    });
                }).then([&str, success] {
                    if (!success) {
                        return str.flush();
                    }
                    return make_ready_future<>();
                }).then([&str, success] {
                    if (success) {
                        return str.close();
                    } else {
                        throw std::runtime_error("Throwing exception after writing");
                    }
                });
            });
        };
    }
};

SEASTAR_TEST_CASE(test_message_with_error_non_empty_body) {
    std::vector<std::tuple<bool, size_t>> tests = {
        std::make_tuple(true, 100),
        std::make_tuple(false, 10000)};
    return test_client_server::run(tests);
}

SEASTAR_TEST_CASE(test_simple_chunked) {
    std::vector<std::tuple<bool, size_t>> tests = {
        std::make_tuple(true, 100000),
        std::make_tuple(true, 100)};
    return test_client_server::run(tests);
}

#if SEASTAR_API_LEVEL >= 9
// Verify that http_chunked_data_sink_impl emits one chunk per put() call
// even when the put receives multiple buffers, and that the chunk size
// header and trailing CRLF frame the output correctly. Each chunked.write()
// hands in a span of two buffers of differing sizes, and flush() forces it
// down to the chunked sink as a single put() call. With a fallback
// (per-buffer) implementation this would produce four chunks instead of
// two, and the equality check below would fail.
SEASTAR_TEST_CASE(test_chunked_sink_two_chunks_two_bufs) {
    return seastar::async([] {
        std::stringstream ss;
        output_stream<char> raw_out(testing::memory_data_sink(ss), 4096);
        auto chunked = http::internal::make_http_chunked_output_stream(raw_out);

        const std::string A = "AAAAAAA";
        const std::string B = "BBBBBBBBBBBBBBBBBBBBBBBB";
        const std::string C = "C";
        const std::string D = "DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD";

        std::array<temporary_buffer<char>, 2> chunk1{
                temporary_buffer<char>::copy_of(A),
                temporary_buffer<char>::copy_of(B)};
        chunked.write(std::span<temporary_buffer<char>>(chunk1)).get();
        chunked.flush().get();

        std::array<temporary_buffer<char>, 2> chunk2{
                temporary_buffer<char>::copy_of(C),
                temporary_buffer<char>::copy_of(D)};
        chunked.write(std::span<temporary_buffer<char>>(chunk2)).get();
        chunked.flush().get();

        chunked.close().get();
        raw_out.close().get();

        const std::string expected =
                  std::string(format("{:x}", A.size() + B.size())) + "\r\n" + A + B + "\r\n"
                + std::string(format("{:x}", C.size() + D.size())) + "\r\n" + C + D + "\r\n";
        BOOST_REQUIRE_EQUAL(ss.str(), expected);
    });
}
#endif

SEASTAR_TEST_CASE(test_http_client_server_full) {
    std::vector<std::tuple<bool, size_t>> tests = {
        std::make_tuple(true, 100),
        std::make_tuple(true, 10000),
        std::make_tuple(true, 100),
        std::make_tuple(true, 0),
        std::make_tuple(true, 5000),
        std::make_tuple(true, 10000),
        std::make_tuple(true, 9000),
        std::make_tuple(true, 10000)};
    return test_client_server::run(tests);
}

/*
 * return string in the given size
 * The string size takes the quotes into consideration.
 */
std::string get_value(int size) {
    std::stringstream res;
    for (auto i = 0; i < size - 2; i++) {
        res << "a";
    }
    return res.str();
}

/*
 * A helper object that map to a big json string
 * in the format of:
 * {"valu":"aaa....aa","valu":"aaa....aa","valu":"aaa....aa"...}
 *
 * The object can have an arbitrary size in multiplication of 10000 bytes
 *  */
struct extra_big_object : public json::json_base {
    json::json_element<sstring>* value;
    extra_big_object(size_t size) {
        value = new json::json_element<sstring>;
        // size = brackets + ("name" + ":" + get_value()) * n + "," * (n-1)
        // size = 2 + (valu + 4 + get_value) * n - 1
        value->_name = "valu";
        *value = get_value(9992);
        for (size_t i = 0; i < size/10000; i++) {
            _elements.emplace_back(value);
        }
    }

    virtual ~extra_big_object() {
        delete value;
    }

    extra_big_object(const extra_big_object& o) {
        value = new json::json_element<sstring>;
        value->_name = o.value->_name;
        *value = (*o.value)();
        for (size_t i = 0; i < o._elements.size(); i++) {
            _elements.emplace_back(value);
        }
    }
};

SEASTAR_TEST_CASE(json_stream) {
    std::vector<extra_big_object> vec;
    size_t num_objects = 1000;
    // each object is 1000001 bytes plus a comma for all but the last and plus
    // two for the [] backets
    size_t total_size = num_objects * 1000002 + 1;
    for (size_t i = 0; i < num_objects; i++) {
        vec.emplace_back(1000000);
    }
    return test_client_server::run_test(json::stream_object(vec), [total_size](size_t s, size_t body_size) {
        BOOST_REQUIRE_EQUAL(body_size, total_size);
        return false;
    });
}

// See issue https://github.com/scylladb/seastar/issues/1701
SEASTAR_TEST_CASE(dont_abort) {
    return test_client_server::run_test(
            [](seastar::output_stream<char>&& stream_) -> future<> {
        auto stream = std::move(stream_);
        co_await stream.write(seastar::temporary_buffer<char>{3});
        co_await stream.close();
    }
    , [](size_t s, size_t body_size) {
        BOOST_REQUIRE_EQUAL(body_size, 3);
        return false;
    });

}


class json_test_handler : public handler_base {
    http::body_writer_type _write_func;
public:
    json_test_handler(http::body_writer_type&& write_func) : _write_func(std::move(write_func)) {
    }
    future<std::unique_ptr<http::reply>> handle(const sstring& path,
            std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) override {
        rep->write_body("json", http::body_writer_type(std::ref(_write_func)));
        return make_ready_future<std::unique_ptr<http::reply>>(std::move(rep));
    }
};

SEASTAR_TEST_CASE(content_length_limit) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        server.set_content_length_limit(11);
        server.listen(lcf.get_server_socket()).get();

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto check_status = [&cln] (sstring body, http::reply::status_type expected) {
                auto req = http::request::make("GET", "test", "/test");
                if (!body.empty()) {
                    req.write_body("txt", std::move(body));
                }
                std::optional<http::reply::status_type> status;
                cln.make_request(std::move(req), [&status] (const http::reply& rep, input_stream<char>&& in) {
                    status = rep._status;
                    return seastar::async([in = std::move(in)] () mutable {
                        util::skip_entire_stream(in).get();
                        in.close().get();
                    });
                }).get();
                BOOST_REQUIRE(status.has_value());
                BOOST_REQUIRE_EQUAL(status.value(), expected);
            };

            check_status("",                    http::reply::status_type::ok);
            check_status("xxxxxxxxxxx",         http::reply::status_type::ok);                // 11 bytes, at limit
            check_status("xxxxxxxxxxxxxxxxx",   http::reply::status_type::payload_too_large); // 17 bytes, over limit

            cln.close().get();
        });

        auto handler = new json_test_handler(json::stream_object("hello"));
        server._routes.put(GET, "/test", handler);

        client.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(request_size_limit) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        server.set_request_size_limit(1024);
        httpd::http_server_tester::listeners(server).emplace_back(lcf.get_server_socket());

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto check_status = [&cln] (sstring path, sstring header_value, http::reply::status_type expected) {
                auto req = http::request::make("GET", "test", std::move(path));
                if (!header_value.empty()) {
                    req._headers["X-Big"] = std::move(header_value);
                }
                std::optional<http::reply::status_type> status;
                cln.make_request(std::move(req), [&status] (const http::reply& rep, input_stream<char>&& in) {
                    status = rep._status;
                    return seastar::async([in = std::move(in)] () mutable {
                        util::skip_entire_stream(in).get();
                        in.close().get();
                    });
                }).get();
                BOOST_REQUIRE(status.has_value());
                BOOST_REQUIRE_EQUAL(status.value(), expected);
            };

            check_status("/test", "", http::reply::status_type::ok);
            // Oversized headers are rejected with 431, an oversized URI with 414.
            check_status("/test", sstring(4096, 'x'), http::reply::status_type::request_header_fields_too_large);
            check_status("/" + sstring(4096, 'x'), "", http::reply::status_type::uri_too_long);

            cln.close().get();
        });

        auto handler = new json_test_handler(json::stream_object("hello"));
        server._routes.put(GET, "/test", handler);
        server.do_accepts(0).get();

        client.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_client_unexpected_reply_status) {
    return seastar::async([] {
        class handl : public httpd::handler_base {
        public:
            virtual future<std::unique_ptr<http::reply> > handle(const sstring& path,
                    std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) {
                fmt::print("Returning exception from server\n");
                return make_exception_future<std::unique_ptr<http::reply>>(httpd::server_error_exception("error"));
            }
        };

        loopback_connection_factory lcf(1);
        http_server server("test");
        server.listen(lcf.get_server_socket()).get();

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            {
                auto req = http::request::make("GET", "test", "/test");
                BOOST_REQUIRE_THROW(cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                    BOOST_REQUIRE(false); // should throw before handling response
                    return make_ready_future<>();
                }, http::reply::status_type::ok).get(), httpd::unexpected_status_error);
            }
            {
                auto req = http::request::make("GET", "test", "/test");
                std::optional<http::reply::status_type> status;
                cln.make_request(std::move(req), [&status] (const http::reply& rep, input_stream<char>&& in) {
                    status = rep._status;
                    return make_ready_future<>();
                }).get();
                BOOST_REQUIRE(status.has_value());
                BOOST_REQUIRE_EQUAL(status.value(), http::reply::status_type::internal_server_error);
            }

            cln.close().get();
        });

        server._routes.put(GET, "/test", new handl());
        client.get();
        server.stop().get();
    });
}

static void read_simple_http_request(input_stream<char>& in) {
    sstring req;
    while (true) {
        auto r = in.read().get();
        // The client may close the connection before the end of the request, as after an abort.
        if (r.empty()) {
            break;
        }
        req += sstring(r.get(), r.size());
        if (req.ends_with("\r\n\r\n")) {
            break;
        }
    }
}

SEASTAR_TEST_CASE(test_client_response_eof) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write("HTT").get(); // write incomplete response
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto req = http::request::make("GET", "test", "/test");
            BOOST_REQUIRE_EXCEPTION(cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok).get(), std::system_error, [] (auto& ex) {
                return ex.code().value() == ECONNABORTED;
            });

            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// #3711
SEASTAR_TEST_CASE(test_client_pooled_connection_outlives_scheduling_group) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(sstring("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n")).get();
                out.flush().get();
                while (!in.read().get().empty()) {}
                out.close().get();
            });
        });

        auto sg = create_scheduling_group("http_client_sg", 100).get();
        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        with_scheduling_group(sg, [&cln] {
            auto req = http::request::make("GET", "test", "/test");
            return cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
                return make_ready_future<>();
            });
        }).get();
        destroy_scheduling_group(sg).get();

        cln.close().get();
        server.get();
    });
}

SEASTAR_TEST_CASE(test_client_response_body_ends_early) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(format("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n", 128)).get();
                out.write(sstring(64, 'a')).get(); // half the body, then hang up
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
            auto req = http::request::make("GET", "test", "/test");
            BOOST_REQUIRE_EXCEPTION(cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                return seastar::async([in = std::move(in)] () mutable {
                    auto close = deferred_close(in);
                    util::read_entire_stream_contiguous(in).get();
                });
            }, http::reply::status_type::ok).get(), std::system_error, [] (const std::system_error& e) {
                return e.code() == std::errc::protocol_error;
            });

            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

SEASTAR_TEST_CASE(test_client_chunked_body_ends_early) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(sstring("HTTP/1.1 200 OK\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n")).get();
                // One whole chunk, then a second one that never arrives in full and
                // no terminating chunk at all.
                out.write(sstring("4\r\nabcd\r\n4\r\nab")).get();
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
            auto req = http::request::make("GET", "test", "/test");
            BOOST_REQUIRE_EXCEPTION(cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                return seastar::async([in = std::move(in)] () mutable {
                    auto close = deferred_close(in);
                    util::read_entire_stream_contiguous(in).get();
                });
            }, http::reply::status_type::ok).get(), std::system_error, [] (const std::system_error& e) {
                return e.code() == std::errc::protocol_error;
            });

            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// A reply body without a length or chunked framing runs until the server closes the
// connection: the handler gets all of it, and the connection is not reused.
static void check_close_delimited_reply_body(sstring framing_lines) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    const sstring body = "a body that ends when the connection does";
    future<> server = ss.accept().then([&body, framing_lines] (accept_result ar) {
        return seastar::async([sk = std::move(ar.connection), &body, framing_lines] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write(sstring("HTTP/1.1 200 OK\r\nHost: localhost\r\n") + framing_lines + "\r\n" + body).get();
            out.flush().get();
            out.close().get();
        });
    }).then([&ss] {
        return ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_simple_http_request(in);
                out.write(sstring("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n")).get();
                out.flush().get();
                out.close().get();
            });
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.handle_exception([] (auto) {}).get();
    });
    sstring got;
    cln.make_request(http::request::make("GET", "test", "/test"), [&got] (const http::reply&, input_stream<char>&& in) {
        return do_with(std::move(in), [&got] (auto& in) {
            return util::read_entire_stream_contiguous(in).then([&got] (sstring s) {
                got = std::move(s);
            });
        });
    }).get();
    BOOST_REQUIRE_EQUAL(got, body);
    cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
        return make_ready_future<>();
    }).get();
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);
}

SEASTAR_THREAD_TEST_CASE(test_client_reads_close_delimited_reply_body) {
    check_close_delimited_reply_body("");
    // A transfer coding without chunked last does not frame the body either (RFC 9112 6.3).
    check_close_delimited_reply_body("Transfer-Encoding: gzip\r\n");
    // Transfer-Encoding overrides Content-Length (RFC 9112 6.3).
    check_close_delimited_reply_body("Transfer-Encoding: gzip\r\nContent-Length: 4\r\n");
}

// A final reply instead of 100 Continue leaves the request body unsent, while the server
// may still be reading it, so the connection must not carry the next request.
SEASTAR_TEST_CASE(test_client_drops_connection_after_refused_expect_continue) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto serve = [] (accept_result ar, sstring first_reply) {
            return seastar::async([sk = std::move(ar.connection), first_reply] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_simple_http_request(in);
                out.write(first_reply).get();
                out.flush().get();
                // Whatever arrives next is a request the client should not have sent here.
                while (!in.read().get().empty()) {
                    out.write(sstring("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n")).get();
                    out.flush().get();
                }
                out.close().get();
            });
        };
        future<> server = ss.accept().then([&ss, serve] (accept_result ar) {
            auto first = serve(std::move(ar), "HTTP/1.1 417 Expectation Failed\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n");
            auto second = ss.accept().then([serve] (accept_result ar) {
                return serve(std::move(ar), "HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n");
            }).handle_exception([] (auto) {});
            return when_all_succeed(std::move(first), std::move(second)).discard_result();
        });

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        auto req = http::request::make("PUT", "test", "/test");
        req._headers["Expect"] = "100-continue";
        req.write_body("txt", sstring("a body the server never asked for"));
        cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&&) {
            BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::expectation_failed);
            return make_ready_future<>();
        }).get();
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
            BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
            return make_ready_future<>();
        }).get();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);

        cln.close().get();
        ss.abort_accept();
        server.get();
    });
}

SEASTAR_TEST_CASE(test_client_head_empty_body) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(format("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n", 128)).get();
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto req = http::request::make("HEAD", "test", "/test");
            cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                return seastar::async([&rep, in = std::move(in)] () mutable {
                    BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
                    BOOST_REQUIRE_EQUAL(rep.content_length, 128);
                    auto buf = in.read().get();
                    BOOST_REQUIRE(buf.empty());
                    in.close().get();
                });
            }).get();

            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// A 304 may report the length a 200 would have carried and still carry no body
// of its own, so the length says nothing about what is on the connection.
SEASTAR_TEST_CASE(test_client_bodyless_reply_with_content_length) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(format("HTTP/1.1 304 Not Modified\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n", 1234)).get();
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
            auto req = http::request::make("GET", "test", "/test");
            bool handled = false;
            cln.make_request(std::move(req), [&handled] (const http::reply& rep, input_stream<char>&& in) {
                return seastar::async([&handled, &rep, in = std::move(in)] () mutable {
                    auto close = deferred_close(in);
                    BOOST_REQUIRE_EQUAL(rep.content_length, 1234);
                    BOOST_REQUIRE(in.read().get().empty());
                    handled = true;
                });
            }, http::reply::status_type::not_modified).get();
            cln.close().get();
            BOOST_REQUIRE(handled);
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// The listen options of a test server that real sockets reach: a port of its own, served by this shard.
static listen_options local_listen_options() {
    listen_options lo;
    lo.reuse_address = true;
    lo.set_fixed_cpu(this_shard_id());
    return lo;
}

// Listens on a local port, for a test whose client and server need real sockets.
static server_socket listen_locally() {
    return seastar::listen(socket_address(ipv4_addr("127.0.0.1", 0)), local_listen_options());
}

// Reads from `in` up to the end of a request head, with whatever part of the body came along.
static void read_request_head(input_stream<char>& in) {
    sstring received;
    while (received.find("\r\n\r\n") == sstring::npos) {
        auto buf = in.read().get();
        BOOST_REQUIRE(!buf.empty());
        received += sstring(buf.get(), buf.size());
    }
}

// An abort source that aborts by itself after a while, so that a request the test expects to end, but which
// would wait forever, fails the test rather than hanging it.
class request_deadline {
    abort_source _as;
    timer<> _expiry;
public:
    explicit request_deadline(std::chrono::seconds timeout) : _expiry([this] { _as.request_abort(); }) {
        _expiry.arm(timeout);
    }
    // The timer refers to this object, which therefore stays where it is.
    request_deadline(const request_deadline&) = delete;
    request_deadline& operator=(const request_deadline&) = delete;
    abort_source* source() noexcept { return &_as; }
    void cancel() noexcept { _expiry.cancel(); }
};

// Serves one request with `response`, written as is after the request head, and returns the status and the
// body the client got.
static std::pair<http::reply::status_type, sstring> reply_to_request_head(http::request req, sstring response) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    future<> server = ss.accept().then([response = std::move(response)] (accept_result ar) mutable {
        return seastar::async([response = std::move(response), sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            read_simple_http_request(in);
            output_stream<char> out = sk.output();
            out.write(response).get();
            out.flush().get();
            out.close().get();
            in.close().get();
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
    std::pair<http::reply::status_type, sstring> result;
    cln.make_request(std::move(req), [&result] (const http::reply& rep, input_stream<char>&& in) {
        result.first = rep._status;
        return do_with(std::move(in), [&result] (input_stream<char>& in) {
            return util::read_entire_stream_contiguous(in).then([&result] (sstring body) {
                result.second = std::move(body);
            });
        });
    }).get();
    cln.close().get();
    server.get();
    return result;
}

// RFC 9110 section 15.2: a 1xx response the client did not ask for is skipped, and the final one returned.
SEASTAR_THREAD_TEST_CASE(test_client_skips_an_informational_reply) {
    auto [status, body] = reply_to_request_head(http::request::make("GET", "test", "/test"),
            "HTTP/1.1 102 Processing\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    BOOST_REQUIRE_EQUAL(status, http::reply::status_type::ok);
    BOOST_REQUIRE_EQUAL(body, "ok");
}

// The same while waiting for 100 Continue: a server may send other 1xx responses before its answer.
SEASTAR_THREAD_TEST_CASE(test_client_skips_an_informational_reply_before_continue) {
    auto req = http::request::make("POST", "test", "/test");
    bool body_sent = false;
    req.write_body("txt", [&body_sent] (output_stream<char>& out) {
        body_sent = true;
        return out.write("body");
    });
    req.set_expects_continue();
    auto [status, body] = reply_to_request_head(std::move(req),
            "HTTP/1.1 103 Early Hints\r\nLink: </style.css>\r\n\r\n"
            "HTTP/1.1 417 Expectation Failed\r\nContent-Length: 2\r\n\r\nno");
    BOOST_REQUIRE_EQUAL(status, http::reply::status_type::expectation_failed);
    BOOST_REQUIRE_EQUAL(body, "no");
    BOOST_REQUIRE(!body_sent);
}

// Sends two requests that wait for 100 Continue, each answered with `interim` before the 100 Continue, and
// returns the number of connections the client made.
static unsigned connections_for_requests_after(sstring interim) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    constexpr int requests = 2;
    future<> server = seastar::async([&ss, interim = std::move(interim)] {
        // Answers requests until the client closes the connection, over as many connections as it makes.
        for (int answered = 0; answered < requests;) {
            auto ar = ss.accept().get();
            input_stream<char> in = ar.connection.input();
            output_stream<char> out = ar.connection.output();
            for (;;) {
                sstring head;
                while (!head.ends_with("\r\n\r\n")) {
                    auto buf = in.read().get();
                    if (buf.empty()) {
                        break;
                    }
                    head += sstring(buf.get(), buf.size());
                }
                if (!head.ends_with("\r\n\r\n")) {
                    break;
                }
                out.write(interim + "HTTP/1.1 100 Continue\r\n\r\n").get();
                out.flush().get();
                size_t body = 0;
                while (body < 4) {
                    auto buf = in.read().get();
                    BOOST_REQUIRE(!buf.empty());
                    body += buf.size();
                }
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
                out.flush().get();
                answered++;
            }
            out.close().get();
            in.close().get();
        }
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
    // A request over a connection the server doesn't serve would never be answered.
    request_deadline deadline(std::chrono::seconds(5));
    std::exception_ptr error;
    try {
        for (int i = 0; i < requests; i++) {
            auto req = http::request::make("POST", "test", "/test");
            req.set_expects_continue();
            req.write_body("txt", sstring("body"));
            cln.make_request(std::move(req), [] (const http::reply&, input_stream<char>&& in) {
                return do_with(std::move(in), [] (input_stream<char>& in) {
                    return util::skip_entire_stream(in);
                });
            }, http::reply::status_type::ok, deadline.source()).get();
        }
    } catch (...) {
        error = std::current_exception();
    }
    deadline.cancel();
    auto connections = cln.total_new_connections_nr();
    cln.close().get();
    if (error) {
        ss.abort_accept();
    }
    server.handle_exception([] (std::exception_ptr) {}).get();
    BOOST_REQUIRE_MESSAGE(!error, fmt::format("a request failed: {}", seastar::formattable(error)));
    return connections;
}

// A skipped interim response doesn't stop the connection from being reused, also while waiting for 100 Continue.
SEASTAR_THREAD_TEST_CASE(test_client_reuses_a_connection_after_a_skipped_reply_before_continue) {
    BOOST_REQUIRE_EQUAL(connections_for_requests_after("HTTP/1.1 103 Early Hints\r\nLink: </style.css>\r\n\r\n"), 1);
}

// Unless it closes the connection (RFC 9112 section 9.6).
SEASTAR_THREAD_TEST_CASE(test_client_doesnt_reuse_a_connection_closed_by_a_skipped_reply) {
    BOOST_REQUIRE_EQUAL(connections_for_requests_after("HTTP/1.1 103 Early Hints\r\nConnection: close\r\n\r\n"), 2);
}

// A request that asks to switch to the protocol the tests' servers answer 101 with.
static http::request make_upgrade_request() {
    auto req = http::request::make("GET", "test", "/test");
    req._headers["Connection"] = "Upgrade";
    req._headers["Upgrade"] = "test";
    return req;
}

// A 101 Switching Protocols is returned, also after an interim response, and the connection, which no longer
// speaks HTTP/1.1, is not reused for the next request.
SEASTAR_THREAD_TEST_CASE(test_client_does_not_reuse_a_switched_connection) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    future<> server = ss.accept().then([] (accept_result ar) {
        return seastar::async([sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: test\r\n\r\n").get();
            out.flush().get();
            // Speaks another protocol until the client closes the connection.
            while (!in.read().get().empty()) {
            }
            out.close().get();
            in.close().get();
        });
    }).then([&ss] {
        return ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_simple_http_request(in);
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
                out.flush().get();
                out.close().get();
                in.close().get();
            });
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
    // Over the switched connection, the server would never answer, nor would it a client that took the 101 for an
    // interim response and waited for another.
    request_deadline deadline(std::chrono::seconds(5));
    std::optional<http::reply::status_type> first;
    std::exception_ptr first_error;
    try {
        cln.make_request(make_upgrade_request(), [&first] (const http::reply& rep, input_stream<char>&&) {
            first = rep._status;
            return make_ready_future<>();
        }, std::nullopt, deadline.source()).get();
    } catch (...) {
        first_error = std::current_exception();
    }
    std::exception_ptr second_error;
    try {
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&& in) {
            return do_with(std::move(in), [] (input_stream<char>& in) {
                return util::skip_entire_stream(in);
            });
        }, http::reply::status_type::ok, deadline.source()).get();
    } catch (...) {
        second_error = std::current_exception();
        // Ends a server still waiting for the second connection.
        ss.abort_accept();
    }
    deadline.cancel();
    auto connections = cln.total_new_connections_nr();
    cln.close().get();
    if (second_error) {
        server.handle_exception([] (std::exception_ptr) {}).get();
    } else {
        server.get();
    }
    BOOST_REQUIRE_MESSAGE(!first_error, fmt::format("the first request failed: {}", seastar::formattable(first_error)));
    BOOST_REQUIRE(first == http::reply::status_type::switching_protocols);
    BOOST_REQUIRE_MESSAGE(!second_error, fmt::format("the second request failed: {}", seastar::formattable(second_error)));
    BOOST_REQUIRE_EQUAL(connections, 2);
}

// Sends `req` over a connection used directly to a server that answers 101, then another request, and
// checks that the connection refuses it.
static void require_refused_after_switching_protocols(http::request req, sstring first_error = {}) {
    auto ss = listen_locally();
    connected_socket sk;
    future<> served = ss.accept().then([&sk] (accept_result ar) {
        sk = std::move(ar.connection);
        return seastar::async([&sk] {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            // Answers after the head, also when some of the body came with it.
            read_request_head(in);
            out.write("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: test\r\n\r\n").get();
            out.flush().get();
            // Speaks another protocol until the client closes the connection.
            while (!in.read().get().empty()) {
            }
            out.close().get();
            in.close().get();
        });
    });

    // The client only counts the connection.
    auto cln = http::client(ss.local_address());
    auto con = seastar::make_shared<http::connection>(connect(ss.local_address()).get(), http::internal::client_ref(&cln));
    // Over this connection, the server would never answer another request, nor would it the first one if the
    // client took the 101 for an interim response and waited for another. So the server stops reading after a
    // while. Its reading then ends and it closes the connection, which fails a request still waiting.
    timer<> expiry([&sk] { sk.shutdown_input(); });
    expiry.arm(std::chrono::seconds(5));
    if (first_error.empty()) {
        auto rep = con->make_request(std::move(req)).get();
        BOOST_REQUIRE(rep._status == http::reply::status_type::switching_protocols);
    } else {
        std::exception_ptr error;
        try {
            con->make_request(std::move(req)).get();
        } catch (...) {
            error = std::current_exception();
        }
        BOOST_REQUIRE_MESSAGE(error && fmt::format("{}", seastar::formattable(error)).find(first_error) != sstring::npos,
                fmt::format("the first request: {}", seastar::formattable(error)));
    }
    std::exception_ptr second_error;
    try {
        con->make_request(http::request::make("GET", "test", "/test")).get();
    } catch (...) {
        second_error = std::current_exception();
    }
    expiry.cancel();
    con->close().get();
    con = nullptr;
    cln.close().get();
    served.get();
    BOOST_REQUIRE_MESSAGE(second_error && fmt::format("{}", seastar::formattable(second_error)).find("can't carry another request: it switched protocols") != sstring::npos,
            fmt::format("the second request: {}", seastar::formattable(second_error)));
}

// A connection used directly can't carry another request after a 101 either.
SEASTAR_THREAD_TEST_CASE(test_connection_refuses_a_request_after_switching_protocols) {
    require_refused_after_switching_protocols(make_upgrade_request());
    // Also when a server that breaks RFC 9110 section 7.8 sends the 101 instead of 100 Continue, rather than
    // after it, and to a request that did not ask for it.
    auto req = http::request::make("POST", "test", "/test");
    req.set_expects_continue();
    req.write_body("txt", sstring("body"));
    require_refused_after_switching_protocols(std::move(req));
}

// Also when the body of the request that got the 101 then fails: the reason stays that the connection switched
// protocols.
SEASTAR_THREAD_TEST_CASE(test_connection_refuses_a_request_after_switching_protocols_during_the_body) {
    auto req = make_upgrade_request();
    req.write_body("txt", [] (output_stream<char>& out) -> future<> {
        // Fills the connection's buffer to take the request head along, for the server to answer it.
        co_await out.write(sstring(64 * 1024, 'x'));
        co_await out.flush();
        // Gives the client the time to read the 101 first.
        co_await seastar::sleep(std::chrono::milliseconds(100));
        throw std::runtime_error("the body source failed");
    });
    require_refused_after_switching_protocols(std::move(req), "the body source failed");
}

SEASTAR_TEST_CASE(test_client_retry_nested) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                    read_simple_http_request(in);
                    output_stream<char> out = sk.output();
                    sstring r200("HTTP/1.1 200 OK\r\nHost: localhost\r\n\r\n");
                    out.write(r200).get(); // now write complete response
                    out.flush().get();
                    out.close().get();
            });
        }).then([&ss] {
            return ss.accept().then([] (accept_result ar) {
                return seastar::async([sk = std::move(ar.connection)] () mutable {
                    input_stream<char> in = sk.input();
                    read_simple_http_request(in);
                    output_stream<char> out = sk.output();
                    sstring r200("HTTP/1.1 200 OK\r\nHost: localhost\r\n\r\n");
                    out.write(r200).get(); // now write complete response
                    out.flush().get();
                    out.close().get();
                });
            });
        });

        future<> client_ex = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 2, http::client::retry_requests::yes);
            auto req = http::request::make("GET", "test", "/test");
            size_t count = 0;
            BOOST_REQUIRE_EXCEPTION(cln.make_request(
                                           std::move(req),
                                           [&count](const http::reply&, input_stream<char>&&) {
                                               ++count;
                                               try {
                                                   try {
                                                       try {
                                                           throw std::system_error(EPIPE, std::system_category());
                                                       } catch (...) {
                                                           std::throw_with_nested(std::runtime_error("Some exception"));
                                                       }
                                                   } catch (...) {
                                                       std::throw_with_nested(std::system_error(ENOBUFS, std::system_category()));
                                                   }
                                               } catch (...) {
                                                   return make_exception_future(std::current_exception());
                                               }
                                           },
                                           http::reply::status_type::ok)
                                        .get(),
                                    std::system_error,
                                    [](auto& ex) { return ex.code().value() == ENOBUFS; });

            cln.close().get();
            BOOST_REQUIRE_EQUAL(count, 2);
        });

        when_all(std::move(client_ex), std::move(server)).discard_result().get();
    });
}

SEASTAR_TEST_CASE(test_client_response_parse_error) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write("HTTTT").get(); // write invalid line
                out.flush().get();
                out.close().get();
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto req = http::request::make("GET", "test", "/test");
            BOOST_REQUIRE_EXCEPTION(cln.make_request(std::move(req), [] (const http::reply& rep, input_stream<char>&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok).get(), httpd::response_parsing_exception, [] (auto& ex) {
                return sstring(ex.what()).contains("Invalid http server response. Reason: Parsing error at offset 3: encountered \"TT\".");
            });

            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

SEASTAR_TEST_CASE(test_client_abort_new_conn) {
    class delayed_factory : public http::connection_factory {
    public:
        virtual future<connected_socket> make(abort_source* as) override {
            SEASTAR_ASSERT(as != nullptr);
            return sleep_abortable(std::chrono::seconds(1), *as).then([] {
                return make_exception_future<connected_socket>(std::runtime_error("Shouldn't happen"));
            });
        }
    };

    return seastar::async([] {
        auto cln = http::client(std::make_unique<delayed_factory>());
        abort_source as;
        auto f = cln.make_request(http::request::make("GET", "test", "/test"), [] (const auto& rep, auto&& in) {
            return make_exception_future<>(std::runtime_error("Shouldn't happen"));
        }, http::reply::status_type::ok, &as);

        as.request_abort();
        BOOST_REQUIRE_THROW(f.get(), abort_requested_exception);
        cln.close().get();
    });
}

SEASTAR_TEST_CASE(test_client_abort_cached_conn) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        promise<> server_paused;
        promise<> server_resume;
        future<> server = ss.accept().then([&] (accept_result ar) {
            return seastar::async([&server_paused, &server_resume, sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                server_paused.set_value();
                server_resume.get_future().get();
                output_stream<char> out = sk.output();
                out.close().get();
            });
        });

        future<> client = seastar::async([&] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1 /* max connections */);
            // this request gets handled by server and ...
            auto f1 = cln.make_request(http::request::make("GET", "test", "/test"), [] (const auto& rep, auto&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok);
            server_paused.get_future().get();
            // ... this should hang waiting for cached connection
            abort_source as;
            auto f2 = cln.make_request(http::request::make("GET", "test", "/test"), [] (const auto& rep, auto&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok, &as);

            as.request_abort();
            BOOST_REQUIRE_THROW(f2.get(), abort_requested_exception);
            server_resume.set_value();
            cln.close().get();
            try {
                f1.get();
            } catch (...) {
            }
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

SEASTAR_TEST_CASE(test_client_abort_send_request) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([&] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.close().get();
            });
        });

        future<> client = seastar::async([&] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1 /* max connections */);
            abort_source as;
            auto req = http::request::make("GET", "test", "/test");
            promise<> client_paused;
            promise<> client_resume;
            req.write_body("txt", [&] (output_stream<char>&& out) {
                return seastar::async([&client_paused, &client_resume, out = std::move(out)] () mutable {
                    auto cl = deferred_close(out);
                    client_paused.set_value();
                    client_resume.get_future().get();
                    out.write("foo").get();
                    out.flush().get();
                });
            });
            auto f = cln.make_request(std::move(req), [] (const auto& rep, auto&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok, &as);
            client_paused.get_future().get();
            as.request_abort();
            client_resume.set_value();
            BOOST_REQUIRE_THROW(f.get(), abort_requested_exception);
            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// The size of the body sent to an early_reply_server, so that half of it is more than the socket buffers on
// loopback hold, also grown by autotuning.
static constexpr size_t early_reply_body_size = 32 * 1024 * 1024;

// A server that answers a request as soon as it has read the request head, before the body, as one that
// rejects a body as too large does.
struct early_reply_server {
    // The response, written as is.
    sstring response;
    // Whether the server keeps reading the rest of the request after answering, until the client closes the
    // connection, rather than closing the connection with the body unread, which resets it.
    bool keep_reading = false;
    // Whether the server stops sending after the response, as when it half-closes the connection.
    bool shut_output = false;
    bool tls = false;
};

// How the client gives the body of the request.
enum class early_reply_body {
    // A body writer, sent in chunks.
    chunked,
    // A body writer with the length given ahead.
    with_length,
    // A string.
    string,
};

// What the body writer does once the server has answered.
enum class after_answer {
    // Writes the rest of the body.
    write,
    // Writes the rest of the body, once the client has had the time to read the response, and returns when a
    // write fails, as a writer that ignores the errors of its writes does.
    wait_then_write_ignoring_errors,
    // Fails with the error of a connection of its own, once the client has had the time to read the response,
    // leaving a piece of the body in the stream for its close to flush.
    fail,
    // Aborts the request, once the client has had the time to read the response, then writes the rest of the
    // body.
    abort,
};

// Counts the payload of a chunked body as its bytes come, without the framing of the chunks.
struct chunked_body_counter {
    size_t payload = 0;
    // Whether the last chunk, of size 0, has come.
    bool ended = false;
    // What is left of the current chunk's payload, and of the line end after it.
    size_t payload_left = 0;
    size_t line_end_left = 0;
    // The start of a chunk size line that came without its end.
    std::string size_line;

    void feed(std::string_view data) {
        while (!data.empty() && !ended) {
            if (payload_left) {
                auto n = std::min(payload_left, data.size());
                payload += n;
                payload_left -= n;
                data.remove_prefix(n);
                line_end_left = payload_left ? 0 : 2;
            } else if (line_end_left) {
                auto n = std::min(line_end_left, data.size());
                line_end_left -= n;
                data.remove_prefix(n);
            } else {
                auto eol = data.find('\n');
                size_line += data.substr(0, eol == std::string_view::npos ? data.size() : eol + 1);
                if (eol == std::string_view::npos) {
                    return;
                }
                data.remove_prefix(eol + 1);
                payload_left = std::stoul(size_line, nullptr, 16);
                size_line.clear();
                ended = payload_left == 0;
            }
        }
    }
};

struct early_reply_result {
    std::optional<http::reply::status_type> status;
    sstring body;
    std::exception_ptr error;
    // How much of the request after its head reached the server, while it kept reading.
    size_t body_received = 0;
    // The end of the request that reached the server, while it kept reading.
    sstring body_end;
    // The payload of a chunked body that reached the server, while it kept reading.
    chunked_body_counter chunked_body;
    // Connections the client opened, one more when it sends a second request after the one tested.
    unsigned long connections = 0;
    // The error of the second request.
    std::exception_ptr second_error;
    // How long the request took.
    lowres_clock::duration took{};
};

// Sends a request with a large body to `server` and returns what the client got. With `second_request`, the
// client then sends a small request too, which the server answers on a new connection if the client opens
// one. Real sockets are used, as it is the kernel that keeps a response readable after the connection is reset.
static early_reply_result send_body_to_early_reply_server(early_reply_server server,
        early_reply_body body = early_reply_body::chunked, after_answer then = after_answer::write,
        bool second_request = false) {
    shared_ptr<tls::certificate_credentials> client_creds;
    auto lo = local_listen_options();
    server_socket ss;
    if (server.tls) {
        tls::credentials_builder server_builder;
        server_builder.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
        tls::credentials_builder client_builder;
        client_builder.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
        client_creds = client_builder.build_certificate_credentials();
        ss = tls::listen(server_builder.build_server_credentials(), socket_address(ipv4_addr("127.0.0.1", 0)), lo);
    } else {
        ss = seastar::listen(socket_address(ipv4_addr("127.0.0.1", 0)), lo);
    }
    auto addr = ss.local_address();
    early_reply_result result;
    promise<> server_answered;
    bool accepted = false;
    future<> served = ss.accept().then([&server_answered, &server, &result, &accepted] (accept_result ar) {
        accepted = true;
        return seastar::async([&server_answered, &server, &result, sk = std::move(ar.connection)] () mutable {
            // Also when the server fails, so that the client does not wait for it forever.
            auto answered = defer([&server_answered] () noexcept { server_answered.set_value(); });
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            sstring received;
            auto read_until = [&] (size_t length) {
                while (received.size() < length) {
                    auto buf = in.read().get();
                    BOOST_REQUIRE(!buf.empty());
                    received += sstring(buf.get(), buf.size());
                }
            };
            auto read_head = [&] {
                while (received.find("\r\n\r\n") == sstring::npos) {
                    read_until(received.size() + 1);
                }
                return received.find("\r\n\r\n") + 4;
            };
            // The head may come with the start of the body.
            auto head_end = read_head();
            result.body_received = received.size() - head_end;
            bool chunked = received.substr(0, head_end).find("chunked") != sstring::npos;
            if (chunked) {
                result.chunked_body.feed(std::string_view(received).substr(head_end));
            }
            out.write(server.response).get();
            out.flush().get();
            if (server.shut_output) {
                sk.shutdown_output();
            }
            if (server.keep_reading) {
                answered.cancel();
                server_answered.set_value();
                for (auto buf = in.read().get(); !buf.empty(); buf = in.read().get()) {
                    result.body_received += buf.size();
                    if (chunked) {
                        result.chunked_body.feed(std::string_view(buf.get(), buf.size()));
                    }
                    result.body_end += sstring(buf.get(), buf.size());
                    if (result.body_end.size() > 16) {
                        result.body_end = result.body_end.substr(result.body_end.size() - 16);
                    }
                }
            }
            out.close().get();
            in.close().get();
        });
    }).then([&ss, second_request] {
        if (!second_request) {
            return make_ready_future<>();
        }
        // The second request comes over a new connection, as the first one is not reused.
        return ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_simple_http_request(in);
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
                out.flush().get();
                out.close().get();
                in.close().get();
            });
        });
    });

    auto cln = server.tls ? http::client(addr, client_creds, "test.scylladb.org") : http::client(addr);
    // The server refers to this function's variables, so it is waited for also when the client fails.
    std::exception_ptr client_error;
    // Also ends a request that would never end, so that the test fails rather than hangs.
    request_deadline deadline(std::chrono::seconds(60));
    auto& as = *deadline.source();
    // Set when the request failed before the server got its connection.
    bool server_missed = false;
    try {
        auto req = http::request::make("POST", "test", "/test");
        auto writer = [&server_answered, &as, then] (output_stream<char>& out) -> future<> {
            // Flushing the body doesn't flush the connection, so the start of the body has to fill the
            // connection's buffer to take the request head along, for the server to answer it.
            auto piece = sstring(64 * 1024, 'x');
            co_await out.write(piece);
            co_await out.flush();
            co_await server_answered.get_future();
            if (then == after_answer::fail || then == after_answer::abort
                    || then == after_answer::wait_then_write_ignoring_errors) {
                // Gives the client the time to read the response first.
                co_await seastar::sleep(std::chrono::milliseconds(100));
            }
            if (then == after_answer::fail) {
                // Less than the stream's buffer, so that the write succeeds and only closing the stream flushes it.
                co_await out.write("more");
                throw std::system_error(ECONNRESET, std::system_category(), "source connection");
            }
            if (then == after_answer::abort) {
                as.request_abort();
            }
            try {
                for (size_t written = piece.size(); written < early_reply_body_size; written += piece.size()) {
                    co_await out.write(piece);
                }
            } catch (...) {
                // A writer that ignores the errors of its writes returns.
                if (then != after_answer::wait_then_write_ignoring_errors) {
                    throw;
                }
            }
        };
        switch (body) {
        case early_reply_body::chunked:
            req.write_body("txt", std::move(writer));
            break;
        case early_reply_body::with_length:
            req.write_body("txt", early_reply_body_size, std::move(writer));
            break;
        case early_reply_body::string:
            req.write_body("txt", sstring(early_reply_body_size, 'x'));
            break;
        }
        auto start = lowres_clock::now();
        try {
            cln.make_request(std::move(req), [&result] (const http::reply& rep, input_stream<char>&& in) {
                result.status = rep._status;
                return do_with(std::move(in), [&result] (input_stream<char>& in) {
                    return util::read_entire_stream_contiguous(in).then([&result] (sstring b) {
                        result.body = std::move(b);
                    });
                });
            }, std::nullopt, &as).get();
        } catch (...) {
            result.error = std::current_exception();
        }
        result.took = lowres_clock::now() - start;
        // A request ended by the deadline would pass for one that failed or was aborted.
        BOOST_REQUIRE_MESSAGE(result.took < std::chrono::seconds(55), "the request ran into the test's deadline");
        deadline.cancel();
        if (!accepted) {
            // The server would wait for the connection forever.
            ss.abort_accept();
            server_missed = true;
        }
        if (second_request) {
            // Over a reused connection, the server would take the request for more of the body and never
            // answer it.
            request_deadline deadline(std::chrono::seconds(5));
            try {
                cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&& in) {
                    return do_with(std::move(in), [] (input_stream<char>& in) {
                        return util::skip_entire_stream(in);
                    });
                }, http::reply::status_type::ok, deadline.source()).get();
            } catch (...) {
                result.second_error = std::current_exception();
                // Ends a server still waiting for the second connection, as when the first one was reused.
                ss.abort_accept();
            }
        }
        result.connections = cln.total_new_connections_nr();
    } catch (...) {
        client_error = std::current_exception();
        // Ends a server that never got the connection.
        ss.abort_accept();
    }
    // Closing the connection also ends a server waiting for more of the request.
    cln.close().get();
    if (result.second_error || server_missed) {
        // Fails with the aborted accept; the error of the request is the one to check.
        served.handle_exception([] (std::exception_ptr) {}).get();
    } else {
        served.get();
    }
    if (client_error) {
        std::rethrow_exception(client_error);
    }
    return result;
}

static const sstring payload_too_large = "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 8\r\n\r\ntoo long";

static void require_payload_too_large(const early_reply_result& result) {
    BOOST_REQUIRE_MESSAGE(!result.error, fmt::format("the request failed: {}", seastar::formattable(result.error)));
    BOOST_REQUIRE(result.status == http::reply::status_type::payload_too_large);
    BOOST_REQUIRE_EQUAL(result.body, "too long");
}

// A server that rejects a request may answer before it has read the body. The client returns that answer and
// stops sending the body, rather than sending all of it for the server to discard.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_stops_the_body) {
    for (auto body : {early_reply_body::chunked, early_reply_body::with_length, early_reply_body::string}) {
        auto result = send_body_to_early_reply_server({.response = payload_too_large, .keep_reading = true}, body);
        require_payload_too_large(result);
        // Far less than the whole body: what the socket buffers held, and a piece or two more.
        BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
    }
}

// The connection is not reused after an early response: the server may not have read the whole body.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_closes_the_connection) {
    auto result = send_body_to_early_reply_server({.response = payload_too_large, .keep_reading = true},
            early_reply_body::chunked, after_answer::write, true);
    require_payload_too_large(result);
    BOOST_REQUIRE_EQUAL(result.connections, 2);
    BOOST_REQUIRE_MESSAGE(!result.second_error, fmt::format("the second request failed: {}", seastar::formattable(result.second_error)));
}

// A connection used directly refuses a request after one whose body it did not send whole, since the server
// would take the new request for the rest of that body.
SEASTAR_THREAD_TEST_CASE(test_connection_refuses_a_request_after_a_cut_body) {
    auto ss = listen_locally();
    promise<> server_answered;
    connected_socket sk;
    future<> served = ss.accept().then([&server_answered, &sk] (accept_result ar) {
        sk = std::move(ar.connection);
        return seastar::async([&server_answered, &sk] {
            // Also when the server fails, so that the client does not wait for it forever.
            auto answered = defer([&server_answered] () noexcept { server_answered.set_value(); });
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_request_head(in);
            out.write(payload_too_large).get();
            out.flush().get();
            answered.cancel();
            server_answered.set_value();
            // Reads the rest of the request, and what follows it, until the client closes the connection.
            while (!in.read().get().empty()) {
            }
            out.close().get();
            in.close().get();
        });
    });

    // The client only counts the connection.
    auto cln = http::client(ss.local_address());
    auto con = seastar::make_shared<http::connection>(connect(ss.local_address()).get(), http::internal::client_ref(&cln));
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&server_answered] (output_stream<char>& out) -> future<> {
        // Fills the connection's buffer to take the request head along, for the server to answer it.
        auto piece = sstring(64 * 1024, 'x');
        co_await out.write(piece);
        co_await out.flush();
        co_await server_answered.get_future();
        for (size_t written = piece.size(); written < early_reply_body_size; written += piece.size()) {
            co_await out.write(piece);
        }
    });
    auto rep = con->make_request(std::move(req)).get();
    BOOST_REQUIRE(rep._status == http::reply::status_type::payload_too_large);
    auto in = con->in(rep);
    BOOST_REQUIRE_EQUAL(util::read_entire_stream_contiguous(in).get(), "too long");
    // Over this connection, the server would never answer, so it stops reading after a while. Its reading
    // then ends and it closes the connection, which fails a request still waiting.
    timer<> expiry([&sk] { sk.shutdown_input(); });
    expiry.arm(std::chrono::seconds(5));
    std::exception_ptr second_error;
    try {
        con->make_request(http::request::make("GET", "test", "/test")).get();
    } catch (...) {
        second_error = std::current_exception();
    }
    expiry.cancel();
    con->close().get();
    con = nullptr;
    cln.close().get();
    served.get();
    BOOST_REQUIRE_MESSAGE(second_error && fmt::format("{}", seastar::formattable(second_error)).find("can't carry another request") != sstring::npos,
            fmt::format("the second request: {}", seastar::formattable(second_error)));
}

// The same after a response that came instead of 100 Continue, when the body was not sent at all.
SEASTAR_THREAD_TEST_CASE(test_connection_refuses_a_request_after_an_unsent_body) {
    auto ss = listen_locally();
    connected_socket sk;
    future<> served = ss.accept().then([&sk] (accept_result ar) {
        sk = std::move(ar.connection);
        return seastar::async([&sk] {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write(payload_too_large).get();
            out.flush().get();
            // Waits for the body, and takes what follows for it, until the client closes the connection.
            while (!in.read().get().empty()) {
            }
            out.close().get();
            in.close().get();
        });
    });

    // The client only counts the connection.
    auto cln = http::client(ss.local_address());
    auto con = seastar::make_shared<http::connection>(connect(ss.local_address()).get(), http::internal::client_ref(&cln));
    auto req = http::request::make("POST", "test", "/test");
    req.set_expects_continue();
    req.write_body("txt", sstring("body"));
    auto rep = con->make_request(std::move(req)).get();
    BOOST_REQUIRE(rep._status == http::reply::status_type::payload_too_large);
    auto in = con->in(rep);
    BOOST_REQUIRE_EQUAL(util::read_entire_stream_contiguous(in).get(), "too long");
    // Over this connection, the server would never answer, so it stops reading after a while. Its reading
    // then ends and it closes the connection, which fails a request still waiting.
    timer<> expiry([&sk] { sk.shutdown_input(); });
    expiry.arm(std::chrono::seconds(5));
    std::exception_ptr second_error;
    try {
        con->make_request(http::request::make("GET", "test", "/test")).get();
    } catch (...) {
        second_error = std::current_exception();
    }
    expiry.cancel();
    con->close().get();
    con = nullptr;
    cln.close().get();
    served.get();
    BOOST_REQUIRE_MESSAGE(second_error && fmt::format("{}", seastar::formattable(second_error)).find("can't carry another request") != sstring::npos,
            fmt::format("the second request: {}", seastar::formattable(second_error)));
}

// When reading the response fails, as when the server stops sending without answering, no response can come for
// the body, so the rest of it is not sent either.
SEASTAR_THREAD_TEST_CASE(test_client_failed_read_stops_the_body) {
    auto result = send_body_to_early_reply_server({.response = "", .keep_reading = true, .shut_output = true});
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// An abort ends a write of the body that waits for a server which answered and then neither reads nor closes.
// Shutting down the input alone ends it on the io_uring backend, but not on linux-aio or epoll.
SEASTAR_THREAD_TEST_CASE(test_client_abort_ends_a_blocked_body_write) {
    auto ss = listen_locally();
    promise<> release;
    future<> served = ss.accept().then([&release] (accept_result ar) {
        return seastar::async([&release, sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            // Reads the head only, with whatever part of the body comes along.
            read_request_head(in);
            // Lets the client fill the socket buffers, so that its write waits.
            seastar::sleep(std::chrono::milliseconds(200)).get();
            out.write(payload_too_large).get();
            out.flush().get();
            // Neither reads nor closes, until the test is over.
            release.get_future().get();
            while (!in.read().get().empty()) {
            }
            out.close().get();
            in.close().get();
        });
    });

    auto cln = http::client(ss.local_address());
    abort_source as;
    timer<> aborter([&as] { as.request_abort(); });
    aborter.arm(std::chrono::milliseconds(500));
    // Ends a write the abort doesn't end, so that the test fails rather than hangs.
    timer<> releaser([&release] { release.set_value(); });
    releaser.arm(std::chrono::seconds(10));
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [] (output_stream<char>& out) -> future<> {
        auto piece = sstring(64 * 1024, 'x');
        for (size_t written = 0; written < early_reply_body_size; written += piece.size()) {
            co_await out.write(piece);
        }
    });
    std::exception_ptr error;
    auto start = lowres_clock::now();
    try {
        cln.make_request(std::move(req), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }, std::nullopt, &as).get();
    } catch (...) {
        error = std::current_exception();
    }
    // Closing the client waits for the connection, so for its write too.
    cln.close().get();
    auto took = lowres_clock::now() - start;
    if (releaser.cancel()) {
        release.set_value();
    }
    served.get();
    BOOST_REQUIRE_MESSAGE(error, "the request succeeded");
    BOOST_REQUIRE_THROW(std::rethrow_exception(error), abort_requested_exception);
    BOOST_REQUIRE_LT(took, std::chrono::seconds(5));
}

// An abort while a retry of the request is sending its body fails the request with the abort, as on the
// first attempt.
SEASTAR_THREAD_TEST_CASE(test_client_abort_during_a_retry) {
    auto ss = listen_locally();
    promise<> answered;
    future<> served = ss.accept().then([] (accept_result ar) {
        // Closes the first connection with the body unread, which resets it, so that the request is retried.
        return seastar::async([sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_request_head(in);
            out.close().get();
            in.close().get();
        });
    }).then([&ss, &answered] {
        return ss.accept().then([&answered] (accept_result ar) {
            return seastar::async([&answered, sk = std::move(ar.connection)] () mutable {
                // Also when the server fails, so that the client does not wait for it forever.
                auto set = defer([&answered] () noexcept { answered.set_value(); });
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_request_head(in);
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok").get();
                out.flush().get();
                set.cancel();
                answered.set_value();
                while (!in.read().get().empty()) {
                }
                out.close().get();
                in.close().get();
            });
        });
    });

    // Connects to the server over real sockets, as the reset that makes the client retry needs them.
    class tcp_factory : public http::connection_factory {
        socket_address _addr;
    public:
        explicit tcp_factory(socket_address addr) : _addr(addr) {}
        future<connected_socket> make(abort_source*) override {
            return connect(_addr);
        }
    };
    auto cln = http::client(std::make_unique<tcp_factory>(ss.local_address()), 1, http::client::retry_requests::yes);
    abort_source as;
    unsigned attempts = 0;
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&] (output_stream<char>& out) -> future<> {
        auto attempt = ++attempts;
        auto piece = sstring(64 * 1024, 'x');
        co_await out.write(piece);
        co_await out.flush();
        if (attempt == 2) {
            co_await answered.get_future();
            // Gives the client the time to read the response first.
            co_await seastar::sleep(std::chrono::milliseconds(100));
            as.request_abort();
        }
        for (size_t written = piece.size(); written < early_reply_body_size; written += piece.size()) {
            co_await out.write(piece);
        }
    });
    std::exception_ptr error;
    try {
        cln.make_request(std::move(req), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }, std::nullopt, &as).get();
    } catch (...) {
        error = std::current_exception();
        // Ends a server still waiting for a connection.
        ss.abort_accept();
    }
    cln.close().get();
    served.handle_exception([] (std::exception_ptr) {}).get();
    BOOST_REQUIRE_MESSAGE(attempts == 2, fmt::format("{} attempts, the error: {}", attempts, seastar::formattable(error)));
    BOOST_REQUIRE_MESSAGE(error, "the request succeeded");
    BOOST_REQUIRE_THROW(std::rethrow_exception(error), abort_requested_exception);
}

// A server may answer with a success while it still reads the body. The body is then sent whole.
SEASTAR_THREAD_TEST_CASE(test_client_early_success_reply_keeps_the_body) {
    for (auto body : {early_reply_body::chunked, early_reply_body::with_length}) {
        auto result = send_body_to_early_reply_server({.response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", .keep_reading = true}, body);
        BOOST_REQUIRE_MESSAGE(!result.error, fmt::format("the request failed: {}", seastar::formattable(result.error)));
        BOOST_REQUIRE(result.status == http::reply::status_type::ok);
        BOOST_REQUIRE_EQUAL(result.body, "ok");
        if (body == early_reply_body::with_length) {
            BOOST_REQUIRE_EQUAL(result.body_received, early_reply_body_size);
        } else {
            // The chunks carry the whole body, and the last one ends it.
            BOOST_REQUIRE_EQUAL(result.chunked_body.payload, early_reply_body_size);
            BOOST_REQUIRE(result.chunked_body.ended);
            BOOST_REQUIRE(result.body_end.ends_with("\r\n0\r\n\r\n"));
        }
    }
}

// After an early response that lets the body go on, the connection is reused once the body was sent whole: the
// server read the body to its end.
SEASTAR_THREAD_TEST_CASE(test_client_reuses_a_connection_after_an_early_success_reply) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    promise<> answered;
    future<> server = ss.accept().then([&answered] (accept_result ar) {
        return seastar::async([&answered, sk = std::move(ar.connection)] () mutable {
            // Also when the server fails, so that the client does not wait for it forever.
            auto set = defer([&answered] () noexcept { answered.set_value(); });
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            sstring received;
            auto read_until = [&] (std::string_view end) {
                while (received.find(end) == sstring::npos) {
                    auto buf = in.read().get();
                    if (buf.empty()) {
                        return false;
                    }
                    received += sstring(buf.get(), buf.size());
                }
                return true;
            };
            BOOST_REQUIRE(read_until("\r\n\r\n"));
            out.write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok").get();
            out.flush().get();
            set.cancel();
            answered.set_value();
            // Reads the rest of the body, which ends with the last chunk.
            BOOST_REQUIRE(read_until("\r\n0\r\n\r\n"));
            received = received.substr(received.find("\r\n0\r\n\r\n") + 7);
            // Answers the second request, if it comes over this connection.
            if (read_until("\r\n\r\n")) {
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
                out.flush().get();
                while (!in.read().get().empty()) {
                }
            }
            out.close().get();
            in.close().get();
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&answered] (output_stream<char>& out) -> future<> {
        // Fills the connection's buffer to take the request head along, for the server to answer it.
        co_await out.write(sstring(64 * 1024, 'x'));
        co_await out.flush();
        co_await answered.get_future();
        // Gives the client the time to read the response first.
        co_await seastar::sleep(std::chrono::milliseconds(100));
        co_await out.write(sstring(1024, 'y'));
    });
    // A request over a new connection, which the server doesn't accept, would never be answered.
    request_deadline deadline(std::chrono::seconds(5));
    std::exception_ptr error;
    auto make = [&cln, &deadline] (http::request r) {
        cln.make_request(std::move(r), [] (const http::reply&, input_stream<char>&& in) {
            return do_with(std::move(in), [] (input_stream<char>& in) {
                return util::skip_entire_stream(in);
            });
        }, http::reply::status_type::ok, deadline.source()).get();
    };
    try {
        make(std::move(req));
        make(http::request::make("GET", "test", "/test"));
    } catch (...) {
        error = std::current_exception();
    }
    deadline.cancel();
    auto connections = cln.total_new_connections_nr();
    cln.close().get();
    server.get();
    BOOST_REQUIRE_MESSAGE(!error, fmt::format("a request failed: {}", seastar::formattable(error)));
    BOOST_REQUIRE_EQUAL(connections, 1);
}

// A write to the connection fails before the server's error response arrives: the server stops reading as soon as
// it has the request head, and answers a little later. The client keeps reading after the failed write, as the
// connection is broken and reading ends by itself, and returns the response rather than the write error.
SEASTAR_THREAD_TEST_CASE(test_client_returns_an_error_response_that_comes_after_a_failed_write) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    promise<> stopped_reading;
    future<> server = ss.accept().then([&stopped_reading] (accept_result ar) {
        return seastar::async([&stopped_reading, sk = std::move(ar.connection)] () mutable {
            // Also when the server fails, so that the client does not wait for it forever.
            auto set = defer([&stopped_reading] () noexcept { stopped_reading.set_value(); });
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_request_head(in);
            // The client's writes fail from now on.
            sk.shutdown_input();
            set.cancel();
            stopped_reading.set_value();
            seastar::sleep(std::chrono::milliseconds(100)).get();
            out.write(payload_too_large).get();
            out.flush().get();
            out.close().get();
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&stopped_reading] (output_stream<char>& out) -> future<> {
        // Fills the connection's buffer to take the request head along, for the server to read it.
        co_await out.write(sstring(64 * 1024, 'x'));
        co_await out.flush();
        co_await stopped_reading.get_future();
        co_await out.write(sstring(64 * 1024, 'y'));
        co_await out.flush();
    });
    request_deadline deadline(std::chrono::seconds(5));
    std::optional<http::reply::status_type> status;
    sstring body;
    std::exception_ptr error;
    try {
        cln.make_request(std::move(req), [&status, &body] (const http::reply& rep, input_stream<char>&& in) {
            status = rep._status;
            return do_with(std::move(in), [&body] (input_stream<char>& in) {
                return util::read_entire_stream_contiguous(in).then([&body] (sstring b) {
                    body = std::move(b);
                });
            });
        }, std::nullopt, deadline.source()).get();
    } catch (...) {
        error = std::current_exception();
    }
    deadline.cancel();
    cln.close().get();
    server.get();
    BOOST_REQUIRE_MESSAGE(!error, fmt::format("the request failed: {}", seastar::formattable(error)));
    BOOST_REQUIRE(status == http::reply::status_type::payload_too_large);
    BOOST_REQUIRE_EQUAL(body, "too long");
}

// Fails one send of the client once `fail` is set, as a socket of a connection factory may fail a write while the
// connection stays open.
struct failing_send_injector : public loopback_error_injector {
    bool fail = false;
    error client_snd_error() override {
        return std::exchange(fail, false) ? error::one_shot : error::none;
    }
};

class failing_send_http_factory : public http::connection_factory {
    loopback_socket_impl lsi;
public:
    failing_send_http_factory(loopback_connection_factory& f, failing_send_injector& injector) : lsi(f, &injector) {}
    future<connected_socket> make(abort_source*) override {
        return lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr()));
    }
};

// A write to the connection fails for another reason than the server resetting or closing the connection, while
// the server still waits for the body. No response comes, so the client returns the error of the write rather
// than waiting for one.
SEASTAR_THREAD_TEST_CASE(test_client_returns_the_error_of_a_write_to_an_open_connection) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    failing_send_injector injector;
    future<> server = ss.accept().then([] (accept_result ar) {
        return seastar::async([sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            // Waits for the rest of the body until the client closes the connection.
            while (!in.read().get().empty()) {
            }
            in.close().get();
        });
    });

    auto cln = http::client(std::make_unique<failing_send_http_factory>(lcf, injector), 1, http::client::retry_requests::no);
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&injector] (output_stream<char>& out) -> future<> {
        co_await out.write(sstring(64 * 1024, 'x'));
        co_await out.flush();
        injector.fail = true;
        co_await out.write(sstring(64 * 1024, 'y'));
        co_await out.flush();
    });
    // Waiting for a response would end only here.
    request_deadline deadline(std::chrono::seconds(5));
    std::exception_ptr error;
    try {
        cln.make_request(std::move(req), [] (const http::reply&, input_stream<char>&& in) {
            return do_with(std::move(in), [] (input_stream<char>& in) {
                return util::skip_entire_stream(in);
            });
        }, std::nullopt, deadline.source()).get();
    } catch (...) {
        error = std::current_exception();
    }
    deadline.cancel();
    cln.close().get();
    server.get();
    BOOST_REQUIRE_MESSAGE(error && fmt::format("{}", seastar::formattable(error)).find("test injected glitch on send") != sstring::npos,
            fmt::format("the request: {}", seastar::formattable(error)));
}

// The same over TLS, where a session fails every read once a write has failed, so the answer has to be read
// while the body is being sent.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_stops_the_body_over_tls) {
    auto result = send_body_to_early_reply_server({.response = payload_too_large, .keep_reading = true, .tls = true});
    require_payload_too_large(result);
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// A 1xx response that was not asked for comes before the final one, and is skipped.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_after_an_informational_one) {
    auto result = send_body_to_early_reply_server({.response = "HTTP/1.1 100 Continue\r\n\r\n" + payload_too_large, .keep_reading = true});
    require_payload_too_large(result);
}

// A server that closes the connection with the body unread resets it, and sending the rest of the body fails.
// The answer that arrived before is returned rather than the error of the write.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_to_unread_body) {
    require_payload_too_large(send_body_to_early_reply_server({.response = payload_too_large}));
}

// Whether `ep` is the error of a connection the peer closed or reset, also nested in another one, as TLS does.
static bool is_connection_reset(std::exception_ptr ep) {
    while (ep) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::system_error& e) {
            if (e.code() == std::errc::broken_pipe || e.code() == std::errc::connection_reset) {
                return true;
            }
            try {
                std::rethrow_if_nested(e);
            } catch (...) {
                ep = std::current_exception();
                continue;
            }
            return false;
        } catch (...) {
            return false;
        }
    }
    return false;
}

// Over TLS, a session fails every read once a write has failed, so the answer is returned only when it was
// read before the write failed. Otherwise the error of the write is, at once.
SEASTAR_THREAD_TEST_CASE(test_client_early_reply_to_unread_body_over_tls) {
    auto result = send_body_to_early_reply_server({.response = payload_too_large, .tls = true});
    if (!result.error) {
        require_payload_too_large(result);
    } else {
        BOOST_REQUIRE_MESSAGE(is_connection_reset(result.error), fmt::format("unexpected error: {}", seastar::formattable(result.error)));
        BOOST_REQUIRE(result.took < std::chrono::seconds(5));
    }
}

// A success the server sent before it reset the connection doesn't say the whole body arrived, so the error
// of the write is returned rather than the success.
SEASTAR_THREAD_TEST_CASE(test_client_early_success_reply_to_unread_body) {
    auto result = send_body_to_early_reply_server({.response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE_MESSAGE(is_connection_reset(result.error), fmt::format("unexpected error: {}", seastar::formattable(result.error)));
}

// A body writer that fails for a reason of its own after an early success: its error is returned, as the
// server got only part of the body.
SEASTAR_THREAD_TEST_CASE(test_client_body_writer_error_after_early_success_reply) {
    auto result = send_body_to_early_reply_server({.response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", .keep_reading = true},
            early_reply_body::chunked, after_answer::fail);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), std::system_error, [] (const std::system_error& e) {
        return e.code().value() == ECONNRESET && std::string_view(e.what()).find("source connection") != std::string_view::npos;
    });
}

// A body writer that fails with an error of its own after reading the response has failed, here because the
// server closed the connection without one: the error of the read is returned, as the failed read came first and
// stopped the body, and a body writer may report a stopped write as an error of its own.
SEASTAR_THREAD_TEST_CASE(test_client_body_writer_error_after_failed_read) {
    auto result = send_body_to_early_reply_server({.response = ""}, early_reply_body::chunked, after_answer::fail);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE_MESSAGE(result.error, "the request succeeded");
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), std::system_error, [] (const std::system_error& e) {
        return e.code().value() == ECONNABORTED;
    });
}

// A server may close a kept-alive connection just as the client starts the next request on it, as when its idle
// timeout ends then. The request reads the end of the connection at once, which stops the body, and is retried
// over a new connection, also when the body writer reports the stopped write as an error of its own.
SEASTAR_THREAD_TEST_CASE(test_client_retries_a_body_over_a_connection_the_server_closed) {
    auto ss = listen_locally();
    promise<> close_now;
    future<> served = ss.accept().then([&close_now] (accept_result ar) {
        return seastar::async([&close_now, sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
            out.flush().get();
            // Closes the connection once the client has started the next request on it.
            close_now.get_future().get();
            out.close().get();
            in.close().get();
        });
    }).then([&ss] {
        return ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                // Reads the request to the end of its chunked body, so that closing doesn't reset the connection.
                sstring received;
                while (!received.ends_with("\r\n0\r\n\r\n")) {
                    auto buf = in.read().get();
                    BOOST_REQUIRE(!buf.empty());
                    received += sstring(buf.get(), buf.size());
                }
                out.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n").get();
                out.flush().get();
                out.close().get();
                in.close().get();
            });
        });
    });

    auto skip_body = [] (const http::reply&, input_stream<char>&& in) {
        return do_with(std::move(in), [] (input_stream<char>& in) {
            return util::skip_entire_stream(in);
        });
    };
    auto cln = http::client(ss.local_address());
    unsigned attempts = 0;
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [&attempts, &close_now] (output_stream<char>& out) -> future<> {
        if (++attempts == 1) {
            close_now.set_value();
        }
        // Gives the client the time to read the end of the connection first.
        co_await seastar::sleep(std::chrono::milliseconds(100));
        try {
            co_await out.write("body");
            co_await out.flush();
        } catch (...) {
            // Reports the failed write as an error of its own, without nesting it.
            throw std::runtime_error("the writer's own error");
        }
    });
    // Ends a request that would never end, so that the test fails rather than hangs.
    request_deadline deadline(std::chrono::seconds(10));
    std::exception_ptr error;
    try {
        cln.make_request(http::request::make("GET", "test", "/test"), skip_body, http::reply::status_type::ok,
                deadline.source()).get();
        cln.make_request(std::move(req), skip_body, http::default_retry_strategy(), http::reply::status_type::ok,
                deadline.source()).get();
    } catch (...) {
        error = std::current_exception();
        // Ends a server still waiting for a connection.
        ss.abort_accept();
        if (attempts == 0) {
            close_now.set_value();
        }
    }
    deadline.cancel();
    auto connections = cln.total_new_connections_nr();
    cln.close().get();
    if (error) {
        served.handle_exception([] (std::exception_ptr) {}).get();
    } else {
        served.get();
    }
    BOOST_REQUIRE_MESSAGE(!error, fmt::format("the request failed: {}", seastar::formattable(error)));
    BOOST_REQUIRE_EQUAL(attempts, 2);
    BOOST_REQUIRE_EQUAL(connections, 2);
}

// An abort stops sending the body too, not only waiting for the response.
SEASTAR_THREAD_TEST_CASE(test_client_abort_stops_the_body) {
    auto result = send_body_to_early_reply_server({.response = "", .keep_reading = true},
            early_reply_body::chunked, after_answer::abort);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), abort_requested_exception, [] (const auto&) { return true; });
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// The same over TLS, where shutting the connection down either way closes the session, which also stops the
// body.
SEASTAR_THREAD_TEST_CASE(test_client_abort_stops_the_body_over_tls) {
    auto result = send_body_to_early_reply_server({.response = "", .keep_reading = true, .tls = true},
            early_reply_body::chunked, after_answer::abort);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), abort_requested_exception, [] (const auto&) { return true; });
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// An error response that arrived before an abort is not returned after it either.
SEASTAR_THREAD_TEST_CASE(test_client_abort_after_early_reply) {
    auto result = send_body_to_early_reply_server({.response = payload_too_large, .keep_reading = true},
            early_reply_body::chunked, after_answer::abort);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), abort_requested_exception, [] (const auto&) { return true; });
}

// The same after a response that leaves the body to be sent whole: the response is not returned after an abort.
SEASTAR_THREAD_TEST_CASE(test_client_abort_after_early_success_reply_stops_the_body) {
    auto result = send_body_to_early_reply_server({.response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", .keep_reading = true},
            early_reply_body::chunked, after_answer::abort);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), abort_requested_exception, [] (const auto&) { return true; });
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// Without a response, the request fails with the error of the connection: of the write, or of the read when it
// failed first and stopped the body.
SEASTAR_THREAD_TEST_CASE(test_client_no_reply_to_unread_body) {
    auto result = send_body_to_early_reply_server({.response = ""});
    BOOST_REQUIRE(result.error);
    BOOST_REQUIRE(!result.status);
}

// A body writer that ignores the error of a stopped write and returns, with a body of known length. The server
// stopped sending without answering while it still reads, so reading failed and stopped the body, and no write
// can fail on its own. The request fails with the error of the read, as with a chunked body, not with a body
// shorter than its length.
SEASTAR_THREAD_TEST_CASE(test_client_body_writer_ignoring_a_stopped_write) {
    auto result = send_body_to_early_reply_server({.response = "", .keep_reading = true, .shut_output = true},
            early_reply_body::with_length, after_answer::wait_then_write_ignoring_errors);
    BOOST_REQUIRE(!result.status);
    BOOST_REQUIRE_MESSAGE(result.error, "the request succeeded");
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(result.error), std::system_error, [] (const std::system_error& e) {
        return e.code().value() == ECONNABORTED;
    });
    BOOST_REQUIRE_LT(result.body_received, early_reply_body_size / 2);
}

// A body writer may fail with the error of a connection of its own, as when it copies from one that was reset.
// The connection to the server stays open and no response comes, so the error of the writer is returned
// rather than waited on.
static void test_body_writer_connection_error(bool tls) {
    auto lo = local_listen_options();
    shared_ptr<tls::certificate_credentials> client_creds;
    server_socket ss;
    if (tls) {
        tls::credentials_builder server_builder;
        server_builder.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
        tls::credentials_builder client_builder;
        client_builder.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
        client_creds = client_builder.build_certificate_credentials();
        ss = tls::listen(server_builder.build_server_credentials(), socket_address(ipv4_addr("127.0.0.1", 0)), lo);
    } else {
        ss = seastar::listen(socket_address(ipv4_addr("127.0.0.1", 0)), lo);
    }
    auto addr = ss.local_address();
    future<> server = ss.accept().then([] (accept_result ar) {
        return seastar::async([sk = std::move(ar.connection)] () mutable {
            // Reads the request until the client closes the connection, without answering.
            input_stream<char> in = sk.input();
            try {
                while (!in.read().get().empty()) {
                }
            } catch (...) {
                // A TLS client may close without a clean shutdown.
            }
            in.close().get();
        });
    });

    auto cln = tls ? http::client(addr, client_creds, "test.scylladb.org") : http::client(addr);
    auto req = http::request::make("POST", "test", "/test");
    req.write_body("txt", [] (output_stream<char>& out) -> future<> {
        co_await out.write(sstring(64 * 1024, 'x'));
        co_await out.flush();
        throw std::system_error(ECONNRESET, std::system_category(), "source connection");
    });
    // A client that waited for a response would wait forever: the deadline fails the request instead.
    request_deadline deadline(std::chrono::seconds(10));
    auto start = lowres_clock::now();
    std::exception_ptr error;
    try {
        cln.make_request(std::move(req), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }, std::nullopt, deadline.source()).get();
    } catch (...) {
        error = std::current_exception();
    }
    auto took = lowres_clock::now() - start;
    deadline.cancel();
    // The server refers to nothing here, but is waited for before the checks, which may throw.
    cln.close().get();
    server.get();
    BOOST_REQUIRE(error);
    BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(error), std::system_error, [] (const std::system_error& e) {
        return e.code().value() == ECONNRESET && std::string_view(e.what()).find("source connection") != std::string_view::npos;
    });
    // Not after a timeout, such as that of a TLS session waiting for the peer to close.
    BOOST_REQUIRE(took < std::chrono::seconds(5));
}

SEASTAR_THREAD_TEST_CASE(test_client_body_writer_connection_error) {
    test_body_writer_connection_error(false);
}

SEASTAR_THREAD_TEST_CASE(test_client_body_writer_connection_error_over_tls) {
    test_body_writer_connection_error(true);
}

SEASTAR_TEST_CASE(test_client_abort_recv_response) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        promise<> server_paused;
        promise<> server_resume;
        future<> server = ss.accept().then([&] (accept_result ar) {
            return seastar::async([&server_paused, &server_resume, sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                server_paused.set_value();
                server_resume.get_future().get();
                output_stream<char> out = sk.output();
                out.close().get();
            });
        });

        future<> client = seastar::async([&] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1 /* max connections */);
            abort_source as;
            auto f = cln.make_request(http::request::make("GET", "test", "/test"), [] (const auto& rep, auto&& in) {
                return make_exception_future<>(std::runtime_error("Shouldn't happen"));
            }, http::reply::status_type::ok, &as);
            server_paused.get_future().get();
            as.request_abort();
            BOOST_REQUIRE_THROW(f.get(), abort_requested_exception);
            server_resume.set_value();
            cln.close().get();
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

SEASTAR_TEST_CASE(test_client_retry_request) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        future<> server = ss.accept().then([] (accept_result ar) {
            return seastar::async([sk = std::move(ar.connection)] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write("HTTTT").get(); // write incomplete response
                out.flush().get();
                out.close().get();
            });
        }).then([&ss] {
            return ss.accept().then([] (accept_result ar) {
                return seastar::async([sk = std::move(ar.connection)] () mutable {
                    input_stream<char> in = sk.input();
                    read_simple_http_request(in);
                    output_stream<char> out = sk.output();
                    sstring r200("HTTP/1.1 200 OK\r\nHost: localhost\r\n\r\n");
                    out.write(r200).get(); // now write complete response
                    out.flush().get();
                    out.close().get();
                });
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 2, http::client::retry_requests::yes);
            auto req = http::request::make("GET", "test", "/test");
            bool got_response = false;
            cln.make_request(std::move(req), [&] (const http::reply& rep, input_stream<char>&& in) {
                got_response = true;
                return make_ready_future<>();
            }, http::reply::status_type::ok).get();
            cln.close().get();
            BOOST_REQUIRE(got_response);
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// The handler leaves the body unread, and the peer that would have received an
// error reply is the one that went away, so the only thing a truncated request
// body decides is that the connection cannot be reused.
SEASTAR_TEST_CASE(test_request_body_ends_early) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        server.set_content_streaming(true);
        loopback_socket_impl lsi(lcf);
        httpd::http_server_tester::listeners(server).emplace_back(lcf.get_server_socket());

        future<> client = seastar::async([&lsi] {
            connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
            input_stream<char> input(c_socket.input());
            output_stream<char> output(c_socket.output());
            // None of the declared body arrives, so the probe below reads straight
            // to end of stream with all 32 bytes still owed.
            output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nContent-Length: 32\r\n\r\n")).get();
            output.flush().get();
            output.close().get();
            input.close().get();
        });

        auto handler = new json_test_handler(json::stream_object("hello"));
        server._routes.put(GET, "/test", handler);
        server.do_accepts(0).get();

        client.get();
        // Without the guard the read fails with a std::system_error, which is not a
        // base_exception, so it escapes the error-reply path and is counted here.
        BOOST_REQUIRE_EQUAL(server.read_errors(), 0u);
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_client_retry_body_ends_early) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto write_reply = [] (accept_result ar, size_t body) {
            return seastar::async([sk = std::move(ar.connection), body] () mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                out.write(format("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n", 128)).get();
                out.write(sstring(body, 'a')).get();
                out.flush().get();
                out.close().get();
            });
        };
        future<> server = ss.accept().then([write_reply] (accept_result ar) {
            return write_reply(std::move(ar), 64); // half the declared body, then hang up
        }).then([&ss, write_reply] {
            return ss.accept().then([write_reply] (accept_result ar) {
                return write_reply(std::move(ar), 128); // the retry gets it whole
            });
        });

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 2, http::client::retry_requests::yes);
            auto req = http::request::make("GET", "test", "/test");
            size_t got = 0;
            cln.make_request(std::move(req), [&got] (const http::reply& rep, input_stream<char>&& in) {
                return seastar::async([&got, in = std::move(in)] () mutable {
                    auto close = deferred_close(in);
                    got = util::read_entire_stream_contiguous(in).get().size();
                });
            }, http::reply::status_type::ok).get();
            cln.close().get();
            BOOST_REQUIRE_EQUAL(got, 128);
        });

        when_all(std::move(client), std::move(server)).discard_result().get();
    });
}

// Returns false when the client closed the connection before sending a request.
static bool read_http_request_or_eof(input_stream<char>& in) {
    sstring req;
    while (!req.ends_with("\r\n\r\n")) {
        auto r = in.read().get();
        if (r.empty()) {
            return false;
        }
        req += sstring(r.get(), r.size());
    }
    return true;
}

// Answers requests with `replies` in order, on as many connections as the client opens,
// so a test can count the client's connections instead of hanging on an unanswered dial.
// Ends after abort_accept() once the client has closed every connection.
static future<> serve_replies(server_socket& ss, std::vector<sstring> replies) {
    return seastar::async([&ss, replies = std::move(replies)] {
        size_t next = 0;
        std::vector<future<>> connections;
        while (true) {
            accept_result ar;
            try {
                ar = ss.accept().get();
            } catch (...) {
                break;
            }
            connections.push_back(seastar::async([sk = std::move(ar.connection), &replies, &next] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                try {
                    while (next < replies.size() && read_http_request_or_eof(in)) {
                        out.write(replies[next++]).get();
                        out.flush().get();
                    }
                } catch (...) {
                    // The client is allowed to drop the connection mid-reply.
                }
                out.close().handle_exception([] (auto) {}).get();
            }));
        }
        when_all(connections.begin(), connections.end()).discard_result().get();
    });
}

static sstring make_reply(sstring status, size_t body_length) {
    return format("HTTP/1.1 {}\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n{}", status, body_length, sstring(body_length, 'a'));
}

// An unexpected status leaves a short body unread, which is drained to keep the
// connection.
SEASTAR_TEST_CASE(test_client_keeps_connection_after_unexpected_status) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto server = serve_replies(ss, {make_reply("404 Not Found", 64), make_reply("200 OK", 0)});

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        auto stop = defer([&] () noexcept {
            cln.close().get();
            ss.abort_accept();
            server.get();
        });
        BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            BOOST_FAIL("the handler must not see an unexpected status");
            return make_ready_future<>();
        }, http::reply::status_type::ok).get(), httpd::unexpected_status_error);
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }, http::reply::status_type::ok).get();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 1);
    });
}

// A handler that failed without reading a short body: the rest is drained to keep the
// connection.
SEASTAR_TEST_CASE(test_client_drains_body_after_handler_error) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto server = serve_replies(ss, {make_reply("503 Service Unavailable", 64), make_reply("200 OK", 0)});

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        auto stop = defer([&] () noexcept {
            cln.close().get();
            ss.abort_accept();
            server.get();
        });
        BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            return make_exception_future<>(std::runtime_error("refused"));
        }).get(), std::runtime_error);
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
            BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
            return make_ready_future<>();
        }).get();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 1);
    });
}

// A handler that throws instead of returning a failed future gets the same treatment:
// the rest of the body is drained, so the next request does not read it as a reply.
SEASTAR_TEST_CASE(test_client_drains_body_after_handler_throws) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto server = serve_replies(ss, {make_reply("503 Service Unavailable", 64), make_reply("200 OK", 0)});

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        auto stop = defer([&] () noexcept {
            cln.close().get();
            ss.abort_accept();
            server.get();
        });
        BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) -> future<> {
            throw std::runtime_error("refused");
        }).get(), std::runtime_error);
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
            BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
            return make_ready_future<>();
        }).get();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 1);
    });
}

// A chunked body that breaks its framing leaves no way to find where the next reply
// starts, so the connection is dropped even though the handler read to the error, and
// even with no limit on draining.
SEASTAR_THREAD_TEST_CASE(test_client_drops_connection_after_bad_chunk) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {
        "HTTP/1.1 200 OK\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcdXX",
        make_reply("200 OK", 0)});

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no, std::numeric_limits<size_t>::max());
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&& in) {
        return do_with(std::move(in), [] (auto& in) {
            return util::read_entire_stream_contiguous(in).discard_result();
        });
    }).get(), std::exception);
    cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
        BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
        return make_ready_future<>();
    }).get();
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);
}

// A chunked body the handler did not read has no known length, so an unlimited drain
// limit must not skip it: that skip would read on into the next reply.
SEASTAR_THREAD_TEST_CASE(test_client_drops_connection_after_unread_chunked_body_unlimited_drain) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {
        "HTTP/1.1 503 Service Unavailable\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcd\r\n0\r\n\r\n",
        make_reply("200 OK", 0)});

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no, std::numeric_limits<size_t>::max());
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    // That skip would wait for the server to close; the deadline turns it into a failure.
    abort_on_expiry<lowres_clock> deadline(lowres_clock::now() + std::chrono::seconds(10));
    BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
        return make_exception_future<>(std::runtime_error("refused"));
    }, std::nullopt, &deadline.abort_source()).get(), std::runtime_error);
    cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
        BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
        return make_ready_future<>();
    }).get();
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);
}

// An abort that fails a retry attempt ends the request without asking the retry strategy
// again, as it does for the first attempt.
SEASTAR_THREAD_TEST_CASE(test_client_no_retry_decision_after_abort_during_retry) {
    class counting_retry_strategy final : public http::retry_strategy {
        unsigned& _calls;
    public:
        explicit counting_retry_strategy(unsigned& calls) : _calls(calls) {}
        future<bool> should_retry(std::exception_ptr, unsigned) const override {
            ++_calls;
            return make_ready_future<bool>(true);
        }
    };

    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {make_reply("503 Service Unavailable", 0), make_reply("503 Service Unavailable", 0)});

    abort_source as;
    unsigned calls = 0;
    counting_retry_strategy strategy(calls);
    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    unsigned handled = 0;
    BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [&handled, &as] (const http::reply&, input_stream<char>&&) {
        if (++handled == 2) {
            as.request_abort();
        }
        return make_exception_future<>(std::runtime_error("refused"));
    }, strategy, std::nullopt, &as).get(), abort_requested_exception);
    BOOST_REQUIRE_EQUAL(handled, 2);
    BOOST_REQUIRE_EQUAL(calls, 1);
}

// The server closes right after a framed reply, before the client has seen its FIN, and the
// handler fails with a transport error. The retry that error causes must go out on a new
// connection, not on this one taken back from the pool.
SEASTAR_THREAD_TEST_CASE(test_client_retries_transport_error_on_new_connection) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    unsigned accepted = 0;
    auto reply_and_close = [&accepted] (accept_result ar) {
        ++accepted;
        return seastar::async([sk = std::move(ar.connection)] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write(make_reply("200 OK", 0)).get();
            out.flush().get();
            out.close().get();
        });
    };
    future<> server = ss.accept().then(reply_and_close).then([&ss, reply_and_close] {
        return ss.accept().then(reply_and_close);
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 2, http::client::retry_requests::yes);
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.handle_exception([] (auto) {}).get();
    });
    unsigned handled = 0;
    BOOST_REQUIRE_EXCEPTION(cln.make_request(http::request::make("GET", "test", "/test"), [&handled] (const http::reply&, input_stream<char>&&) {
        ++handled;
        return make_exception_future<>(std::system_error(EPIPE, std::system_category()));
    }).get(), std::system_error, [] (const std::system_error& e) {
        return e.code().value() == EPIPE;
    });
    BOOST_REQUIRE_EQUAL(handled, 2);
    BOOST_REQUIRE_EQUAL(accepted, 2);
}

// The client skips an interim 1xx reply and returns the final reply behind it, so nothing is
// left on the connection for the next request to read, and the connection is reused.
SEASTAR_THREAD_TEST_CASE(test_client_reuses_connection_after_interim_reply) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {
        "HTTP/1.1 103 Early Hints\r\nHost: localhost\r\n\r\n" + make_reply("200 OK", 0),
        make_reply("200 OK", 0)});

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    for (int i = 0; i < 2; ++i) {
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }, http::reply::status_type::ok).get();
    }
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 1);
}

// Sends one reply with the given framing field lines and body, whose content is "abcd", then
// a second reply. Valid framing delivers the content and keeps the connection; invalid
// framing fails the request as a malformed reply and closes the connection (RFC 9112 6.3).
static void check_reply_framing(sstring status, sstring framing_lines, sstring body, bool valid) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {
        format("HTTP/1.1 {}\r\nHost: localhost\r\n{}\r\n{}", status, framing_lines, body),
        make_reply("200 OK", 0)});

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    // Misread framing waits for bytes that never come; the deadline turns that into a failure.
    abort_on_expiry<lowres_clock> deadline(lowres_clock::now() + std::chrono::seconds(5));
    auto first = cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&& in) {
        if (rep._status != http::reply::status_type::ok) {
            return make_ready_future<>();
        }
        return do_with(std::move(in), [] (auto& in) {
            return util::read_entire_stream_contiguous(in).then([] (sstring body) {
                BOOST_REQUIRE_EQUAL(body, "abcd");
            });
        });
    }, std::nullopt, &deadline.abort_source());
    if (valid) {
        first.get();
    } else {
        BOOST_REQUIRE_THROW(first.get(), httpd::response_parsing_exception);
    }
    cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
        BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
        return make_ready_future<>();
    }).get();
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), valid ? 1 : 2);
}

SEASTAR_THREAD_TEST_CASE(test_client_accepts_valid_content_length) {
    check_reply_framing("200 OK", "Content-Length: 4\r\n", "abcd", true);
    // Repeated field lines are joined into a list, valid when all values are equal.
    check_reply_framing("200 OK", "Content-Length: 4\r\nContent-Length: 4\r\n", "abcd", true);
    check_reply_framing("200 OK", "Content-Length: 4 ,\t04, ,\r\n", "abcd", true);
}

SEASTAR_THREAD_TEST_CASE(test_client_rejects_invalid_content_length) {
    for (auto lines : {"Content-Length: 4x\r\n", "Content-Length: 4\r\nContent-Length: 5\r\n", "Content-Length: 4 4\r\n",
            "Content-Length: +4\r\n", "Content-Length: -4\r\n", "Content-Length:\r\n", "Content-Length: ,\r\n",
            "Content-Length: 99999999999999999999999\r\n"}) {
        BOOST_TEST_MESSAGE(lines);
        check_reply_framing("200 OK", lines, "abcd", false);
    }
}

// The body is chunked-framed when chunked is the final transfer coding (RFC 9112 6.3);
// codings before it are left for the handler.
SEASTAR_THREAD_TEST_CASE(test_client_reads_chunked_framed_reply_body) {
    for (auto coding : {"chunked", "Chunked", "chunked ,", "gzip, chunked"}) {
        BOOST_TEST_MESSAGE(coding);
        check_reply_framing("200 OK", format("Transfer-Encoding: {}\r\n", coding), "4\r\nabcd\r\n0\r\n\r\n", true);
    }
}

// A 204 has no body whatever its Content-Length says (RFC 9112 6.3), so a value that would
// be invalid elsewhere neither fails the reply nor costs the connection.
SEASTAR_THREAD_TEST_CASE(test_client_ignores_content_length_of_bodiless_reply) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {"HTTP/1.1 204 No Content\r\nHost: localhost\r\nContent-Length: 4x\r\n\r\n", make_reply("200 OK", 0)});

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    for (auto status : {http::reply::status_type::no_content, http::reply::status_type::ok}) {
        cln.make_request(http::request::make("GET", "test", "/test"), [status] (const http::reply& rep, input_stream<char>&&) {
            BOOST_REQUIRE_EQUAL(rep._status, status);
            return make_ready_future<>();
        }).get();
    }
    BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 1);
}

// An abort that comes while the retry strategy decides ends the request with the abort,
// and the request is not sent again.
SEASTAR_THREAD_TEST_CASE(test_client_no_retry_after_abort_during_should_retry) {
    class aborting_retry_strategy final : public http::retry_strategy {
        abort_source& _as;
    public:
        explicit aborting_retry_strategy(abort_source& as) : _as(as) {}
        future<bool> should_retry(std::exception_ptr, unsigned) const override {
            _as.request_abort();
            return make_ready_future<bool>(true);
        }
    };

    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    auto server = serve_replies(ss, {make_reply("503 Service Unavailable", 0), make_reply("200 OK", 0)});

    abort_source as;
    aborting_retry_strategy strategy(as);
    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        cln.close().get();
        ss.abort_accept();
        server.get();
    });
    unsigned handled = 0;
    BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [&handled] (const http::reply& rep, input_stream<char>&&) {
        ++handled;
        if (rep._status != http::reply::status_type::ok) {
            return make_exception_future<>(std::runtime_error("refused"));
        }
        return make_ready_future<>();
    }, strategy, std::nullopt, &as).get(), abort_requested_exception);
    BOOST_REQUIRE_EQUAL(handled, 1);
}

// A pooled connection the server closes leaves the pool by itself, so the next request
// dials instead of failing on it.
SEASTAR_TEST_CASE(test_client_drops_pooled_connection_closed_by_server) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        // The first connection is closed only once it is in the pool, not while in use.
        promise<> pooled;
        auto reply_once = [] (accept_result ar, future<> close_when) {
            return seastar::async([sk = std::move(ar.connection), close_when = std::move(close_when)] () mutable {
                input_stream<char> in = sk.input();
                output_stream<char> out = sk.output();
                read_simple_http_request(in);
                out.write(make_reply("200 OK", 0)).get();
                out.flush().get();
                close_when.get();
                out.close().get();
            });
        };
        future<> server = ss.accept().then([&pooled, reply_once] (accept_result ar) {
            return reply_once(std::move(ar), pooled.get_future());
        }).then([&ss, reply_once] {
            return ss.accept().then([reply_once] (accept_result ar) {
                return reply_once(std::move(ar), make_ready_future<>());
            });
        });

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        bool released = false;
        auto release = [&pooled, &released] {
            if (!released) {
                released = true;
                pooled.set_value();
            }
        };
        auto stop = defer([&] () noexcept {
            release();
            cln.close().get();
            ss.abort_accept();
            server.handle_exception([] (auto) {}).get();
        });
        auto send_request = [&cln] {
            cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply& rep, input_stream<char>&&) {
                BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::ok);
                return make_ready_future<>();
            }).get();
        };
        send_request();
        BOOST_REQUIRE_EQUAL(cln.idle_connections_nr(), 1);
        release();
        for (int i = 0; i < 200 && cln.idle_connections_nr() != 0; i++) {
            seastar::sleep(std::chrono::milliseconds(10)).get();
        }
        BOOST_REQUIRE_EQUAL(cln.idle_connections_nr(), 0);
        send_request();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);
    });
}

// A connection the server shuts down while a request is still using it is closed when the
// request ends, not put into the pool, where dropping its last reference would destroy it
// without closing it. The server sees the client close its side.
SEASTAR_THREAD_TEST_CASE(test_client_closes_connection_shut_down_while_in_use) {
    loopback_connection_factory lcf(1);
    auto ss = lcf.get_server_socket();
    promise<> server_closed;
    promise<> client_closed;
    // Set while the server waits for the client to close, so teardown can stop that wait.
    connected_socket* waiting = nullptr;
    auto server = ss.accept().then([&server_closed, &client_closed, &waiting] (accept_result ar) {
        return seastar::async([sk = std::move(ar.connection), &server_closed, &client_closed, &waiting] () mutable {
            input_stream<char> in = sk.input();
            output_stream<char> out = sk.output();
            read_simple_http_request(in);
            out.write(make_reply("200 OK", 0)).get();
            out.flush().get();
            out.close().get();
            server_closed.set_value();
            waiting = &sk;
            auto stop_waiting = defer([&waiting] () noexcept { waiting = nullptr; });
            while (!in.read().get().empty()) {
            }
            client_closed.set_value();
        });
    });

    auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
    auto stop = defer([&] () noexcept {
        if (waiting) {
            waiting->shutdown_input();
        }
        cln.close().get();
        ss.abort_accept();
        server.handle_exception([] (auto) {}).get();
    });
    auto deadline = lowres_clock::now() + std::chrono::seconds(10);
    with_timeout(deadline, cln.make_request(http::request::make("GET", "test", "/test"), [&server_closed] (const http::reply& rep, input_stream<char>&&) {
        // Finish only once the shutdown has reached the client.
        return server_closed.get_future().then([] {
            return seastar::sleep(std::chrono::milliseconds(10));
        });
    })).get();
    BOOST_REQUIRE_EQUAL(cln.idle_connections_nr(), 0);
    with_timeout(deadline, client_closed.get_future()).get();
}

// A handler that failed with more body unread than is worth draining leaves the
// connection mid-reply, so it cannot be reused.
SEASTAR_TEST_CASE(test_client_drops_connection_after_handler_error_mid_body) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        auto ss = lcf.get_server_socket();
        auto server = serve_replies(ss, {make_reply("200 OK", 256 * 1024), make_reply("200 OK", 0)});

        auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
        auto stop = defer([&] () noexcept {
            cln.close().get();
            ss.abort_accept();
            server.get();
        });
        BOOST_REQUIRE_THROW(cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            return make_exception_future<>(std::runtime_error("gave up"));
        }).get(), std::runtime_error);
        cln.make_request(http::request::make("GET", "test", "/test"), [] (const http::reply&, input_stream<char>&&) {
            return make_ready_future<>();
        }).get();
        BOOST_REQUIRE_EQUAL(cln.total_new_connections_nr(), 2);
    });
}

#if SEASTAR_API_LEVEL >= 9
// Counts what reaches it, as the connection under a body stream.
class counting_sink final : public data_sink_impl {
    size_t& _bytes;
public:
    explicit counting_sink(size_t& bytes) : _bytes(bytes) {}
    future<> put(std::span<temporary_buffer<char>> bufs) override {
        for (auto& b : bufs) {
            _bytes += b.size();
        }
        return make_ready_future<>();
    }
    future<> close() override { return make_ready_future<>(); }
};

// Once its stop flag is set, a body stream passes nothing more on to the connection: the write that would fails.
SEASTAR_THREAD_TEST_CASE(test_body_stream_stops) {
    for (bool chunked : {true, false}) {
        size_t sent = 0;
        output_stream<char> conn(data_sink(std::make_unique<counting_sink>(sent)), 1024);
        bool stop = false;
        size_t bytes_written = 0;
        auto body = chunked ? http::internal::make_http_chunked_output_stream(conn, &stop)
                : http::internal::make_http_content_length_output_stream(conn, 1024 * 1024, bytes_written, &stop);
        // More than the body stream buffers, so that it passes the writes on.
        auto piece = sstring(64 * 1024, 'x');
        body.write(piece).get();
        body.flush().get();
        conn.flush().get();
        auto before = sent;
        BOOST_REQUIRE_GE(before, piece.size());
        stop = true;
        BOOST_REQUIRE_THROW(body.write(piece).get(), http::internal::body_stopped_error);
        conn.flush().get();
        BOOST_REQUIRE_EQUAL(sent, before);
        body.close().handle_exception([] (std::exception_ptr) {}).get();
        conn.close().get();
        // Nor does closing the stopped stream send anything.
        BOOST_REQUIRE_EQUAL(sent, before);
    }
}

// Counts what reaches it, as the connection under a body stream, once `released` resolves.
class gated_sink final : public data_sink_impl {
    size_t& _bytes;
    shared_future<> _released;
public:
    gated_sink(size_t& bytes, shared_future<> released) : _bytes(bytes), _released(std::move(released)) {}
    future<> put(std::span<temporary_buffer<char>> bufs) override {
        size_t size = 0;
        for (auto& b : bufs) {
            size += b.size();
        }
        return _released.get_future().then([this, size] {
            _bytes += size;
        });
    }
    future<> close() override { return make_ready_future<>(); }
};

// A chunked body stream stopped while the size of a chunk is being written doesn't send the chunk's data: a
// stopped body ends the connection, so the chunk need not be completed.
SEASTAR_THREAD_TEST_CASE(test_chunked_body_stream_stops_within_a_chunk) {
    size_t sent = 0;
    promise<> release;
    // A buffer smaller than the size of a chunk, so that writing the size waits for the sink.
    output_stream<char> conn(data_sink(std::make_unique<gated_sink>(sent, release.get_future())), 1);
    bool stop = false;
    auto body = http::internal::make_http_chunked_output_stream(conn, &stop);
    // More than the body stream buffers, so that it passes the write on as a chunk.
    auto piece = sstring(64 * 1024, 'x');
    auto written = body.write(piece);
    stop = true;
    release.set_value();
    BOOST_REQUIRE_THROW(written.get(), http::internal::body_stopped_error);
    conn.flush().get();
    // Only the size of the chunk.
    BOOST_REQUIRE_LT(sent, 16u);
    body.close().handle_exception([] (std::exception_ptr) {}).get();
    conn.close().get();
}
#endif

// A write that failed because the connection broke is noted, also when the error of the socket comes nested in
// another, as over TLS. A write that failed for another reason is not.
SEASTAR_THREAD_TEST_CASE(test_body_stream_notes_a_broken_connection) {
    auto nested_reset = [] {
        try {
            try {
                throw std::system_error(ECONNRESET, std::system_category());
            } catch (...) {
                std::throw_with_nested(std::runtime_error("the session failed"));
            }
        } catch (...) {
            return std::current_exception();
        }
        return std::exception_ptr();
    };
    auto broken_after = [] (std::exception_ptr error) {
        bool broken = false;
        http::internal::note_broken_connection(make_exception_future<>(std::move(error)), &broken)
                .handle_exception([] (std::exception_ptr) {}).get();
        return broken;
    };
    BOOST_REQUIRE(broken_after(std::make_exception_ptr(std::system_error(EPIPE, std::system_category()))));
    BOOST_REQUIRE(broken_after(nested_reset()));
    BOOST_REQUIRE(broken_after(std::make_exception_ptr(std::system_error(ECONNRESET, std::generic_category()))));
    BOOST_REQUIRE(!broken_after(std::make_exception_ptr(std::runtime_error("another error"))));
    BOOST_REQUIRE(!broken_after(std::make_exception_ptr(std::system_error(ETIMEDOUT, std::system_category()))));
}

SEASTAR_TEST_CASE(test_100_continue) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        server.set_content_length_limit(11);
        loopback_socket_impl lsi(lcf);
        server.listen(lcf.get_server_socket()).get();
        future<> client = seastar::async([&lsi] {
            connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
            input_stream<char> input(c_socket.input());
            output_stream<char> output(c_socket.output());

            for (auto version : {sstring("1.0"), sstring("1.1")}) {
                for (auto content : {sstring(""), sstring("xxxxxxxxxxx")}) {
                    for (auto expect : {sstring(""), sstring("Expect: 100-continue\r\n"), sstring("Expect: 100-cOnTInUE\r\n")}) {
                        bool need_cont = (version == "1.1" && expect.length());
                        bool body_sent = false;
                        auto content_len = content.empty() ? sstring("") : (sstring("Content-Length: ") + to_sstring(content.length()) + sstring("\r\n"));
                        sstring req = sstring("GET /test HTTP/") + version + sstring("\r\nHost: test\r\nConnection: Keep-Alive\r\n") + content_len + expect + sstring("\r\n");
                        sstring resp;

                        output.write(req).get();
                        output.flush().get();

                        if (!need_cont) {
                            output.write(content).get();
                            output.flush().get();
                            body_sent = true;
                        }

                        while (true) {
                            auto r = input.read().get();
                            BOOST_REQUIRE(!r.empty());
                            resp += sstring(r.get(), r.size());

                            if (need_cont && !body_sent) {
                                if (resp.find("100 Continue") != std::string::npos) {
                                    output.write(content).get();
                                    output.flush().get();
                                    body_sent = true;
                                }
                            }

                            if (resp.ends_with("\"hello\"\r\n0\r\n\r\n")) {
                                break;
                            }
                        }

                        if (need_cont) {
                            BOOST_REQUIRE(body_sent);
                        }
                        BOOST_REQUIRE_NE(resp.find("200 OK"), std::string::npos);
                    }
                }
            }
            output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nContent-Length: 17\r\nExpect: 100-continue\r\n\r\n")).get();
            output.flush().get();
            auto resp = input.read().get();
            BOOST_REQUIRE_EQUAL(std::string(resp.get(), resp.size()).find("100 Continue"), std::string::npos);
            BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("413 Payload Too Large"), std::string::npos);

            input.close().get();
            output.close().get();
        });

        auto handler = new json_test_handler(json::stream_object("hello"));
        server._routes.put(GET, "/test", handler);

        client.get();
        server.stop().get();
    });
}


SEASTAR_TEST_CASE(test_unparsable_request) {
    // Test if a message that cannot be parsed as a http request is being replied with a 400 Bad Request response
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        loopback_socket_impl lsi(lcf);
        server.listen(lcf.get_server_socket()).get();
        future<> client = seastar::async([&lsi] {
            connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
            input_stream<char> input(c_socket.input());
            output_stream<char> output(c_socket.output());

            output.write(sstring("GET /test HTTP/1.1\r\nhello\r\nContent-Length: 17\r\nExpect: 100-continue\r\n\r\n")).get();
            output.flush().get();
            auto resp = input.read().get();
            BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("400 Bad Request"), std::string::npos);
            BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("Can't parse the request"), std::string::npos);

            input.close().get();
            output.close().get();
        });

        auto handler = new json_test_handler(json::stream_object("hello"));
        server._routes.put(GET, "/test", handler);

        client.get();
        server.stop().get();
    });
}

struct echo_handler : public handler_base {
    bool chunked_reply;
    echo_handler(bool chunked_reply_) : handler_base(), chunked_reply(chunked_reply_) {}

    future<std::unique_ptr<http::reply>> do_handle(std::unique_ptr<http::request>& req, std::unique_ptr<http::reply>& rep, sstring& content) {
        for (auto it : req->chunk_extensions) {
            content += it.first;
            if (it.second != "") {
                content += to_sstring("=") + it.second;
            }
        }
        for (auto it : req->trailing_headers) {
            content += it.first;
            if (it.second != "") {
                content += to_sstring(": ") + it.second;
            }
        }
        if (!chunked_reply) {
            rep->write_body("txt", content);
        } else {
            rep->write_body("txt", [ c = content ] (output_stream<char>& out) -> future<> {
                co_await out.write(std::move(c));
            });
        }
        return make_ready_future<std::unique_ptr<http::reply>>(std::move(rep));
    }
};

/*
 * A request handler that responds with the same body that was used in the request using the requests content_stream
 *  */
struct echo_stream_handler : public echo_handler {
    echo_stream_handler(bool chunked_reply = false) : echo_handler(chunked_reply) {}
    future<std::unique_ptr<http::reply>> handle(const sstring& path,
            std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) override {
        return do_with(std::move(req), std::move(rep), sstring(), [this] (std::unique_ptr<http::request>& req, std::unique_ptr<http::reply>& rep, sstring& rep_content) {
            return do_until([&req] { return req->content_stream->eof(); }, [&req, &rep_content] {
                return req->content_stream->read().then([&rep_content] (temporary_buffer<char> tmp) {
                    rep_content += to_sstring(std::move(tmp));
                });
            }).then([&req, &rep, &rep_content, this] {
                return this->do_handle(req, rep, rep_content);
            });
        });
    }
};

/*
 * Same handler as above, but without using streams
 * String content is deprecated, but keep testing it until removed
 *  */
struct echo_string_handler : public echo_handler {
    echo_string_handler(bool chunked_reply = false) : echo_handler(chunked_reply) {}
    future<std::unique_ptr<http::reply>> handle(const sstring& path,
            std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) override {
        return this->do_handle(req, rep, http::internal::deprecated_content(*req));
    }
};

// Check that the HTTP response to the concatenation of req_parts:
//  - contains every string in resp_parts
//  - does not contain any string in absent_parts
// The server uses content streaming mode `stream` and routes /test to `handl`.
// An optional configure_server callback can be used to set server options before accepting.
future<> check_http_reply(std::vector<sstring>&& req_parts, std::vector<std::string>&& resp_parts,
        bool stream, handler_base* handl,
        std::vector<std::string>&& absent_parts = {},
        std::function<void(http_server&)> configure_server = {}) {
    return seastar::async([req_parts = std::move(req_parts), resp_parts = std::move(resp_parts),
            absent_parts = std::move(absent_parts), configure_server = std::move(configure_server),
            stream, handl] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        server.set_content_streaming(stream);
        if (configure_server) {
            configure_server(server);
        }
        loopback_socket_impl lsi(lcf);
        server.listen(lcf.get_server_socket()).get();
        future<> client = seastar::async([req_parts = std::move(req_parts), resp_parts = std::move(resp_parts),
                absent_parts = std::move(absent_parts), &lsi] {
            connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
            input_stream<char> input(c_socket.input());
            output_stream<char> output(c_socket.output());

            for (auto& str : req_parts) {
                output.write(std::move(str)).get();
                output.flush().get();
            }
            auto resp = input.read().get();
            std::string resp_str(resp.get(), resp.size());
            for (auto& str : resp_parts) {
                BOOST_REQUIRE_NE(resp_str.find(str), std::string::npos);
            }
            for (auto& str : absent_parts) {
                BOOST_REQUIRE_EQUAL(resp_str.find(str), std::string::npos);
            }

            input.close().get();
            output.close().get();
        });

        server._routes.put(GET, "/test", handl);

        client.get();
        server.stop().get();
    });
};

future<> head_handler_no_body(bool chunked) {
    return seastar::async([chunked] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        loopback_socket_impl lsi(lcf);
        server.listen(lcf.get_server_socket()).get();

        future<> client = seastar::async([&lsi, chunked] {
            connected_socket c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
            input_stream<char> input(c_socket.input());
            output_stream<char> output(c_socket.output());

            output.write(sstring("HEAD /test HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\nA")).get();
            output.flush().get();
            auto resp = input.read().get();
            auto resp_s = std::string(resp.get(), resp.size());
            fmt::print("resp:[{}]", resp_s);
            BOOST_REQUIRE_NE(resp_s.find("200 OK"), std::string::npos);

            // RFC7231 section 4.3.2
            // The HEAD method is identical to GET except that the server MUST NOT
            // send a message body in the response (i.e., the response terminates at
            // the end of the header section).
            //
            // The server SHOULD send the same header fields in response to a HEAD
            // request as it would have sent if the request had been a GET, except
            // that the payload header fields MAY be omitted

            // Seastar HTTPD doesn't omit header fields ..
            if (chunked) {
                BOOST_REQUIRE_NE(resp_s.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
            } else {
                BOOST_REQUIRE_NE(resp_s.find("Content-Length: 1\r\n"), std::string::npos);
            }

            // ... but does omit the body itself
            BOOST_REQUIRE_EQUAL(resp_s.find("\r\n\r\n"), resp_s.size() - 4);

            input.close().get();
            output.close().get();
        });

        server._routes.put(HEAD, "/test", new echo_string_handler(chunked));

        client.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(head_handler_no_body_content_length) {
    return head_handler_no_body(false);
}

SEASTAR_TEST_CASE(head_handler_no_body_chunked) {
    return head_handler_no_body(true);
}

static future<> test_basic_content(bool streamed, bool chunked_reply) {
    return seastar::async([streamed, chunked_reply] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        if (streamed) {
            server.set_content_streaming(true);
        }
        server.listen(lcf.get_server_socket()).get();
        future<> client = seastar::async([&lcf, chunked_reply] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));

            {
                fmt::print("Simple request test\n");
                auto req = http::request::make("GET", "test", "/test");
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    if (chunked_reply) {
                        // need to drop empty chunk
                        return seastar::async([in = std::move(in)] () mutable {
                            util::skip_entire_stream(in).get();
                        });
                    }
                    return make_ready_future<>();
                }, http::reply::status_type::ok).get();
                // in fact, this case is to make sure that _next_ cases won't collect
                // garbage from the client connection
            }

            {
                fmt::print("Request with body test\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", sstring("12345 78901\t34521345"));
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    BOOST_REQUIRE_EQUAL(resp._status, http::reply::status_type::ok);
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, 20);
                    }
                    return seastar::async([in = std::move(in)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, sstring("12345 78901\t34521345"));
                    });
                }).get();
            }

            {
                fmt::print("Request with content-length body\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", 12, [] (output_stream<char>& out) -> future<> {
                    co_await out.write(sstring("1234567890"));
                    co_await out.write(sstring("AB"));
                });
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, 12);
                    }
                    return seastar::async([in = std::move(in)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, sstring("1234567890AB"));
                    });
                }, http::reply::status_type::ok).get();
            }

            {
                const size_t size = 128*1024;
                fmt::print("Request with {}-kbytes content-length body\n", size >> 10);
                temporary_buffer<char> jumbo(size);
                temporary_buffer<char> jumbo_copy(size);
                for (size_t i = 0; i < size; i++) {
                    jumbo.get_write()[i] = 'a' + i % ('z' - 'a');
                    jumbo_copy.get_write()[i] = jumbo[i];
                }
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", size, [jumbo = std::move(jumbo)] (output_stream<char>& out) -> future<> {
                    co_await out.write(jumbo.get(), jumbo.size());
                });
                cln.make_request(std::move(req), [chunked_reply, size, jumbo_copy = std::move(jumbo_copy)] (const http::reply& resp, input_stream<char>&& in) mutable {
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, size);
                    }
                    return seastar::async([in = std::move(in), jumbo_copy = std::move(jumbo_copy)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, to_sstring(std::move(jumbo_copy)));
                    });
                }, http::reply::status_type::ok).get();
            }

            {
                fmt::print("Request whose content-length body is written via a temporary_buffer\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", 5, [] (output_stream<char>& out) -> future<> {
                    const char* msg = "hello";
                    co_await out.write(seastar::temporary_buffer<char>{msg, 5});
                });
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    BOOST_REQUIRE_EQUAL(resp._status, http::reply::status_type::ok);
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, 5);
                    }
                    return seastar::async([in = std::move(in)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, sstring("hello"));
                    });
                }).get();
            }

            {
                fmt::print("Request with chunked body\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", [] (output_stream<char>& out) -> future<> {
                    co_await out.write(sstring("req"));
                    co_await out.write(sstring("1234\r\n7890"));
                });
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    BOOST_REQUIRE_EQUAL(resp._status, http::reply::status_type::ok);
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, 13);
                    }
                    return seastar::async([in = std::move(in)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, sstring("req1234\r\n7890"));
                    });
                }).get();
            }

            {
                fmt::print("Request with expect-continue\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", sstring("foobar"));
                req.set_expects_continue();
                cln.make_request(std::move(req), [&] (const http::reply& resp, input_stream<char>&& in) {
                    BOOST_REQUIRE_EQUAL(resp._status, http::reply::status_type::ok);
                    if (!chunked_reply) {
                        BOOST_REQUIRE_EQUAL(resp.content_length, 6);
                    }
                    return seastar::async([in = std::move(in)] () mutable {
                        sstring body = util::read_entire_stream_contiguous(in).get();
                        BOOST_REQUIRE_EQUAL(body, sstring("foobar"));
                    });
                }).get();
            }

            {
                fmt::print("Request with incomplete content-length body\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", 12, [] (output_stream<char>& out) -> future<> {
                    co_await out.write(sstring("1234567890A"));
                });
                BOOST_REQUIRE_THROW(cln.make_request(std::move(req), [] (const auto& resp, auto&& in) {
                    BOOST_REQUIRE(false); // should throw before handling response
                    return make_ready_future<>();
                }).get(), std::runtime_error);
            }

            {
                bool callback_completed = false;
                fmt::print("Request with too large content-length body\n");
                auto req = http::request::make("GET", "test", "/test");
                req.write_body("txt", 12, [&callback_completed] (output_stream<char>&& out) {
                    return seastar::async([out = std::move(out), &callback_completed] () mutable {
                        out.write(sstring("1234567890ABC")).get();
                        out.flush().get();
                        out.close().get();
                        callback_completed = true;
                    });
                });
                BOOST_REQUIRE_NE(callback_completed, true); // should throw early
                BOOST_REQUIRE_THROW(cln.make_request(std::move(req), [] (const auto& resp, auto&& in) {
                    BOOST_REQUIRE(false); // should throw before handling response
                    return make_ready_future<>();
                }).get(), std::runtime_error);
            }

            cln.close().get();
        });

        handler_base* handler;
        if (streamed) {
            handler = new echo_stream_handler(chunked_reply);
        } else {
            handler = new echo_string_handler(chunked_reply);
        }
        server._routes.put(GET, "/test", handler);

        client.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_string_content) {
    return test_basic_content(false, false);
}

SEASTAR_TEST_CASE(test_string_content_chunked) {
    return test_basic_content(false, true);
}

SEASTAR_TEST_CASE(test_stream_content) {
    return test_basic_content(true, false);
}

SEASTAR_TEST_CASE(test_stream_content_chunked) {
    return test_basic_content(true, true);
}

SEASTAR_TEST_CASE(test_not_implemented_encoding) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
        "a\r\n1234567890\r\n",
        "a\r\n1234521345\r\n",
        "0\r\n\r\n"
    }, {"501 Not Implemented", "Encodings other than \"chunked\" are not implemented (received encoding: \"gzip, chunked\")"}, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_full_chunk_format) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n",
        "a;abc-def;hello=world;aaaa\r\n1234567890\r\n",
        "a;a0-!#$%&'*+.^_`|~=\"quoted string obstext\x80\x81\xff quoted_pair: \\a\"\r\n1234521345\r\n",
        "0\r\na:b\r\n~|`_^.+*'&%$#!-0a:  ~!@#$%^&*()_+\x80\x81\xff\r\n  obs fold  \r\n\r\n"
    }, {"12345678901234521345", "abc-def", "hello=world", "aaaa", "a0-!#$%&'*+.^_`|~=quoted string obstext\x80\x81\xff quoted_pair: a",
        "a: b", "~|`_^.+*'&%$#!-0a: ~!@#$%^&*()_+\x80\x81\xff obs fold"
    }, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_chunk_extension_parser_fail) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n",
        "7; \r\nnoparse\r\n",
        "0\r\n\r\n"
    }, {"400 Bad Request", "Can't parse chunk size and extensions"}, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_trailer_part_parser_fail) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n",
        "8\r\nparsable\r\n",
        "0\r\ngood:header\r\nbad=header\r\n\r\n"
    }, {"400 Bad Request", "Can't parse chunked request trailer"}, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_too_long_chunk) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n",
        "a\r\n1234567890\r\n",
        "a\r\n1234521345X\r\n",
        "0\r\n\r\n"
    }, {"400 Bad Request", "The actual chunk length exceeds the specified length"}, true, new echo_stream_handler());
}

SEASTAR_TEST_CASE(test_bad_chunk_length) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n",
        "a\r\n1234567890\r\n",
        "aX\r\n1234521345\r\n",
        "0\r\n\r\n"
    }, {"400 Bad Request", "Can't parse chunk size and extensions"}, true, new echo_stream_handler());
}

SEASTAR_TEST_CASE(test_conflicting_transfer_encoding_and_content_length) {
    return check_http_reply({
        "POST /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n",
        "5\r\nhello\r\n",
        "0\r\n\r\n"
    }, {"400 Bad Request", "Connection: close", "Conflicting Transfer-Encoding and Content-Length headers"}, false, new echo_string_handler()).then([] {
        return check_http_reply({
            "POST /test HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n",
            "5\r\nhello\r\n",
            "0\r\n\r\n"
        }, {"400 Bad Request", "Connection: close", "Conflicting Transfer-Encoding and Content-Length headers"}, true, new echo_stream_handler());
    }).then([] {
        // Also test case-insensitivity of header names
        return check_http_reply({
            "POST /test HTTP/1.1\r\nHost: test\r\ntransfer-encoding: chunked\r\ncontent-length: 1\r\n\r\n",
            "5\r\nhello\r\n",
            "0\r\n\r\n"
        }, {"400 Bad Request", "Connection: close", "Conflicting Transfer-Encoding and Content-Length headers"}, false, new echo_string_handler());
    });
}

SEASTAR_TEST_CASE(test_close_response) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
    }, {"200 OK", "Connection: close"}, true, new echo_stream_handler()).then([] {
        return check_http_reply({
            "/test\r\n\r\n"
        }, {"400 Bad Request", "Connection: close", "Can't parse the request"}, false, new echo_string_handler());
    });
}

SEASTAR_TEST_CASE(test_server_header_default) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\n\r\n"
    }, {"Server: Seastar httpd"}, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_server_header_custom) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\n\r\n"
    }, {"Server: MyApp"}, false, new echo_string_handler(), {}, [] (http_server& s) {
        s.set_server_header("MyApp");
    });
}

SEASTAR_TEST_CASE(test_server_header_empty) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\n\r\n"
    }, {}, false, new echo_string_handler(), {"Server:"}, [] (http_server& s) {
        s.set_server_header(std::nullopt);
    });
}

SEASTAR_TEST_CASE(test_date_header_default) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\n\r\n"
    }, {"Date:"}, false, new echo_string_handler());
}

SEASTAR_TEST_CASE(test_date_header_disabled) {
    return check_http_reply({
        "GET /test HTTP/1.1\r\nHost: test\r\n\r\n"
    }, {}, false, new echo_string_handler(), {"Date:"}, [] (http_server& s) {
        // Exercise double-enable (timer already armed from constructor)
        s.set_generate_date_header(true);
        s.set_generate_date_header(true);
        // Disable, then re-disable
        s.set_generate_date_header(false);
        s.set_generate_date_header(false);
    });
}

SEASTAR_TEST_CASE(case_insensitive_header) {
    std::unique_ptr<seastar::http::request> req = std::make_unique<seastar::http::request>();
    req->_headers["conTEnt-LengtH"] = "17";
    BOOST_REQUIRE_EQUAL(req->get_header("content-length"), "17");
    BOOST_REQUIRE_EQUAL(req->get_header("Content-Length"), "17");
    BOOST_REQUIRE_EQUAL(req->get_header("cOnTeNT-lEnGTh"), "17");
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(broken_reply) {
    http_response_parser parser;
    parser.init();
    char r101[] = "Lorem ipsum dolor sit amet, consectetur adipiscing elit.";

    parser.parse(r101, r101 + sizeof(r101), r101 + sizeof(r101));
    BOOST_REQUIRE_EQUAL(parser.failed(), true);
    BOOST_REQUIRE_EQUAL(parser.error_message().starts_with("Parsing error at offset 0: encountered \"Lorem ipsum dolor sit amet, cons\""), true);

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(case_insensitive_header_reply) {
    http_response_parser parser;
    parser.init();
    char r101[] = "HTTP/1.1 200 OK\r\ncontent-length: 17\r\ncontent-type: application/json\r\n\r\n{\"Hello\":\"World\"}";

    parser.parse(r101, r101 + sizeof(r101), r101 + sizeof(r101));
    auto response = parser.get_parsed_response();
    std::unique_ptr<seastar::http::reply> rep = std::make_unique<seastar::http::reply>(std::move(*response));
    BOOST_REQUIRE_EQUAL(rep->get_header("content-length"), "17");
    BOOST_REQUIRE_EQUAL(rep->get_header("Content-Length"), "17");
    BOOST_REQUIRE_EQUAL(rep->get_header("cOnTeNT-lEnGTh"), "17");

    return make_ready_future<>();
}

SEASTAR_THREAD_TEST_CASE(multiple_connections) {
    loopback_connection_factory lcf = loopback_connection_factory::with_pending_capacity(this_smp_shard_count() + 1, 1);
    http_server server("test");
    server.listen(lcf.get_server_socket()).get();
    socket_address addr{ipv4_addr()};

    std::vector<connected_socket> socks;
    // Make sure one shard has two connections pending.
    for (unsigned i = 0; i <= this_smp_shard_count(); ++i) {
        socks.push_back(loopback_socket_impl(lcf).connect(addr, addr).get());
    }

    server.stop().get();
    lcf.destroy_all_shards().get();
}

SEASTAR_TEST_CASE(http_parse_response_status) {
    http_response_parser parser;
    parser.init();
    char r101[] = "HTTP/1.1 101 Switching Protocols\r\n\r\n";
    char r200[] = "HTTP/1.1 200 OK\r\nHost: localhost\r\nhello\r\n";

    parser.parse(r101, r101 + sizeof(r101), r101 + sizeof(r101));
    auto response = parser.get_parsed_response();
    BOOST_REQUIRE_EQUAL(response->_status, http::reply::status_type::switching_protocols);

    parser.init();
    parser.parse(r200, r200 + sizeof(r200), r200 + sizeof(r200));
    response = parser.get_parsed_response();
    BOOST_REQUIRE_EQUAL(response->_status, http::reply::status_type::ok);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(http_parse_response_small_json) {
    http_response_parser parser;
    parser.init();
    char r101[] = "HTTP/1.1 200 OK\r\ndate: Thu, 25 May 2023 16:13:59 GMT\r\nserver: uvicorn\r\ncontent-length: 17\r\ncontent-type: application/json\r\n\r\n{\"Hello\":\"World\"}";

    parser.parse(r101, r101 + sizeof(r101), r101 + sizeof(r101));
    auto resp = parser.get_parsed_response();
    BOOST_REQUIRE_EQUAL((int)resp->_status, 200);
    BOOST_REQUIRE_EQUAL(resp->get_header("Content-Length"), "17");
    BOOST_REQUIRE_EQUAL(resp->get_header("Content-Type"), "application/json");
    BOOST_REQUIRE_EQUAL(resp->get_header("server"), "uvicorn");
    BOOST_REQUIRE_EQUAL(resp->get_header("date"), "Thu, 25 May 2023 16:13:59 GMT");

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_shared_future) {
// This test is only valid until API level 8
// where json_return_type became non-copyable.
#if SEASTAR_API_LEVEL < 8
    shared_promise<json::json_return_type> p;
    auto fut = p.get_shared_future();

    (void)yield().then([p = std::move(p)] () mutable {
        p.set_value(json::json_void());
    });

    return std::move(fut).discard_result();
#else
    fmt::print("test_shared_future is invalid since API Level 8\n");
    return make_ready_future<>();
#endif
}

SEASTAR_TEST_CASE(test_url_encode_decode) {
    sstring encoded, decoded;
    bool ok;

    sstring all_valid = "~abcdefghijklmnopqrstuvwhyz-ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.";
    encoded = http::internal::url_encode(all_valid);
    ok = http::internal::url_decode(encoded, decoded);
    BOOST_REQUIRE_EQUAL(ok, true);
    BOOST_REQUIRE_EQUAL(decoded, all_valid);
    BOOST_REQUIRE_EQUAL(all_valid, encoded);

    sstring some_invalid = "a?/!@#$%^&*()[]=.\\ \tZ";
    encoded = http::internal::url_encode(some_invalid);
    ok = http::internal::url_decode(encoded, decoded);
    BOOST_REQUIRE_EQUAL(ok, true);
    BOOST_REQUIRE_EQUAL(decoded, some_invalid);
    for (size_t i = 0; i < encoded.length(); i++) {
        if (encoded[i] != '%' && encoded[i] != '+') {
            auto f = std::find(std::begin(all_valid), std::end(all_valid), encoded[i]);
            BOOST_REQUIRE(f != std::end(all_valid));
        }
    }

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_url_param_encode_decode) {
    http::request to_send;
    auto& to_send_query_parameters = deprecated_query_parameters(to_send);
    to_send._url = "/foo/bar";
    to_send_query_parameters["a"] = "a+a*a";
    to_send_query_parameters["b"] = "b/b\%b";
    to_send_query_parameters["c"] = "";

    http::request to_recv;
    to_recv._url = to_send.format_url();
    sstring url = to_recv.parse_query_param();

    BOOST_REQUIRE_EQUAL(url, to_send._url);
    const auto& to_recv_query_parameters = deprecated_query_parameters(to_recv);
    BOOST_REQUIRE_EQUAL(to_recv_query_parameters.size(), to_send_query_parameters.size());
    for (const auto& p : to_send_query_parameters) {
        auto it = to_recv_query_parameters.find(p.first);
        BOOST_REQUIRE(it != to_recv_query_parameters.end());
        BOOST_REQUIRE_EQUAL(it->second, p.second);
    }

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_url_param_encode_decode_multiple) {
    http::request to_send;
    to_send._url = "/foo/bar";

    to_send.set_query_param("a", {"a+a*a", "a/a\%a", "", "", "a a", "lasta"})
        .set_query_param("b", {"b/b\%b", "", "lastb"});

    http::request to_recv;
    to_recv._url = to_send.format_url();
    sstring url = to_recv.parse_query_param();
    BOOST_REQUIRE_EQUAL(url, to_send._url);
    const auto& to_send_a = to_send.get_query_param_array("a");
    const auto& to_recv_a = to_recv.get_query_param_array("a");
    BOOST_REQUIRE(to_send_a == to_recv_a);
    const auto& to_send_b = to_send.get_query_param_array("b");
    const auto& to_recv_b = to_recv.get_query_param_array("b");
    BOOST_REQUIRE(to_send_b == to_recv_b);

    BOOST_REQUIRE_EQUAL(to_recv.get_query_param("a"), to_send.get_query_param("a"));
    BOOST_REQUIRE_EQUAL(to_recv.get_query_param("b"), to_send.get_query_param("b"));
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_url_param_empty) {
    sstring test_url = "/foo/bar?key=v&key=&key&key2&key";
    http::request req;
    req._url = test_url;
    req.parse_query_param();
    const auto& query_params = deprecated_query_parameters(req);
    BOOST_REQUIRE_EQUAL(query_params.size(), 2);
    BOOST_REQUIRE(query_params.at("key").empty());
    BOOST_REQUIRE(query_params.at("key2").empty());

    std::vector<sstring> expected_key = {"v", "", "", ""};
    const auto& actual_key = req.get_query_param_array("key");
    BOOST_REQUIRE(actual_key == expected_key);

    std::vector<sstring> expected_key2 = {""};
    const auto& actual_key2 = req.get_query_param_array("key2");
    BOOST_REQUIRE(actual_key2 == expected_key2);

    BOOST_REQUIRE_EQUAL(req.get_query_param("key"), "");
    BOOST_REQUIRE_EQUAL(req.get_query_param("key2"), "");

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_url_params_get_set) {
    http::request req;
    req._url = "/foo/bar";
    http::request::query_parameters_type params = {
        {"a", {"a+a*a", "a/a%a", "a a", "lasta"}},
        {"b", {"b/b%b", "lastb"}}
    };

    req.set_query_params(params);

    const auto& req_params = req.get_query_params();
    for (const auto&[key, values] : params) {
        auto it = req_params.find(key);
        BOOST_REQUIRE(it != req_params.end());
        BOOST_REQUIRE(it->second == values);
    }

    BOOST_REQUIRE_EQUAL(req.get_query_param("a"), "lasta");
    BOOST_REQUIRE_EQUAL(req.get_query_param("b"), "lastb");

    req.set_query_param("a", "new_a");
    BOOST_REQUIRE_EQUAL(req.get_query_param("a"), "new_a");

    req.set_query_param("c", "c/c\%c");
    BOOST_REQUIRE_EQUAL(req.get_query_param("c"), "c/c%c");

    std::vector<sstring> d_params = {"d/d%d", "lastd"};
    req.set_query_param("d", d_params);
    BOOST_REQUIRE_EQUAL(req.get_query_param("d"), "lastd");
    const auto& d_values = req.get_query_param_array("d");
    BOOST_REQUIRE(d_values == d_params);

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_unexpected_exception_format) {
    try {
        throw httpd::unexpected_status_error(http::reply::status_type::see_other);
    } catch (const std::exception& ex) {
        BOOST_REQUIRE_EQUAL(sstring(ex.what()), format("{}", http::reply::status_type::see_other));
    }
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_redirect_exception) {
    return seastar::async([] {
        class perm_handle : public httpd::handler_base {
        public:
            virtual future<std::unique_ptr<http::reply> > handle(const sstring& path,
                    std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) {
                return make_exception_future<std::unique_ptr<http::reply>>(httpd::redirect_exception("/perm_loc"));
            }
        };

        class temp_handle : public httpd::handler_base {
        public:
            virtual future<std::unique_ptr<http::reply> > handle(const sstring& path,
                    std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) {
                return make_exception_future<std::unique_ptr<http::reply>>(httpd::redirect_exception("/temp_loc",
                        http::reply::status_type::moved_temporarily));
            }
        };

        loopback_connection_factory lcf(1);
        http_server server("test");
        server.listen(lcf.get_server_socket()).get();

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));

            auto test = [&](sstring path, sstring expected_dest, http::reply::status_type expected_status) {
                auto req = http::request::make("GET", "test", path);
                std::optional<http::reply::status_type> status;
                sstring location;
                cln.make_request(std::move(req), [&] (const http::reply& rep, input_stream<char>&& in) {
                    status = rep._status;
                    location = rep.get_header("Location");
                    return make_ready_future<>();
                }).get();
                BOOST_REQUIRE(status.has_value());
                BOOST_REQUIRE_EQUAL(status.value(), expected_status);
                BOOST_REQUIRE_EQUAL(location, expected_dest);
            };

            test("/perm", "/perm_loc", http::reply::status_type::moved_permanently);
            test("/temp", "/temp_loc", http::reply::status_type::moved_temporarily);

            cln.close().get();
        });

        server._routes.put(GET, "/perm", new perm_handle());
        server._routes.put(GET, "/temp", new temp_handle());
        client.get();
        server.stop().get();
    });
}

BOOST_AUTO_TEST_CASE(test_redirect_exception_to_reply) {
    // Basic redirect: Location header and status set correctly
    httpd::redirect_exception e("/new-loc");
    auto rep = e.to_reply();
    BOOST_REQUIRE_EQUAL(rep.get_header("Location"), "/new-loc");
    BOOST_REQUIRE_EQUAL(rep._status, http::reply::status_type::moved_permanently);

    // Extra headers are included in the reply
    httpd::redirect_exception e2("/other", http::reply::status_type::moved_temporarily,
            {{"Retry-After", "120"}, {"X-Custom", "val"}});
    auto rep2 = e2.to_reply();
    BOOST_REQUIRE_EQUAL(rep2.get_header("Location"), "/other");
    BOOST_REQUIRE_EQUAL(rep2.get_header("Retry-After"), "120");
    BOOST_REQUIRE_EQUAL(rep2.get_header("X-Custom"), "val");
    BOOST_REQUIRE_EQUAL(rep2._status, http::reply::status_type::moved_temporarily);
}

SEASTAR_TEST_CASE(test_redirect_exception_sync_throw) {
    // Verify that a handler which throws redirect_exception synchronously
    // (i.e. before returning a future) is handled correctly by routes::handle().
    // This exercises the catch(redirect_exception) block added alongside to_reply().
    return seastar::async([] {
        class sync_redirect_handle : public httpd::handler_base {
        public:
            virtual future<std::unique_ptr<http::reply>> handle(const sstring& path,
                    std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) {
                throw httpd::redirect_exception("/sync_dest", http::reply::status_type::moved_temporarily,
                        {{"Retry-After", "30"}});
            }
        };

        loopback_connection_factory lcf(1);
        http_server server("test");
        server.listen(lcf.get_server_socket()).get();

        future<> client = seastar::async([&lcf] {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf));
            auto req = http::request::make("GET", "test", "/sync");
            std::optional<http::reply::status_type> status;
            sstring location;
            sstring retry_after;
            cln.make_request(std::move(req), [&](const http::reply& rep, input_stream<char>&& in) {
                status = rep._status;
                location = rep.get_header("Location");
                retry_after = rep.get_header("Retry-After");
                return make_ready_future<>();
            }).get();
            BOOST_REQUIRE(status.has_value());
            BOOST_REQUIRE_EQUAL(status.value(), http::reply::status_type::moved_temporarily);
            BOOST_REQUIRE_EQUAL(location, "/sync_dest");
            BOOST_REQUIRE_EQUAL(retry_after, "30");
            cln.close().get();
        });

        server._routes.put(GET, "/sync", new sync_redirect_handle());
        client.get();
        server.stop().get();
    });
}

BOOST_AUTO_TEST_CASE(test_path_decode_unchanged) {
    auto unchanged_chars = seastar::sstring{
      "~abcdefghijklmnopqrstuvwhyz-ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.+"};
    auto result = seastar::sstring{};
    auto success = http::internal::path_decode(unchanged_chars, result);

    BOOST_REQUIRE(success);
    BOOST_REQUIRE_EQUAL(result, unchanged_chars);
}

BOOST_AUTO_TEST_CASE(test_path_decode_changed) {
    auto changed_chars = seastar::sstring{"%20"};
    auto result = seastar::sstring{};
    auto success = http::internal::path_decode(changed_chars, result);

    BOOST_REQUIRE(success);

    auto expected_chars = seastar::sstring{" "};
    BOOST_REQUIRE_EQUAL(result, expected_chars);
}

namespace seastar::http {
std::ostream& boost_test_print_type(std::ostream& os, reply::status_class sc) {
    constexpr std::string_view status_strings[] {
        "1xx: Informational",
        "2xx: Success",
        "3xx: Redirection",
        "4xx: Client Error",
        "5xx: Server Error",
        "Unclassified"
    };
    auto status = static_cast<std::underlying_type_t<reply::status_class>>(sc) - 1u;
    if (status < std::size(status_strings)) {
        return os << status_strings[status];
    }
    return os << "Unclassified";
}
} // namespace seastar::http

BOOST_AUTO_TEST_CASE(test_http_status_classification) {
    size_t informational = 0;
    size_t success = 0;
    size_t redirection = 0;
    size_t client_error = 0;
    size_t server_error = 0;
    size_t unclassified = 0;
    for (auto i = -100; i < 700; ++i) {
        auto classification = http::reply::classify_status(static_cast<http::reply::status_type>(i));
        if (i >= 100 && i < 200) {
            ++informational;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::informational);
        } else if (i >= 200 && i < 300) {
            ++success;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::success);
        } else if (i >= 300 && i < 400) {
            ++redirection;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::redirection);
        } else if (i >= 400 && i < 500) {
            ++client_error;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::client_error);
        } else if (i >= 500 && i < 600) {
            ++server_error;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::server_error);
        } else {
            ++unclassified;
            BOOST_REQUIRE_EQUAL(classification, http::reply::status_class::unclassified);
        }
    }
    BOOST_REQUIRE_EQUAL(informational, 100);
    BOOST_REQUIRE_EQUAL(success, 100);
    BOOST_REQUIRE_EQUAL(redirection, 100);
    BOOST_REQUIRE_EQUAL(client_error, 100);
    BOOST_REQUIRE_EQUAL(server_error, 100);
    BOOST_REQUIRE_EQUAL(unclassified, 300);
}

// #2661. Check that trying a http connection with a wire error
// can be handled.
SEASTAR_THREAD_TEST_CASE(test_http_with_broken_wire) {
    tls::credentials_builder b;
    auto creds = b.build_certificate_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto server = seastar::listen(::make_ipv4_address( {0x7f000001, 0}), opts);
    auto addr = server.local_address();

    http::client c(addr, creds);
    http::request req;
    req._version = "1.1";
    req.write_body("html", std::string(5134, 'a'));

    auto sa = server.accept();
    auto f = c.make_request(std::move(req), [](const http::reply&, input_stream<char>&& body) -> future<> {
        // don't care
        co_return;
    });

    auto s = sa.get();

    s.connection.input().close().get();
    s.connection.output().close().get();

    BOOST_CHECK_THROW(f.get(), std::system_error);

    c.close().get();
}

future<> test_client_close_connection(bool chunked) {
    return async([chunked] {
        loopback_connection_factory lcf(1);
        auto make_test_request = [&lcf, chunked]() {
            auto cln = http::client(std::make_unique<loopback_http_factory>(lcf), 1, http::client::retry_requests::no);
            size_t content_length = 0;
            for (auto _ [[maybe_unused]] : {1, 2}) {
                auto req = http::request::make("GET", "test", "/test");
                auto make_request = cln.make_request(
                    std::move(req),
                    [&content_length, chunked](const http::reply& resp, input_stream<char>&& in) {
                        content_length = chunked ? 128_KiB : resp.content_length;
                        return async([&content_length, in = std::move(in)]() mutable {
                            // just read some bytes and abandon
                            auto buff = in.read().get();
                            BOOST_REQUIRE(buff.size() < content_length);
                            in.close().get();
                        });
                    },
                    http::reply::status_type::ok);
                BOOST_REQUIRE_NO_THROW(make_request.get());
            }
            cln.close().get();
        };

        size_t response_size = 0;
        auto make_response = [&response_size, chunked](accept_result ar) {
            return async([response_size, sk = std::move(ar.connection), chunked]() mutable {
                input_stream<char> in = sk.input();
                read_simple_http_request(in);
                output_stream<char> out = sk.output();
                size_t responses = 0;
                // In the case the leftover data on the socket is smaller than 128KiB we are going to drain it and leave the connection alive, so here we
                // have to loop two times to fulfill two request from the client. On the other hand if the leftover data is larger than 128KiB we are going
                // to close the connection, so we have to loop only once to fulfill one request from the client and make another `accept`
                while (true) {
                    if (responses == 2) {
                        break;
                    }
                    ++responses;
                    try {
                        if (!chunked) {
                            out.write(format("HTTP/1.1 200 OK\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n", response_size)).get();
                            out.flush().get();
                        } else {
                            out.write(format("HTTP/1.1 200 OK\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n{:x}\r\n", response_size)).get();
                            out.flush().get();
                        }
                        out.write(sstring(response_size / 2, 'a')).get();
                        out.flush().get();

                        out.write(sstring(response_size / 2, 'a')).get();
                        out.flush().get();

                        if (chunked) {
                            out.write(format("\r\n0\r\n\r\n")).get();
                            out.flush().get();
                        }
                    } catch (...) {
                        break;
                    }
                }
                // A keep-alive server keeps the connection until the client closes it. Closing
                // it here would race the client's second request, which reuses the connection.
                try {
                    while (!in.read().get().empty()) {}
                } catch (...) {
                }
                out.close().handle_exception_type([](std::system_error& ex){
                    if (ex.code().value() == EPIPE) {
                        return make_ready_future<>();
                    } else {
                        return make_exception_future<>(ex);
                    }
                }).get();
            });
        };

        for (auto size : {128_KiB, 260_KiB}) {
            response_size = size;
            auto ss = lcf.get_server_socket();
            auto server = ss.accept().then(make_response);
            if (size > 128_KiB || chunked) {
                // In this case the client is going to reset the connection so we have to `accept` again
                server = server.then([&ss, &make_response] { return ss.accept().then(make_response); });
            }
            auto client = async([&make_test_request] { make_test_request(); });

            when_all(std::move(server), std::move(client)).discard_result().get();
        }
    });
}

SEASTAR_TEST_CASE(test_client_close_connection_content_length) {
    return test_client_close_connection(false);
}

SEASTAR_TEST_CASE(test_client_close_connection_chunked) {
    return test_client_close_connection(true);
}

SEASTAR_THREAD_TEST_CASE(test_content_length_data_sink) {
    auto do_check = [] (size_t len, sstring value, bool zero_copy) {
        size_t written = 32;
        size_t expected = 0;
        std::stringstream ss;
        sstring expected_ss;
        output_stream<char> data = output_stream<char>(testing::memory_data_sink(ss));
        output_stream<char> out = http::internal::make_http_content_length_output_stream(data, len, written);
        BOOST_CHECK_EQUAL(written, 0);

        unsigned values = 0;
        while (true) {
            expected += value.size();
            if (zero_copy) {
                out.write(temporary_buffer<char>(value.c_str(), value.size())).get();
            } else {
                out.write(value).get();
            }
            auto f = out.flush();
            if (expected > len) {
                BOOST_CHECK_EXCEPTION(f.get(), std::runtime_error, [] (const auto& e) { return sstring(e.what()).starts_with("body content length overflow"); });
                BOOST_CHECK_EQUAL(written, expected - value.size());
                break;
            }

            f.get();
            BOOST_CHECK_EQUAL(written, expected);
            data.flush().get();
            expected_ss += value;
            values++;
        }

        BOOST_CHECK_EQUAL(values, len / value.size());
        BOOST_CHECK_EQUAL(ss.str(), expected_ss);
    };

    do_check(2, "1", false);
    do_check(2, "12", false);
    do_check(2, "123", false);
    do_check(2, "1", true);
    do_check(2, "12", true);
    do_check(2, "123", true);
}

SEASTAR_THREAD_TEST_CASE(test_write_reply_content) {
    // Tests write_reply() for the sstring body path:
    // - response line is correctly formatted
    // - Content-Type header reflects set_content_type()
    // - Content-Length header matches the body
    // - body is written verbatim
    http::reply reply;
    reply.set_version("1.1");
    reply.set_status(http::reply::status_type::ok);
    reply.write_body("txt", sstring("hello"));

    std::stringstream ss;
    auto os = output_stream<char>(data_sink(std::make_unique<testing::memory_data_sink_impl>(ss)));
    auto close_os = deferred_close(os);

    reply.write_reply(os).get();
    os.flush().get();

    auto s = ss.str();
    BOOST_REQUIRE(s.starts_with("HTTP/1.1 200 OK\r\n"));
    BOOST_REQUIRE_NE(s.find("Content-Type: text/plain\r\n"), std::string::npos);
    BOOST_REQUIRE_NE(s.find("Content-Length: 5\r\n"), std::string::npos);
    BOOST_REQUIRE(s.ends_with("hello"));
}

SEASTAR_THREAD_TEST_CASE(test_write_reply_unknown_status) {
    http::reply reply;
    reply.set_version("1.1");
    reply.set_status(static_cast<http::reply::status_type>(299));
    reply.write_body("txt", sstring("hello"));

    std::stringstream ss;
    auto os = output_stream<char>(data_sink(std::make_unique<testing::memory_data_sink_impl>(ss)));
    auto close_os = deferred_close(os);

    reply.write_reply(os).get();
    os.flush().get();

    auto s = ss.str();
    BOOST_REQUIRE(s.starts_with("HTTP/1.1 299 \r\n"));
    BOOST_REQUIRE_NE(s.find("Content-Type: text/plain\r\n"), std::string::npos);
    BOOST_REQUIRE_NE(s.find("Content-Length: 5\r\n"), std::string::npos);
    BOOST_REQUIRE(s.ends_with("hello"));
}

SEASTAR_THREAD_TEST_CASE(test_write_reply_body_writer) {
    // Tests write_reply() for the body_writer (chunked) path:
    // - response line is correctly formatted
    // - Content-Type header reflects set_content_type()
    // - Transfer-Encoding: chunked is set (not Content-Length)
    // - body is wrapped in chunked framing
    http::reply reply;
    reply.set_version("1.1");
    reply.set_status(http::reply::status_type::ok);
    reply.write_body("json", [] (output_stream<char>& out) -> future<> {
        return out.write(sstring("{}"));
    });

    std::stringstream ss;
    auto os = output_stream<char>(data_sink(std::make_unique<testing::memory_data_sink_impl>(ss)));
    auto close_os = deferred_close(os);

    reply.write_reply(os).get();
    os.flush().get();

    auto s = ss.str();
    BOOST_REQUIRE(s.starts_with("HTTP/1.1 200 OK\r\n"));
    BOOST_REQUIRE_NE(s.find("Content-Type: application/json\r\n"), std::string::npos);
    BOOST_REQUIRE_NE(s.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
    BOOST_REQUIRE_EQUAL(s.find("Content-Length:"), std::string::npos);
    // chunk: "2\r\n{}\r\n" followed by terminal "0\r\n\r\n"
    BOOST_REQUIRE_NE(s.find("2\r\n{}\r\n"), std::string::npos);
    BOOST_REQUIRE(s.ends_with("0\r\n\r\n"));
}

SEASTAR_THREAD_TEST_CASE(test_write_reply_body_no_content_type) {
    // Tests write_body() with std::nullopt content_type:
    // - response line is correctly formatted
    // - Content-Type header is NOT added
    // - Content-Length header matches the body
    // - body is written verbatim
    http::reply reply;
    reply.set_version("1.1");
    reply.set_status(http::reply::status_type::ok);
    reply.write_body(std::nullopt, sstring("hello"));

    std::stringstream ss;
    auto os = output_stream<char>(data_sink(std::make_unique<testing::memory_data_sink_impl>(ss)));
    auto close_os = deferred_close(os);

    reply.write_reply(os).get();
    os.flush().get();

    auto s = ss.str();
    BOOST_REQUIRE(s.starts_with("HTTP/1.1 200 OK\r\n"));
    BOOST_REQUIRE_EQUAL(s.find("Content-Type:"), std::string::npos);
    BOOST_REQUIRE_NE(s.find("Content-Length: 5\r\n"), std::string::npos);
    BOOST_REQUIRE(s.ends_with("hello"));
}

SEASTAR_THREAD_TEST_CASE(test_reply_cookies) {
    auto reply = std::make_unique<http::reply>();
    reply->set_cookie("cookie1", "1");
    reply->set_cookie("cookie2", "2");
    reply->add_header("Content-Encoding", "gzip");

    std::stringstream ss;
    auto os = output_stream<char>(data_sink(std::make_unique<testing::memory_data_sink_impl>(ss)));
    auto close_os = deferred_close(os);

    reply->write_reply_headers(os).get();

    os.flush().get();

    auto headers_str = ss.str();

    auto e = std::remove(headers_str.begin(), headers_str.end(), '\r');
    sstring headers_str_no_cr(headers_str.begin(), e);

    auto lines = headers_str_no_cr
                 | std::views::split('\n')
                 | std::views::transform([] (auto&& r) { return sstring(r.begin(), r.end()); })
                 | std::ranges::to<std::vector>();
    BOOST_REQUIRE_EQUAL(lines.size(), 4);
    lines.pop_back(); // last line is empty
    std::sort(lines.begin(), lines.end());

    // Check that both headers and cookies are present
    BOOST_REQUIRE_EQUAL(lines[0], "Content-Encoding: gzip");
    BOOST_REQUIRE_EQUAL(lines[1], "Set-Cookie: cookie1=1");
    BOOST_REQUIRE_EQUAL(lines[2], "Set-Cookie: cookie2=2");
}

SEASTAR_TEST_CASE(test_http_request_formatting) {
    auto req = http::request::make("PUT", "host", "/test");
    req.write_body("txt", "body-content");

    // Plain conversion to string
    auto str = fmt::to_string(req);
    fmt::print("{}\n", str);
    auto parts = str
                 | std::views::split(' ')
                 | std::views::transform([] (auto&& r) { return sstring(r.begin(), r.end()); })
                 | std::ranges::to<std::vector>();
    BOOST_REQUIRE_EQUAL(parts.size(), 6);
    std::sort(parts.begin() + 2, parts.begin() + 5); // headers can come in any order
    BOOST_REQUIRE_EQUAL(parts[0], "PUT");
    BOOST_REQUIRE_EQUAL(parts[1], "/test");
    BOOST_REQUIRE_EQUAL(parts[2], "Content-Length:12");
    BOOST_REQUIRE_EQUAL(parts[3], "Content-Type:text/plain");
    BOOST_REQUIRE_EQUAL(parts[4], "Host:host");
    BOOST_REQUIRE_EQUAL(parts[5], "body-content");

    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_http_reply_formatting) {
    auto rep = http::reply();
    rep.set_status(http::reply::status_type::ok);
    rep._headers["Server"] = "test_server";
    rep.write_body("txt", "body-content");

    // Plain conversion to string
    auto str = fmt::to_string(rep);
    fmt::print("{}\n", str);
    auto parts = str
                 | std::views::split(' ')
                 | std::views::transform([] (auto&& r) { return sstring(r.begin(), r.end()); })
                 | std::ranges::to<std::vector>();
    BOOST_REQUIRE_EQUAL(parts.size(), 5);
    std::sort(parts.begin() + 2, parts.begin() + 4); // headers can come in any order
    BOOST_REQUIRE_EQUAL(parts[0], "200");
    BOOST_REQUIRE_EQUAL(parts[1], "OK");
    BOOST_REQUIRE_EQUAL(parts[2], "Content-Type:text/plain");
    BOOST_REQUIRE_EQUAL(parts[3], "Server:test_server");
    BOOST_REQUIRE_EQUAL(parts[4], "body-content");

    return make_ready_future<>();
}

// Verify that when set_request_scheduling_group() is configured,
// the request handler runs in the designated scheduling group.
SEASTAR_TEST_CASE(test_request_scheduling_group) {
    return seastar::async([] {
        auto sg = create_scheduling_group("test-httpd-sg", 100).get();
        std::exception_ptr ex;

        try {
            scheduling_group observed_handler_sg;

            tls::credentials_builder server_builder;
            server_builder.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
            auto server_creds = server_builder.build_server_credentials();

            tls::credentials_builder client_builder;
            client_builder.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
            auto client_creds = client_builder.build_certificate_credentials();

            auto addr = socket_address(ipv4_addr("127.0.0.1", 0));
            listen_options lo;
            lo.reuse_address = true;
            lo.set_fixed_cpu(this_shard_id());

            http_server server("test");
            server.set_request_scheduling_group(sg);
            server._routes.put(GET, "/test", new function_handler([&observed_handler_sg](const_req req) {
                observed_handler_sg = current_scheduling_group();
                return "";
            }, "txt"));

            server.listen(addr, lo, server_creds).get();
            auto actual_addr = server.listening_addresses().front();

            // Run the client in a separate fiber so the reactor can
            // interleave client and server TLS handshake progress.
            future<> client = seastar::async([&] {
                auto c_socket = tls::connect(client_creds, actual_addr,
                        tls::tls_options{.server_name = sstring("test.scylladb.org")}).get();
                auto input = c_socket.input();
                auto output = c_socket.output();
                auto close_in = deferred_close(input);
                auto close_out = deferred_close(output);

                output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
                output.flush().get();
                auto resp = input.read().get();
                BOOST_REQUIRE_NE(resp.size(), 0u);
                BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("200 OK"), std::string::npos);
            });

            client.get();

            BOOST_REQUIRE(observed_handler_sg == sg);

            server.stop().get();
        } catch (...) {
            ex = std::current_exception();
        }

        destroy_scheduling_group(sg).get();
        if (ex) {
            std::rethrow_exception(std::move(ex));
        }
    });
}

// Verify that when mTLS is configured with client_auth::REQUIRE, the client
// certificate's Distinguished Name (DN) is extracted during the TLS handshake
// and propagated into every http::request via req.tls_dn. Also verifies that
// req.tls_san is populated (non-null, pointing to an empty vector) for any
// TLS connection, even when the client certificate carries no SAN extensions.
SEASTAR_TEST_CASE(test_mtls_dn_propagation) {
    return seastar::async([] {
        // Uses build-system generated mtls_ca.crt / mtls_server.crt / mtls_client1.crt.
        // mtls_ca: CA (CN=redpanda.com), mtls_server: CN=server.redpanda.com,
        // mtls_client1: CN=client1.org (no SAN extensions).

        // Server requires a client certificate signed by the CA.
        tls::credentials_builder server_builder;
        server_builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        server_builder.set_x509_key_file(certfile("mtls_server.crt"), certfile("mtls_server.key"), tls::x509_crt_format::PEM).get();
        server_builder.set_client_auth(tls::client_auth::REQUIRE);
        auto server_creds = server_builder.build_server_credentials();

        // Client presents its certificate to satisfy the server's REQUIRE policy.
        tls::credentials_builder client_builder;
        client_builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        client_builder.set_x509_key_file(certfile("mtls_client1.crt"), certfile("mtls_client1.key"), tls::x509_crt_format::PEM).get();
        auto client_creds = client_builder.build_certificate_credentials();

        std::optional<session_dn> observed_dn;
        std::optional<std::vector<tls::subject_alt_name>> observed_san;

        auto addr = socket_address(ipv4_addr("127.0.0.1", 0));
        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());

        http_server server("test");
        server._routes.put(GET, "/test", new function_handler([&observed_dn, &observed_san](const_req req, http::reply&) {
            if (req.tls_dn) {
                observed_dn = *req.tls_dn;
            }
            if (req.tls_san) {
                observed_san = *req.tls_san;
            }
            return sstring{};
        }, "txt"));

        server.listen(addr, lo, server_creds).get();
        auto actual_addr = server.listening_addresses().front();

        // Run the client in a separate fiber so the reactor can
        // interleave client and server TLS handshake progress.
        future<> client_fiber = seastar::async([&] {
            auto c_socket = tls::connect(client_creds, actual_addr,
                    tls::tls_options{.server_name = sstring("server.redpanda.com")}).get();
            auto input = c_socket.input();
            auto output = c_socket.output();
            auto close_in = deferred_close(input);
            auto close_out = deferred_close(output);

            output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
            output.flush().get();
            auto resp = input.read().get();
            BOOST_REQUIRE_NE(resp.size(), 0u);
            BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("200 OK"), std::string::npos);
        });

        client_fiber.get();

        // The handler must have received a populated tls_dn matching the
        // client certificate (CN=client1.org) issued by the CA (CN=redpanda.com).
        BOOST_REQUIRE(observed_dn.has_value());
        BOOST_REQUIRE_NE(observed_dn->subject.find("client1.org"), sstring::npos);
        BOOST_REQUIRE_NE(observed_dn->issuer.find("redpanda.com"), sstring::npos);
        // tls_san must be set (non-null) for any TLS connection, even when the
        // client certificate carries no SAN extensions.
        BOOST_REQUIRE(observed_san.has_value());
        BOOST_REQUIRE(observed_san->empty());

        server.stop().get();
    });
}

// Verify that when a client certificate contains Subject Alternative Name (SAN)
// extensions, they are extracted and propagated into every http::request via
// req.tls_san, so that handlers can use them for identity (e.g. SPIFFE URIs).
SEASTAR_TEST_CASE(test_mtls_san_propagation) {
    return seastar::async([] {
        // Uses build-system generated mtls_ca.crt / mtls_server.crt / mtls_client_san.crt.
        // mtls_client_san carries: DNS:san-client.server.com, URI:spiffe://example.com/client.

        tls::credentials_builder server_builder;
        server_builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        server_builder.set_x509_key_file(certfile("mtls_server.crt"), certfile("mtls_server.key"), tls::x509_crt_format::PEM).get();
        server_builder.set_client_auth(tls::client_auth::REQUIRE);
        auto server_creds = server_builder.build_server_credentials();

        tls::credentials_builder client_builder;
        client_builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        client_builder.set_x509_key_file(certfile("mtls_client_san.crt"), certfile("mtls_client_san.key"), tls::x509_crt_format::PEM).get();
        auto client_creds = client_builder.build_certificate_credentials();

        std::optional<std::vector<tls::subject_alt_name>> observed_san;

        auto addr = socket_address(ipv4_addr("127.0.0.1", 0));
        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());

        http_server server("test");
        server._routes.put(GET, "/test", new function_handler([&observed_san](const_req req, http::reply&) {
            if (req.tls_san) {
                observed_san = *req.tls_san;
            }
            return sstring{};
        }, "txt"));

        server.listen(addr, lo, server_creds).get();
        auto actual_addr = server.listening_addresses().front();

        future<> client_fiber = seastar::async([&] {
            auto c_socket = tls::connect(client_creds, actual_addr,
                    tls::tls_options{.server_name = sstring("server.redpanda.com")}).get();
            auto input = c_socket.input();
            auto output = c_socket.output();
            auto close_in = deferred_close(input);
            auto close_out = deferred_close(output);

            output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
            output.flush().get();
            auto resp = input.read().get();
            BOOST_REQUIRE_NE(resp.size(), 0u);
            BOOST_REQUIRE_NE(std::string(resp.get(), resp.size()).find("200 OK"), std::string::npos);
        });

        client_fiber.get();

        // The handler must have received the two SANs from the client certificate:
        //   DNS:san-client.server.com and URI:spiffe://example.com/client.
        BOOST_REQUIRE(observed_san.has_value());
        BOOST_REQUIRE_EQUAL(observed_san->size(), 2u);

        auto has_san = [&](tls::subject_alt_name_type type, const sstring& value) {
            return std::any_of(observed_san->begin(), observed_san->end(),
                [&](const tls::subject_alt_name& san) {
                    return san.type == type &&
                           std::get<sstring>(san.value) == value;
                });
        };
        BOOST_REQUIRE(has_san(tls::subject_alt_name_type::dnsname, "san-client.server.com"));
        BOOST_REQUIRE(has_san(tls::subject_alt_name_type::uri, "spiffe://example.com/client"));

        server.stop().get();
    });
}

// Verify that when a TLS handshake fails (e.g., the client does not trust the
// server's certificate), the httpd_tls_handshake_errors metric is incremented.
SEASTAR_TEST_CASE(test_tls_handshake_error_metric) {
    return seastar::async([] {
        // Set up server with TLS credentials.
        tls::credentials_builder server_builder;
        server_builder.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
        auto server_creds = server_builder.build_server_credentials();

        auto addr = socket_address(ipv4_addr("127.0.0.1", 0));
        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());

        http_server server("test");
        server._routes.put(GET, "/test", new function_handler([](const_req req) {
            return "";
        }, "txt"));

        server.listen(addr, lo, server_creds).get();
        auto actual_addr = server.listening_addresses().front();

        BOOST_REQUIRE_EQUAL(server.tls_handshake_errors(), 0u);

        // Connect a client that does NOT trust the server's CA certificate.
        // This will cause the TLS handshake to fail.
        future<> client = seastar::async([&] {
            tls::credentials_builder client_builder;
            // Deliberately do NOT set a trust file, so the client rejects the
            // server's certificate during the handshake.
            auto client_creds = client_builder.build_certificate_credentials();

            try {
                auto c_socket = tls::connect(client_creds, actual_addr,
                        tls::tls_options{.server_name = sstring("test.scylladb.org")}).get();
                auto input = c_socket.input();
                auto output = c_socket.output();

                try {
                    // Try to read/write to force the handshake to complete (and fail).
                    output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
                    output.flush().get();
                    input.read().get();
                } catch (...) {
                    // Expected: the handshake should fail on the client side too.
                }

                try { output.close().get(); } catch (...) {}
                try { input.close().get(); } catch (...) {}
            } catch (...) {
                // Expected: connecting or handshake failed.
            }
        });

        client.get();

        // Give the server a moment to process the failed connection.
        seastar::sleep(std::chrono::milliseconds(100)).get();

        // The TLS handshake error counter should have been incremented.
        BOOST_REQUIRE_GE(server.tls_handshake_errors(), 1u);

        // connections_total should also have been incremented (the TCP
        // connection was accepted before the handshake failed).
        BOOST_REQUIRE_GE(server.total_connections(), 1u);

        server.stop().get();
    });
}

// Serve /test on a fresh listener, for as long as the returned abort_source is not
// aborted, and hand back the address it was given.
static socket_address serve_on_ephemeral_port(http_server& server, abort_source& as,
        future<>& served, const char* address = "127.0.0.1") {
    listen_options lo;
    lo.reuse_address = true;
    lo.set_fixed_cpu(this_shard_id());
    auto listener = server.bind(socket_address(ipv4_addr(address, 0)), lo).get();
    // The address is live as soon as bind() resolves, whether or not anything is being
    // accepted on it yet.
    auto addr = listener.address();
    BOOST_REQUIRE_EQUAL(server.listening_addresses().size(), 1u);
    served = listener.serve(as);
    return addr;
}

static sstring get_test_response(socket_address addr) {
    auto c_socket = connect(addr).get();
    auto input = c_socket.input();
    auto output = c_socket.output();
    output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")).get();
    output.flush().get();
    auto response = util::read_entire_stream_contiguous(input).get();
    input.close().get();
    output.close().get();
    return response;
}

static void put_hello_route(http_server& server) {
    server._routes.put(GET, "/test", new function_handler([] (const_req) {
        return "hello";
    }, "txt"));
}

SEASTAR_TEST_CASE(test_aborting_a_listener_stops_serving_its_address) {
    return seastar::async([] {
        http_server server("test");
        put_hello_route(server);

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);
        BOOST_REQUIRE(get_test_response(addr).find("hello") != sstring::npos);

        as.request_abort();
        served.get();

        BOOST_REQUIRE(server.listening_addresses().empty());
        // Nothing is accepting on it any more.
        BOOST_REQUIRE_THROW(connect(addr).get(), std::system_error);

        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_leaves_the_others_alone) {
    return seastar::async([] {
        http_server server("test");
        put_hello_route(server);

        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());
        abort_source removed_as, kept_as;
        auto removed_listener = server.bind(socket_address(ipv4_addr("127.0.0.1", 0)), lo).get();
        auto kept_listener = server.bind(socket_address(ipv4_addr("127.0.0.1", 0)), lo).get();
        auto kept = kept_listener.address();
        auto removed_served = removed_listener.serve(removed_as);
        auto kept_served = kept_listener.serve(kept_as);

        BOOST_REQUIRE_EQUAL(server.listening_addresses().size(), 2u);

        removed_as.request_abort();
        removed_served.get();

        BOOST_REQUIRE_EQUAL(server.listening_addresses().size(), 1u);
        BOOST_REQUIRE_EQUAL(server.listening_addresses().front(), kept);
        // The one that stayed is still serving, and the routes and the server itself are
        // untouched by its neighbour going away.
        BOOST_REQUIRE(get_test_response(kept).find("hello") != sstring::npos);

        kept_as.request_abort();
        kept_served.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_twice_is_harmless) {
    return seastar::async([] {
        http_server server("test");
        abort_source as;
        future<> served = make_ready_future<>();
        serve_on_ephemeral_port(server, as, served);

        as.request_abort();
        as.request_abort();
        served.get();

        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_stopping_the_server_finishes_serve) {
    return seastar::async([] {
        http_server server("test");
        abort_source as;
        future<> served = make_ready_future<>();
        serve_on_ephemeral_port(server, as, served);

        // Never aborted: stopping the whole server has to finish serve() too, or its
        // caller would wait forever.
        server.stop().get();
        served.get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_drains_the_request_in_flight) {
    return seastar::async([] {
        promise<> handler_entered;
        promise<> let_handler_finish;
        bool handler_finished = false;

        http_server server("test");
        server._routes.put(GET, "/test", new function_handler(
                [&] (std::unique_ptr<http::request>, std::unique_ptr<http::reply> rep) -> future<std::unique_ptr<http::reply>> {
            handler_entered.set_value();
            co_await let_handler_finish.get_future();
            handler_finished = true;
            rep->write_body("txt", sstring("drained"));
            co_return rep;
        }, "txt"));

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);

        auto c_socket = connect(addr).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")).get();
        output.flush().get();

        // The request is now inside the handler, so the connection has work outstanding.
        handler_entered.get_future().get();

        as.request_abort();
        // serve() cannot be finished while the handler is still running: that is what
        // draining means. Give it a chance to finish wrongly before letting the handler go.
        seastar::sleep(std::chrono::milliseconds(100)).get();
        BOOST_REQUIRE(!served.available());
        BOOST_REQUIRE(!handler_finished);

        let_handler_finish.set_value();
        served.get();
        BOOST_REQUIRE(handler_finished);

        // ... and the client got the answer rather than a severed connection.
        auto response = util::read_entire_stream_contiguous(input).get();
        BOOST_REQUIRE(response.find("drained") != sstring::npos);
        input.close().get();
        output.close().get();

        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_drains_a_keep_alive_request_in_flight) {
    return seastar::async([] {
        promise<> handler_entered;
        promise<> let_handler_finish;

        http_server server("test");
        server._routes.put(GET, "/test", new function_handler(
                [&] (std::unique_ptr<http::request>, std::unique_ptr<http::reply> rep) -> future<std::unique_ptr<http::reply>> {
            handler_entered.set_value();
            co_await let_handler_finish.get_future();
            rep->write_body("txt", sstring("drained"));
            co_return rep;
        }, "txt"));

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);

        // No "Connection: close": the request in flight is one the connection means to
        // keep alive afterwards, so finishing it puts the connection back to waiting for
        // another request unless draining says otherwise.
        auto c_socket = connect(addr).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
        output.flush().get();
        handler_entered.get_future().get();

        as.request_abort();
        // Let the drain reach this connection while its request is still in the handler:
        // that is the case where finishing the request would otherwise put the connection
        // back to waiting for another one.
        seastar::sleep(std::chrono::milliseconds(200)).get();
        BOOST_REQUIRE(!served.available());

        let_handler_finish.set_value();

        // The reply is sent, and then the connection goes away rather than waiting for a
        // request that is never coming.
        served.get();
        BOOST_REQUIRE(input.read().get().size() != 0);

        input.close().get();
        output.close().get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_wildcard_listener_drains_its_connections) {
    return seastar::async([] {
        http_server server("test");
        put_hello_route(server);

        // A wildcard bind, which is what a server does by default. Its own address is
        // 0.0.0.0, while every connection accepted on it has a concrete local address,
        // so a listener that identified its connections by address would find none of
        // them and wait for them forever.
        abort_source as;
        future<> served = make_ready_future<>();
        auto bound = serve_on_ephemeral_port(server, as, served, "0.0.0.0");
        auto connect_to = socket_address(ipv4_addr("127.0.0.1", bound.port()));

        // An idle keep-alive connection: one request answered, then nothing. Nothing will
        // make it go away on its own, so draining has to.
        auto c_socket = connect(connect_to).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\n\r\n")).get();
        output.flush().get();
        input.read().get();

        as.request_abort();
        served.get();

        input.close().get();
        output.close().get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_does_not_cut_off_a_request_body) {
    return seastar::async([] {
        sstring received;
        http_server server("test");
        server._routes.put(PUT, "/test", new function_handler(
                [&] (std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) -> future<std::unique_ptr<http::reply>> {
            received = co_await util::read_entire_stream_contiguous(*req->content_stream);
            rep->write_body("txt", sstring("got it"));
            co_return rep;
        }, "txt"));
        server.set_content_streaming(true);

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);

        auto c_socket = connect(addr).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        // Headers and the first half of the body, then abort the listener before the
        // rest of it is sent. The body has to arrive whole even so.
        output.write(sstring("PUT /test HTTP/1.1\r\nHost: test\r\nContent-Length: 8\r\nConnection: close\r\n\r\nabcd")).get();
        output.flush().get();
        seastar::sleep(std::chrono::milliseconds(100)).get();

        as.request_abort();
        seastar::sleep(std::chrono::milliseconds(100)).get();
        BOOST_REQUIRE(!served.available());

        output.write(sstring("efgh")).get();
        output.flush().get();
        served.get();

        BOOST_REQUIRE_EQUAL(received, sstring("abcdefgh"));
        input.close().get();
        output.close().get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_does_not_cut_off_request_headers) {
    return seastar::async([] {
        sstring received;
        http_server server("test");
        server._routes.put(PUT, "/test", new function_handler(
                [&] (std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) -> future<std::unique_ptr<http::reply>> {
            received = co_await util::read_entire_stream_contiguous(*req->content_stream);
            rep->write_body("txt", sstring("got it"));
            co_return rep;
        }, "txt"));
        server.set_content_streaming(true);

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);

        auto c_socket = connect(addr).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        // Only part of the headers, then abort the listener before the rest of them are
        // sent. The request has been started, so it has to be read and answered.
        output.write(sstring("PUT /test HTTP/1.1\r\nHost: test\r\n")).get();
        output.flush().get();
        seastar::sleep(std::chrono::milliseconds(100)).get();

        as.request_abort();
        seastar::sleep(std::chrono::milliseconds(100)).get();
        BOOST_REQUIRE(!served.available());

        output.write(sstring("Content-Length: 8\r\n\r\nabcdefgh")).get();
        output.flush().get();
        auto response = util::read_entire_stream_contiguous(input).get();
        served.get();

        BOOST_REQUIRE_EQUAL(received, sstring("abcdefgh"));
        BOOST_REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
        BOOST_REQUIRE(response.ends_with("got it"));
        input.close().get();
        output.close().get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_aborting_a_listener_cuts_off_a_stalled_client) {
    return seastar::async([] {
        http_server server("test");
        server._routes.put(PUT, "/test", new function_handler(
                [] (std::unique_ptr<http::request> req, std::unique_ptr<http::reply> rep) -> future<std::unique_ptr<http::reply>> {
            co_await util::skip_entire_stream(*req->content_stream);
            rep->write_body("txt", sstring("got it"));
            co_return rep;
        }, "txt"));
        server.set_content_streaming(true);

        abort_source as;
        future<> served = make_ready_future<>();
        auto addr = serve_on_ephemeral_port(server, as, served);

        auto c_socket = connect(addr).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        // Half a body, and then nothing: the client never sends the rest of it.
        output.write(sstring("PUT /test HTTP/1.1\r\nHost: test\r\nContent-Length: 8\r\nConnection: close\r\n\r\nabcd")).get();
        output.flush().get();
        seastar::sleep(std::chrono::milliseconds(100)).get();

        auto aborted_at = lowres_clock::now();
        as.request_abort();
        seastar::sleep(std::chrono::milliseconds(100)).get();
        BOOST_REQUIRE(!served.available());

        // The drain gives up on the client rather than waiting for it forever.
        served.get();
        BOOST_REQUIRE_GE(lowres_clock::now() - aborted_at, std::chrono::seconds(4));
        // And the client finds its connection closed.
        util::read_entire_stream_contiguous(input).get();
        input.close().get();
        output.close().get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_a_bound_listener_is_live_before_it_is_served) {
    return seastar::async([] {
        http_server server("test");
        put_hello_route(server);

        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());
        auto listener = server.bind(socket_address(ipv4_addr("127.0.0.1", 0)), lo).get();

        // Bound, so the address is known and a client can connect - the kernel queues it -
        // even though nothing is accepting yet. This is what lets a caller announce where
        // it can be found before it starts serving.
        auto addr = listener.address();
        BOOST_REQUIRE_NE(addr.port(), 0);
        auto c_socket = connect(addr).get();

        abort_source as;
        auto served = listener.serve(as);
        auto input = c_socket.input();
        auto output = c_socket.output();
        output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")).get();
        output.flush().get();
        BOOST_REQUIRE(util::read_entire_stream_contiguous(input).get().find("hello") != sstring::npos);
        input.close().get();
        output.close().get();

        as.request_abort();
        served.get();
        server.stop().get();
    });
}

SEASTAR_TEST_CASE(test_a_listener_that_is_never_served_gives_its_address_up) {
    return seastar::async([] {
        http_server server("test");
        listen_options lo;
        lo.reuse_address = true;
        lo.set_fixed_cpu(this_shard_id());

        socket_address addr;
        {
            auto listener = server.bind(socket_address(ipv4_addr("127.0.0.1", 0)), lo).get();
            addr = listener.address();
            BOOST_REQUIRE_EQUAL(server.listening_addresses().size(), 1u);
        }
        // Dropped without being served, so the server is not holding it any more.
        BOOST_REQUIRE(server.listening_addresses().empty());

        server.stop().get();
    });
}

// The deprecated http_server_tester::listeners() still answers what its callers used to
// ask of it, so that they have a release to move off it in rather than a build break.
// NOTE: remove this once http_server_tester is removed.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
SEASTAR_TEST_CASE(test_deprecated_listeners_view_still_works) {
    return seastar::async([] {
        loopback_connection_factory lcf(1);
        http_server server("test");
        put_hello_route(server);

        // How a caller of the old interface served a socket of its own: push it in, then
        // start accepting on it by position.
        auto& listeners = httpd::http_server_tester::listeners(server);
        BOOST_REQUIRE(listeners.empty());
        listeners.push_back(lcf.get_server_socket());
        BOOST_REQUIRE_EQUAL(listeners.size(), 1u);
        server.do_accepts(listeners.size() - 1).get();

        // ... and how it read back what was bound.
        BOOST_REQUIRE_EQUAL(listeners.at(0).local_address(), server.listening_addresses().front());
        BOOST_REQUIRE_EQUAL(listeners.back().local_address(), listeners.front().local_address());
        BOOST_REQUIRE_THROW(listeners.at(1), std::out_of_range);

        loopback_socket_impl lsi(lcf);
        auto c_socket = lsi.connect(socket_address(ipv4_addr()), socket_address(ipv4_addr())).get();
        auto input = c_socket.input();
        auto output = c_socket.output();
        output.write(sstring("GET /test HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")).get();
        output.flush().get();
        BOOST_REQUIRE(util::read_entire_stream_contiguous(input).get().find("hello") != sstring::npos);
        input.close().get();
        output.close().get();

        server.stop().get();
        lcf.destroy_all_shards().get();
    });
}
#pragma GCC diagnostic pop
