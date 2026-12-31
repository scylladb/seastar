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
 * Copyright (C) 2015 Cloudius Systems, Ltd.
 */

#include <ranges>
#include <iostream>

#include <seastar/core/do_with.hh>
#include <seastar/core/sstring.hh>
#include <seastar/core/reactor.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/memory.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/thread.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/when_all.hh>
#include <seastar/core/with_timeout.hh>
#include <seastar/core/sleep.hh>
#include <seastar/util/later.hh>
#include <seastar/util/std-compat.hh>
#include <seastar/util/process.hh>
#include <seastar/net/tls.hh>
#include <seastar/net/dns.hh>
#include <seastar/net/inet_address.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/testing/random.hh>
#include <seastar/util/defer.hh>

#include <boost/dll.hpp>

#include "loopback_socket.hh"
#include "tmpdir.hh"

#if 0
#include <gnutls/gnutls.h>

static void enable_gnutls_logging() {
    gnutls_global_set_log_level(99);
        gnutls_global_set_log_function([](int lv, const char * msg) {
           std::cerr << "GNUTLS (" << lv << ") " << msg << std::endl;
        });
}
#endif

static const auto cert_location = boost::dll::program_location().parent_path();

static std::string certfile(const std::string& file) {
    return (cert_location / file).string();
}

using enable_if_with_networking = boost::unit_test::enable_if<SEASTAR_TESTING_WITH_NETWORKING>;
using enable_if_without_networking = boost::unit_test::enable_if<!SEASTAR_TESTING_WITH_NETWORKING>;

using namespace seastar;

static bool using_gnutls() {
    return std::string_view(tls::backend_name()) == "gnutls";
}

// Number of attempts made by the tests that reach a real server over the
// internet. Local tests deliberately provoke failures and must not retry, so
// max_attempts defaults to 1 (i.e. no retry) below.
static constexpr int max_connect_attempts = 5;

// Issue one GET request over the connection and read the response.
// Returns true if the server sent a response.
static future<bool> send_request_and_read_response(input_stream<char> is, output_stream<char>& os, const sstring& msg) {
    co_await os.write(msg);
    co_await os.flush();

    sstring buffer;
    while (!is.eof()) {
        auto buf = co_await is.read();
        buffer.append(buf.get(), buf.size());
    }
    if (buffer.empty()) {
        // # 1127 google servers have a (pretty short) timeout between connect and expected first
        // write. If we are delayed inbetween connect and write above (cert verification, scheduling
        // solar spots or just time sharing on AWS) we could get a short read here. Just retry.
        co_return false;
    }
    BOOST_CHECK(buffer.size() > 8);
    BOOST_CHECK_EQUAL(buffer.substr(0, 5), sstring("HTTP/"));
    co_return true;
}

static future<> connect_to_ssl_addr(::shared_ptr<tls::certificate_credentials> certs, socket_address addr, sstring name = {}, int max_attempts = 1) {
    static const sstring msg("GET / HTTP/1.0\r\n\r\n");

    for (int attempts = 1; ; ++attempts) {
        bool responded = false;
        try {
            auto s = co_await tls::connect(certs, addr, tls::tls_options{.server_name = name});
            auto os = s.output();
            // always close(); closing waits for the flush to complete
            responded = co_await send_request_and_read_response(s.input(), os, msg)
                .finally([&os] { return os.close(); });
        } catch (...) {
            // When the peer is a real server out on the internet, a certain amount
            // of transient failure (connection reset, abrupt close, throttling) is
            // inherent and says nothing about what is being tested. Back off and
            // try again; a failure that is not transient survives every attempt and
            // is reported unchanged.
            if (attempts >= max_attempts) {
                throw;
            }
        }
        if (responded) {
            co_return;
        }
        co_await sleep(std::chrono::milliseconds(100 * attempts));
    }
}

static const auto google_name = "www.google.com";

// broken out from below. to allow pre-lookup
static future<socket_address> google_address() {
    static socket_address google;

    if (google.is_unspecified()) {
        return net::dns::resolve_name(google_name, net::inet_address::family::INET).then([](net::inet_address addr) {
            google = socket_address(addr, 443);
            return google_address();
        });
    }
    return make_ready_future<socket_address>(google);
}

static future<> connect_to_ssl_google(::shared_ptr<tls::certificate_credentials> certs) {
    return google_address().then([certs](socket_address addr) {
        return connect_to_ssl_addr(std::move(certs), addr, google_name, max_connect_attempts);
    });
}

SEASTAR_TEST_CASE(test_simple_x509_client_with_google,
                  *enable_if_with_networking()) {
    auto certs = ::make_shared<tls::certificate_credentials>();
    return certs->set_x509_trust_file(certfile("tls-ca-bundle.pem"), tls::x509_crt_format::PEM).then([certs]() {
        return connect_to_ssl_google(certs);
    });
}

SEASTAR_TEST_CASE(test_x509_client_with_system_trust,
                  *enable_if_with_networking()) {
    auto certs = ::make_shared<tls::certificate_credentials>();
    return certs->set_system_trust().then([certs]() {
        return connect_to_ssl_google(certs);
    });
}

SEASTAR_TEST_CASE(test_x509_client_with_builder_system_trust,
                  *enable_if_with_networking()) {
    tls::credentials_builder b;
    (void)b.set_system_trust();
    return connect_to_ssl_google(b.build_certificate_credentials());
}

SEASTAR_TEST_CASE(test_x509_client_with_builder_system_trust_multiple,
                  *enable_if_with_networking()) {
    // avoid getting parallel connects stuck on dns lookup (if running single case).
    // pre-lookup www.google.com
    return google_address().then([](socket_address) {
        tls::credentials_builder b;
        (void)b.set_system_trust();
        auto creds = b.build_certificate_credentials();

        return parallel_for_each(std::views::iota(0, 20), [creds](auto i) { return connect_to_ssl_google(creds); });
    });
}

SEASTAR_TEST_CASE(test_x509_client_with_system_trust_and_priority_strings,
                  *enable_if_with_networking()) {
    if (!using_gnutls()) {
        // GnuTLS priority strings are not applicable to OpenSSL
        return make_ready_future<>();
    }
    static std::vector<sstring> prios( {
        "NORMAL:+ARCFOUR-128", // means normal ciphers plus ARCFOUR-128.
        "SECURE128:-VERS-SSL3.0:+COMP-DEFLATE", // means that only secure ciphers are enabled, SSL3.0 is disabled, and libz compression enabled.
        "SECURE256:+SECURE128",
        "NORMAL:%COMPAT",
        "NORMAL:-MD5",
        "NONE:+VERS-TLS-ALL:+MAC-ALL:+RSA:+AES-128-CBC:+SIGN-ALL:+COMP-NULL",
        "NORMAL:+ARCFOUR-128",
        "SECURE128:-VERS-TLS1.0:+COMP-DEFLATE",
        "SECURE128:+SECURE192:-VERS-TLS-ALL:+VERS-TLS1.2"
    });
    return do_for_each(prios, [](const sstring & prio) {
        tls::credentials_builder b;
        (void)b.set_system_trust();
        b.set_priority_string(prio);
        return connect_to_ssl_google(b.build_certificate_credentials());
    });
}

SEASTAR_TEST_CASE(test_x509_client_with_system_trust_and_priority_strings_fail,
                  *enable_if_with_networking()) {
    if (!using_gnutls()) {
        // GnuTLS priority strings are not applicable to OpenSSL
        return make_ready_future<>();
    }
    static std::vector<sstring> prios( { "NONE",
        "NONE:+CURVE-SECP256R1"
    });
    return do_for_each(prios, [](const sstring & prio) {
        tls::credentials_builder b;
        (void)b.set_system_trust();
        b.set_priority_string(prio);
        try {
            return connect_to_ssl_google(b.build_certificate_credentials()).then([] {
                BOOST_FAIL("Expected exception");
            }).handle_exception([](auto ep) {
                // ok.
            });
        } catch (...) {
            // also ok
        }
        return make_ready_future<>();
    });
}

SEASTAR_TEST_CASE(test_alpn_client_negotiate_h2_with_google,
                  *enable_if_with_networking()) {
    auto addr = co_await google_address();
    auto certs = ::make_shared<tls::certificate_credentials>();
    co_await certs->set_system_trust();

    tls::tls_options client_tls_options;
    client_tls_options.server_name = google_name; // For SNI
    client_tls_options.alpn_protocols = {"h2", "http/1.1"}; // Offer h2 first

    auto c = co_await tls::connect(certs, addr, client_tls_options);
    auto selected_alpn = co_await tls::get_selected_alpn_protocol(c);
    BOOST_CHECK(selected_alpn.has_value());
    BOOST_CHECK(*selected_alpn == "h2" || *selected_alpn == "http/1.1");
    BOOST_TEST_MESSAGE(fmt::format("Google selected ALPN: {}", *selected_alpn).c_str());
    if (*selected_alpn != "h2") {
        BOOST_TEST_MESSAGE("Warning: Google did not select 'h2'. Selected: " + *selected_alpn);
    }
    co_return;
}

SEASTAR_TEST_CASE(test_alpn_client_server) {
    auto certs = ::make_shared<tls::server_credentials>(::make_shared<tls::dh_params>());
    co_await certs->set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM);
    certs->set_alpn_protocols({"h2", "http/1.1"});

    ::listen_options opts;
    opts.reuse_address = true;
    auto addr = ::make_ipv4_address({0x7f000001, 4712});
    auto server = tls::listen(certs, addr, opts);

    co_await when_all(
        [server = std::move(server)]() mutable -> future<> {
            auto s = co_await server.accept();
            auto alpn = co_await tls::get_selected_alpn_protocol(s.connection);
            BOOST_CHECK(alpn.has_value());
            BOOST_CHECK_EQUAL(*alpn, "h2");
            co_return;
        },
        [addr]() mutable -> future<> {
            tls::credentials_builder b;
            co_await b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM);
            tls::tls_options client_opts{.alpn_protocols = {"hx", "h2"}};
            auto c = co_await tls::connect(b.build_certificate_credentials(), addr, client_opts);
            auto alpn = co_await tls::get_selected_alpn_protocol(c);
            BOOST_CHECK(alpn.has_value());
            BOOST_CHECK_EQUAL(*alpn, "h2");
            co_return;
        }
    );
    co_return;
}

class https_server {
    const sstring _cert;
    const std::string _addr = "127.0.0.1";
    process _process;
    uint16_t _port;

    static process spawn(const std::string& addr, const sstring& key, const sstring& cert) {
        auto httpd = boost::dll::program_location().parent_path() / "https-server.py";
        const std::vector<sstring> argv{
          "httpd",
          "--server", fmt::format("{}:{}", addr, 0),
          "--key", key,
          "--cert", cert,
        };
        return spawn_process(httpd.string(), {.argv = argv}).get();
    }

    // https-server.py picks an available port and listens on it. when it is
    // ready to serve, it prints out the listening port. without hardwiring to
    // a fixed port, we are able to run multiple tests in parallel.
    static uint16_t read_port(process& process) {
        using consumption_result_type = typename input_stream<char>::consumption_result_type;
        using stop_consuming_type = typename consumption_result_type::stop_consuming_type;
        using tmp_buf = stop_consuming_type::tmp_buf;
        struct consumer {
            future<consumption_result_type> operator()(tmp_buf buf) {
                if (auto newline = std::find(buf.begin(), buf.end(), '\n'); newline != buf.end()) {
                    size_t consumed = newline - buf.begin();
                    line += std::string_view(buf.get(), consumed);
                    buf.trim_front(consumed);
                    return make_ready_future<consumption_result_type>(stop_consuming_type(std::move(buf)));
                } else {
                    line += std::string_view(buf.get(), buf.size());
                    return make_ready_future<consumption_result_type>(stop_consuming_type({}));
                }
            }
            std::string line;
        };
        auto reader = ::make_shared<consumer>();
        process.cout().consume(*reader).get();
        return std::stoul(reader->line);
    }

public:
    https_server(const std::string& ca = "mtls_ca")
        : _cert(certfile(fmt::format("{}.crt", ca)))
        , _process(spawn(_addr, certfile(fmt::format("{}.key", ca)), _cert))
        , _port(read_port(_process))
    {}
    ~https_server() {
        _process.terminate();
        _process.wait().discard_result().get();
    }
    const sstring& cert() const {
        return _cert;
    }
    socket_address addr() const {
        return ipv4_addr(_addr, _port);
    }
    sstring name() const {
        // should be identical to the one passed as the "-addext" option when
        // generating the cert.
        return "127.0.0.1";
    }
};

SEASTAR_THREAD_TEST_CASE(test_simple_x509_client_with_local_server,
                         *enable_if_without_networking()) {
    auto certs = ::make_shared<tls::certificate_credentials>();
    https_server server;
    certs->set_x509_trust_file(server.cert(), tls::x509_crt_format::PEM).get();
    connect_to_ssl_addr(certs, server.addr(), server.name()).get();
}

SEASTAR_THREAD_TEST_CASE(test_x509_client_with_builder) {
    tls::credentials_builder b;
    https_server server;
    b.set_x509_trust_file(server.cert(), tls::x509_crt_format::PEM).get();
    connect_to_ssl_addr(b.build_certificate_credentials(), server.addr()).get();
}

SEASTAR_THREAD_TEST_CASE(test_x509_client_with_builder_multiple) {
    tls::credentials_builder b;
    https_server server;
    b.set_x509_trust_file(server.cert(), tls::x509_crt_format::PEM).get();
    auto creds = b.build_certificate_credentials();
    auto addr = server.addr();
    parallel_for_each(std::views::iota(0, 20), [creds, addr](auto i) {
        return connect_to_ssl_addr(creds, addr);
    }).get();
}

SEASTAR_THREAD_TEST_CASE(test_x509_client_with_priority_strings) {
    if (!using_gnutls()) {
        // GnuTLS priority strings are not applicable to OpenSSL
        return;
    }
    static std::vector<sstring> prios( {
        "NORMAL:+ARCFOUR-128", // means normal ciphers plus ARCFOUR-128.
        "SECURE128:-VERS-SSL3.0:+COMP-DEFLATE", // means that only secure ciphers are enabled, SSL3.0 is disabled, and libz compression enabled.
        "SECURE256:+SECURE128",
        "NORMAL:%COMPAT",
        "NORMAL:-MD5",
        "NONE:+VERS-TLS-ALL:+MAC-ALL:+RSA:+AES-256-GCM:+SIGN-ALL:+COMP-NULL:+GROUP-EC-ALL",
        "NORMAL:+ARCFOUR-128",
        "SECURE128:-VERS-TLS1.0:+COMP-DEFLATE",
        "SECURE128:+SECURE192:-VERS-TLS-ALL:+VERS-TLS1.2"
    });
    tls::credentials_builder b;
    https_server server;
    b.set_x509_trust_file(server.cert(), tls::x509_crt_format::PEM).get();
    auto addr = server.addr();
    do_for_each(prios, [&b, addr](const sstring& prio) {
        b.set_priority_string(prio);
        return connect_to_ssl_addr(b.build_certificate_credentials(), addr);
    }).get();
}

SEASTAR_THREAD_TEST_CASE(test_x509_client_with_priority_strings_fail) {
    if (!using_gnutls()) {
        // GnuTLS priority strings are not applicable to OpenSSL
        return;
    }
    static std::vector<sstring> prios( { "NONE",
        "NONE:+CURVE-SECP256R1"
    });
    tls::credentials_builder b;
    https_server server;
    b.set_x509_trust_file(server.cert(), tls::x509_crt_format::PEM).get();
    auto addr = server.addr();
    do_for_each(prios, [&b, addr](const sstring& prio) {
        b.set_priority_string(prio);
        try {
            return connect_to_ssl_addr(b.build_certificate_credentials(), addr).then([] {
                BOOST_FAIL("Expected exception");
            }).handle_exception([](auto ep) {
                // ok.
            });
        } catch (...) {
            // also ok
        }
        return make_ready_future<>();
    }).get();
}

SEASTAR_TEST_CASE(test_failed_connect) {
    tls::credentials_builder b;
    (void)b.set_system_trust();
    return connect_to_ssl_addr(b.build_certificate_credentials(), ipv4_addr()).handle_exception([](auto) {});
}

SEASTAR_TEST_CASE(test_non_tls) {
    ::listen_options opts;
    opts.reuse_address = true;
    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = server_socket(seastar::listen(addr, opts));

    auto c = server.accept();

    tls::credentials_builder b;
    (void)b.set_system_trust();

    auto f = connect_to_ssl_addr(b.build_certificate_credentials(), addr);


    return c.then([f = std::move(f)](accept_result ar) mutable {
        ::connected_socket s = std::move(ar.connection);
        std::cerr << "Established connection" << std::endl;
        auto sp = std::make_unique<::connected_socket>(std::move(s));
        timer<> t([s = std::ref(*sp)] {
            std::cerr << "Killing server side" << std::endl;
            s.get() = ::connected_socket();
        });
        t.arm(timer<>::clock::now() + std::chrono::seconds(5));
        return std::move(f).finally([t = std::move(t), sp = std::move(sp)] {});
    }).handle_exception([server = std::move(server)](auto ep) {
        std::cerr << "Got expected exception" << std::endl;
    });
}

SEASTAR_THREAD_TEST_CASE(test_error_category_instance) {
    // Errors thrown by the TLS layer must carry the exact category instance
    // that tls::error_category() returns: std::error_category compares by
    // object identity, so a second instance of the same category class never
    // compares equal (issue #3562).
    tls::credentials_builder b;
    b.set_x509_key(tls::blob("garbage"), tls::blob("garbage"), tls::x509_crt_format::PEM);
    try {
        b.build_certificate_credentials();
        BOOST_FAIL("expected an exception parsing garbage certificates");
    } catch (const std::system_error& e) {
        BOOST_REQUIRE(e.code().category() == tls::error_category());
    }
}

SEASTAR_TEST_CASE(test_abort_accept_before_handshake) {
    auto certs = ::make_shared<tls::server_credentials>(::make_shared<tls::dh_params>());
    return certs->set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).then([certs] {
        ::listen_options opts;
        opts.reuse_address = true;
        auto addr = ::make_ipv4_address( {0x7f000001, 4712});
        auto server = server_socket(tls::listen(certs, addr, opts));
        auto c = server.accept();
        BOOST_CHECK(!c.available()); // should not be finished

        server.abort_accept();

        return c.then([](auto) { BOOST_FAIL("Should not reach"); }).handle_exception([](auto) {
            // ok
        }).finally([server = std::move(server)] {});
    });
}

SEASTAR_TEST_CASE(test_abort_accept_after_handshake) {
    return async([] {
        auto certs = ::make_shared<tls::server_credentials>(::make_shared<tls::dh_params>());
        certs->set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();

        ::listen_options opts;
        opts.reuse_address = true;
        auto addr = ::make_ipv4_address( {0x7f000001, 4712});
        auto server = tls::listen(certs, addr, opts);
        auto sa = server.accept();

        tls::credentials_builder b;
        b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();

        auto c = tls::connect(b.build_certificate_credentials(), addr).get();
        auto s = sa.get();
        server.abort_accept(); // should not affect the socket we got.
        auto out = c.output();
        auto in = s.connection.input();

        out.write("apa").get();
        auto f = out.flush();
        auto buf = in.read().get();
        f.get();
        BOOST_CHECK(sstring(buf.begin(), buf.end()) == "apa");

        out.close().get();
        in.close().get();
    });
}

SEASTAR_TEST_CASE(test_abort_accept_on_server_before_handshake) {
    return async([] {
        ::listen_options opts;
        opts.reuse_address = true;
        auto addr = ::make_ipv4_address( {0x7f000001, 4712});
        auto server = server_socket(seastar::listen(addr, opts));
        auto sa = server.accept();

        tls::credentials_builder b;
        b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();

        auto creds = b.build_certificate_credentials();
        auto f = tls::connect(creds, addr);

        server.abort_accept();
        try {
            sa.get();
        } catch (...) {
        }
        server = {};

        try {
            // the connect as such should succeed, but the handshare following it
            // should not.
            auto c = f.get();
            auto out = c.output();
            out.write("apa").get();
            out.flush().get();
            out.close().get();

            BOOST_FAIL("Expected exception");
        } catch (...) {
            // ok
        }
    });
}


struct streams {
    ::connected_socket s;
    input_stream<char> in;
    output_stream<char> out;

    // note: using custom output_stream, because we don't want polled flush
    streams(::connected_socket cs) : s(std::move(cs)), in(s.input()), out(s.output().detach(), 8192)
    {}
};

static const sstring message = "hej lilla fisk du kan dansa fint";

class echoserver {
    ::server_socket _socket;
    ::shared_ptr<tls::server_credentials> _certs;
    seastar::gate _gate;
    bool _stopped = false;
    size_t _size;
    std::exception_ptr _ex;
public:
    echoserver(size_t message_size, bool use_dh_params = true)
            : _certs(
                    use_dh_params
                        ? ::make_shared<tls::server_credentials>(::make_shared<tls::dh_params>())
                        : ::make_shared<tls::server_credentials>()
                    )
            , _size(message_size)
    {}

    future<> listen(socket_address addr, sstring crtfile, sstring keyfile, tls::client_auth ca = tls::client_auth::NONE, sstring trust = {}) {
        _certs->set_client_auth(ca);
        auto f = _certs->set_x509_key_file(crtfile, keyfile, tls::x509_crt_format::PEM);
        if (!trust.empty()) {
            f = f.then([this, trust = std::move(trust)] {
                return _certs->set_x509_trust_file(trust, tls::x509_crt_format::PEM);
            });
        }
        return f.then([this, addr] {
            ::listen_options opts;
            opts.reuse_address = true;

            _socket = tls::listen(_certs, addr, opts);

            (void)try_with_gate(_gate, [this] {
                return _socket.accept().then([this](accept_result ar) {
                    ::connected_socket s = std::move(ar.connection);
                    auto strms = ::make_lw_shared<streams>(std::move(s));
                    return repeat([strms, this]() {
                        return strms->in.read_exactly(_size).then([strms](temporary_buffer<char> buf) {
                            if (buf.empty()) {
                                return make_ready_future<stop_iteration>(stop_iteration::yes);
                            }
                            sstring tmp(buf.begin(), buf.end());
                            return strms->out.write(tmp).then([strms]() {
                                return strms->out.flush();
                            }).then([] {
                                return make_ready_future<stop_iteration>(stop_iteration::no);
                            });
                        });
                    }).finally([strms]{
                        return strms->out.close();
                    }).finally([strms]{});
                }).handle_exception([this](auto ep) {
                    if (_stopped) {
                        return make_ready_future<>();
                    }
                    _ex = ep;
                    return make_ready_future<>();
                });
            }).handle_exception_type([] (const gate_closed_exception&) {/* ignore */});
            return make_ready_future<>();
        });
    }

    future<> stop() {
        _stopped = true;
        _socket.abort_accept();
        return _gate.close().handle_exception([this] (std::exception_ptr ignored) {
            if (_ex) {
                std::rethrow_exception(_ex);
            }
        });
    }
};

// Run the client side of the echo test: connect to the server and exchange
// the message `loops` times, verifying every echo.
//
// Always closes the output stream; an error from echoing takes precedence
// over one thrown by close() (verification errors are reported by close(),
// which waits for the flush to actually happen).
static future<> echo_client_session(::shared_ptr<sstring> msg,
                                    ::shared_ptr<tls::certificate_credentials> certs,
                                    socket_address addr,
                                    const sstring& name,
                                    int loops,
                                    bool do_read)
{
    auto s = co_await tls::connect(certs, addr, tls::tls_options{.server_name = name});
    auto strms = ::make_lw_shared<streams>(std::move(s));

    auto echo = [strms, msg, loops]() -> future<> {
        for (auto i = 0; i < loops; i++) {
            co_await strms->out.write(*msg);
            co_await strms->out.flush();
            auto buf = co_await strms->in.read_exactly(msg->size());
            if (buf.empty()) {
                throw std::runtime_error("Unexpected EOF");
            }
            sstring tmp(buf.begin(), buf.end());
            BOOST_CHECK(*msg == tmp);
        }
    };

    co_await echo().finally([do_read, strms]() -> future<> {
        return do_read ? strms->out.close() : make_ready_future<>();
    });
}

static future<> run_echo_test(sstring message,
                int loops,
                sstring trust,
                sstring name,
                sstring crt = certfile("test.crt"),
                sstring key = certfile("test.key"),
                tls::client_auth ca = tls::client_auth::NONE,
                sstring client_crt = {},
                sstring client_key = {},
                bool do_read = true,
                bool use_dh_params = true,
                tls::dn_callback distinguished_name_callback = {}
)
{
    static const auto port = 4711;

    auto msg = ::make_shared<sstring>(std::move(message));
    auto certs = ::make_shared<tls::certificate_credentials>();
    auto server = ::make_shared<seastar::sharded<echoserver>>();
    auto addr = ::make_ipv4_address( {0x7f000001, port});

    SEASTAR_ASSERT(do_read || loops == 1);

    if (!client_crt.empty() && !client_key.empty()) {
        co_await certs->set_x509_key_file(client_crt, client_key, tls::x509_crt_format::PEM);
        if (distinguished_name_callback) {
            certs->set_dn_verification_callback(std::move(distinguished_name_callback));
        }
    }
    co_await certs->set_x509_trust_file(trust, tls::x509_crt_format::PEM);

    co_await [=]() -> future<> {
        co_await server->start(msg->size(), use_dh_params);
        sstring server_trust;
        if (ca != tls::client_auth::NONE) {
            server_trust = trust;
        }
        co_await server->invoke_on_all(&echoserver::listen, addr, crt, key, ca, server_trust);
        co_await echo_client_session(msg, certs, addr, name, loops, do_read);
    }().finally([server] {
        return server->stop();
    });
}

/*
 * Certificates:
 *
 * make -f tests/unit/mkcert.gmk domain=scylladb.org server=test
 *
 * ->   test.crt
 *      test.csr
 *      catest.pem
 *      catest.key
 *
 * catest == snakeoil root authority for these self-signed certs
 *
 */
SEASTAR_TEST_CASE(test_simple_x509_client_server) {
    // Make sure we load our own auth trust pem file, otherwise our certs
    // will not validate
    // Must match expected name with cert CA or give empty name to ignore
    // server name
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org");
}

SEASTAR_TEST_CASE(test_simple_x509_client_server_again) {
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org");
}

// Test #769 - do not set dh_params in server certs - let gnutls negotiate.
SEASTAR_TEST_CASE(test_simple_server_default_dhparams) {
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org",
        certfile("test.crt"), certfile("test.key"), tls::client_auth::NONE,
        {}, {}, true, /* use_dh_params */ false
    );
}

SEASTAR_TEST_CASE(test_x509_client_server_cert_validation_fail) {
    // Load a real trust authority here, which our certs are _not_ signed with.
    return run_echo_test(message, 1, certfile("tls-ca-bundle.pem"), {}).then([] {
            BOOST_FAIL("Should have gotten validation error");
    }).handle_exception([](auto ep) {
        try {
            std::rethrow_exception(ep);
        } catch (tls::verification_error& e) {
            // Verify exception contains info on subject/issuer
            BOOST_REQUIRE_NE(sstring(e.what()).find("Issuer"), sstring::npos);
            BOOST_REQUIRE_NE(sstring(e.what()).find("Subject"), sstring::npos);
            // ok.
        } catch (...) {
            BOOST_FAIL("Unexpected exception");
        }
    });
}

SEASTAR_TEST_CASE(test_x509_client_server_cert_validation_fail_name) {
    // Use trust store with our signer, but wrong host name
    return run_echo_test(message, 1, certfile("tls-ca-bundle.pem"), "nils.holgersson.gov").then([] {
            BOOST_FAIL("Should have gotten validation error");
    }).handle_exception([](auto ep) {
        try {
            std::rethrow_exception(ep);
        } catch (tls::verification_error&) {
            // ok.
        } catch (...) {
            BOOST_FAIL("Unexpected exception");
        }
    });
}

SEASTAR_TEST_CASE(test_large_message_x509_client_server) {
    // Make sure we load our own auth trust pem file, otherwise our certs
    // will not validate
    // Must match expected name with cert CA or give empty name to ignore
    // server name
    sstring msg = uninitialized_string(512 * 1024);
    for (size_t i = 0; i < msg.size(); ++i) {
        msg[i] = '0' + char(i % 30);
    }
    return run_echo_test(std::move(msg), 20, certfile("catest.pem"), "test.scylladb.org");
}

SEASTAR_TEST_CASE(test_simple_x509_client_server_fail_client_auth) {
    // Make sure we load our own auth trust pem file, otherwise our certs
    // will not validate
    // Must match expected name with cert CA or give empty name to ignore
    // server name
    // Server will require certificate auth. We supply none, so should fail connection
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org", certfile("test.crt"), certfile("test.key"), tls::client_auth::REQUIRE).then([] {
        BOOST_FAIL("Expected exception");
    }).handle_exception([](auto ep) {
        // ok.
    });
}

SEASTAR_TEST_CASE(test_simple_x509_client_server_client_auth) {
    // Make sure we load our own auth trust pem file, otherwise our certs
    // will not validate
    // Must match expected name with cert CA or give empty name to ignore
    // server name
    // Server will require certificate auth. We supply one, so should succeed with connection
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org", certfile("test.crt"), certfile("test.key"), tls::client_auth::REQUIRE, certfile("test.crt"), certfile("test.key"));
}

SEASTAR_TEST_CASE(test_simple_x509_client_server_client_auth_with_dn_callback) {
    // In addition to the above test, the certificate's subject and issuer
    // Distinguished Names (DNs) will be checked for the occurrence of a specific
    // substring (in this case, the test.scylladb.org url)
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org", certfile("test.crt"), certfile("test.key"), tls::client_auth::REQUIRE, certfile("test.crt"), certfile("test.key"), true, true, [](tls::session_type t, sstring subject, sstring issuer) {
        BOOST_REQUIRE(t == tls::session_type::CLIENT);
        BOOST_REQUIRE(subject.find("test.scylladb.org") != sstring::npos);
        BOOST_REQUIRE(issuer.find("test.scylladb.org") != sstring::npos);
    });
}

SEASTAR_TEST_CASE(test_simple_x509_client_server_client_auth_dn_callback_fails) {
    // Test throwing an exception from within the Distinguished Names callback
    return run_echo_test(message, 20, certfile("catest.pem"), "test.scylladb.org", certfile("test.crt"), certfile("test.key"), tls::client_auth::REQUIRE, certfile("test.crt"), certfile("test.key"), true, true, [](tls::session_type, sstring, sstring) {
        throw tls::verification_error("to test throwing from within the callback");
    }).then([] {
        BOOST_FAIL("Should have gotten a verification_error exception");
    }).handle_exception([](auto) {
        // ok.
    });
}

// Test that when a TLS server rejects a client certificate (bad CA), it sends a
// proper TLS fatal alert to the client rather than silently dropping the
// connection. This test reproduces issue #3516, where the server dropped the
// connection without sending an alert, so the client would see EOF instead of
// an exception. After the fix, the client receives a std::system_error wrapping
// GNUTLS_E_FATAL_ALERT_RECEIVED.
SEASTAR_THREAD_TEST_CASE(test_server_sends_alert_for_bad_client_cert) {
    if (!using_gnutls()) {
        return;
    }

    // Server: requires client auth but has NO trust file. Without trusted CAs
    // loaded, GnuTLS does not include a certificate_authorities extension in the
    // CertificateRequest message, so the client sends its certificate
    // unconditionally and the TLS handshake completes. Then Seastar's
    // post-handshake verify() call finds the cert untrusted (no trust anchors)
    // and rejects it. This exercises the verify_and_send_alert() path added by
    // the fix, which was previously missing for the server-side (post-handshake)
    // cert verification code path.
    auto server_creds = [] {
        tls::credentials_builder b;
        b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
        // Intentionally no set_x509_trust_file(): GnuTLS then accepts any cert
        // during the handshake, and Seastar's post-handshake verify() rejects it.
        b.set_client_auth(tls::client_auth::REQUIRE);
        return b.build_server_credentials();
    }();

    // Client: presents other.crt and trusts catest.pem so it accepts the server's
    // cert. The specific client cert used doesn't matter for triggering the bug;
    // any cert will be rejected by the server since it has no trust anchors.
    auto client_creds = [] {
        tls::credentials_builder b;
        b.set_x509_key_file(certfile("other.crt"), certfile("other.key"), tls::x509_crt_format::PEM).get();
        b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
        return b.build_certificate_credentials();
    }();

    listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address({0x7f000001, 4712});
    auto server = tls::listen(server_creds, addr, opts);

    auto sa = server.accept();
    auto c = tls::connect(client_creds, addr).get();
    auto s = sa.get();

    auto server_in = s.connection.input();
    auto client_in = c.input();

    // Both reads must be started before any .get() call so the TLS handshake
    // can proceed cooperatively on both sides. The server completes the
    // handshake, then post-handshake verifies the client cert, finds it
    // untrusted (no trusted CAs on the server), and rejects it.
    auto server_read = server_in.read();
    auto client_read = client_in.read();

    // The server should reject the untrusted client certificate.
    try {
        server_read.get();
        BOOST_FAIL("Server should have thrown tls::verification_error");
    } catch (tls::verification_error&) {
        // expected
    }

    // The client should receive a TLS fatal alert (GNUTLS_E_FATAL_ALERT_RECEIVED),
    // reported as std::system_error with "alert" in the message. An EOF would
    // return an empty buffer without throwing; any other system error would have
    // a different message. Either outcome means the fix is not working.
    try {
        client_read.get();
        BOOST_FAIL("Client should have received a TLS alert exception, not EOF or data");
    } catch (std::system_error& e) {
        BOOST_CHECK_MESSAGE(std::string(e.what()).find("alert") != std::string::npos,
            std::string("Expected a TLS alert error, got: ") + e.what());
    } catch (...) {
        BOOST_FAIL("Expected std::system_error for TLS alert, got a different exception type");
    }

    try { client_in.close().get(); } catch (...) {}
    try { server_in.close().get(); } catch (...) {}
}

// A more natural variant of the above: the server has a proper trust store
// (catest.pem) and the client presents a certificate signed by the wrong CA
// (other.crt, signed by caother.pem). GnuTLS detects the CA mismatch during
// the handshake itself and rejects it with an alert rather than going through
// Seastar's post-handshake verify path. Either way, the important property is
// the same: the client receives a TLS alert rather than an abrupt EOF.
SEASTAR_THREAD_TEST_CASE(test_server_sends_alert_for_wrong_ca_client_cert) {
    if (!using_gnutls()) {
        return;
    }

    // Server: requires client auth and trusts catest.pem.
    auto server_creds = [] {
        tls::credentials_builder b;
        b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
        b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
        b.set_client_auth(tls::client_auth::REQUIRE);
        return b.build_server_credentials();
    }();

    // Client: presents other.crt which is signed by caother.pem (NOT trusted
    // by the server), but trusts catest.pem so it accepts the server's cert.
    auto client_creds = [] {
        tls::credentials_builder b;
        b.set_x509_key_file(certfile("other.crt"), certfile("other.key"), tls::x509_crt_format::PEM).get();
        b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
        return b.build_certificate_credentials();
    }();

    listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address({0x7f000001, 4712});
    auto server = tls::listen(server_creds, addr, opts);

    auto sa = server.accept();
    auto c = tls::connect(client_creds, addr).get();
    auto s = sa.get();

    auto server_in = s.connection.input();
    auto client_in = c.input();

    // Both reads must be in flight before any .get() so the handshake can
    // proceed cooperatively on both sides.
    auto server_read = server_in.read();
    auto client_read = client_in.read();

    // The server rejects the client certificate (wrong CA). The exact exception
    // type depends on where in the handshake the rejection occurs.
    try {
        server_read.get();
        BOOST_FAIL("Server should have thrown an exception");
    } catch (std::exception&) {
        // expected
    }

    // The client must receive a TLS alert (GNUTLS_E_FATAL_ALERT_RECEIVED),
    // reported as std::system_error with "alert" in the message. An EOF would
    // return an empty buffer without throwing; any other system error would have
    // a different message. Either outcome means the fix is not working.
    try {
        client_read.get();
        BOOST_FAIL("Client should have received a TLS alert exception, not EOF or data");
    } catch (std::system_error& e) {
        BOOST_CHECK_MESSAGE(std::string(e.what()).find("alert") != std::string::npos,
            std::string("Expected a TLS alert error, got: ") + e.what());
    } catch (...) {
        BOOST_FAIL("Expected std::system_error for TLS alert, got a different exception type");
    }

    try { client_in.close().get(); } catch (...) {}
    try { server_in.close().get(); } catch (...) {}
}

SEASTAR_TEST_CASE(test_many_large_message_x509_client_server) {
    // Make sure we load our own auth trust pem file, otherwise our certs
    // will not validate
    // Must match expected name with cert CA or give empty name to ignore
    // server name
    sstring msg = uninitialized_string(4 * 1024 * 1024);
    for (size_t i = 0; i < msg.size(); ++i) {
        msg[i] = '0' + char(i % 30);
    }
    // Sending a huge-ish message a and immediately closing the session (see params)
    // provokes case where tls::vec_push entered race and asserted on broken IO state
    // machine.
    auto range = std::views::iota(0, 20);
    return do_for_each(range, [msg = std::move(msg)](auto) {
        return run_echo_test(std::move(msg), 1, certfile("catest.pem"), "test.scylladb.org", certfile("test.crt"), certfile("test.key"), tls::client_auth::NONE, {}, {}, false);
    });
}

SEASTAR_THREAD_TEST_CASE(test_close_timout) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_dh_level();
    b.set_system_trust().get();

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    semaphore sem(0);

    class my_loopback_connected_socket_impl : public loopback_connected_socket_impl {
    public:
        semaphore& _sem;
        bool _close = false;

        my_loopback_connected_socket_impl(semaphore& s, lw_shared_ptr<loopback_buffer> tx, lw_shared_ptr<loopback_buffer> rx)
            : loopback_connected_socket_impl(tx, rx)
            , _sem(s)
        {}
        ~my_loopback_connected_socket_impl() {
            _sem.signal();
        }
        class my_sink_impl : public data_sink_impl {
        public:
            data_sink _sink;
            my_loopback_connected_socket_impl& _impl;
            promise<> _p;
            my_sink_impl(data_sink sink, my_loopback_connected_socket_impl& impl)
                : _sink(std::move(sink))
                , _impl(impl)
            {}
            future<> flush() override {
                return _sink.flush();
            }
#if SEASTAR_API_LEVEL >= 9
            future<> put(std::span<temporary_buffer<char>> bufs) override {
                std::vector<temporary_buffer<char>> stable_bufs(std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end()));
                if (!std::exchange(_impl._close, false)) {
                    return _sink.put(std::move(stable_bufs));
                }

                return _p.get_future().then([this, bufs = std::move(stable_bufs)] () mutable {
                    return put(std::span(bufs));
                });
            }
#else
            using data_sink_impl::put;
            future<> put(net::packet p) override {
                if (std::exchange(_impl._close, false)) {
                    return _p.get_future().then([this, p = std::move(p)]() mutable {
                        return put(std::move(p));
                    });
                }
                return _sink.put(std::move(p));
            }
#endif
            future<> close() override {
                _p.set_value();
                return make_ready_future<>();
            }
        };
        data_sink sink() override {
            return data_sink(std::make_unique<my_sink_impl>(loopback_connected_socket_impl::sink(), *this));
        }
    };

    auto constexpr iterations = 500;

    for (int i = 0; i < iterations; ++i) {
        auto b1 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
        auto b2 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);
        auto ssi = std::make_unique<my_loopback_connected_socket_impl>(sem, b1, b2);
        auto csi = std::make_unique<my_loopback_connected_socket_impl>(sem, b2, b1);

        auto& ssir = *ssi;
        auto& csir = *csi;

        auto ss = tls::wrap_server(serv, connected_socket(std::move(ssi))).get();
        auto cs = tls::wrap_client(creds, connected_socket(std::move(csi))).get();

        auto os = cs.output().detach();
        auto is = ss.input();

        auto f1 = os.put(temporary_buffer<char>(10));
        auto f2 = is.read();
        f1.get();
        f2.get();

        // block further writes
        ssir._close = true;
        csir._close = true;
    }

    sem.wait(2 * iterations).get();
}

SEASTAR_THREAD_TEST_CASE(test_reload_certificates) {
    tmpdir tmp;

    namespace fs = std::filesystem;

    // copy the wrong certs. We don't trust these
    // blocking calls, but this is a test and seastar does not have a copy
    // util and I am lazy...
    fs::copy_file(certfile("other.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("other.key"), tmp.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    std::unordered_set<sstring> changed;
    promise<> p;

    tls::credentials_builder b;
    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_dh_level();

    auto certs = b.build_reloadable_server_credentials([&](const std::unordered_set<sstring>& files, std::exception_ptr ep) {
        if (ep) {
            return;
        }
        changed.insert(files.begin(), files.end());
        if (changed.count(cert) && changed.count(key)) {
            p.set_value();
        }
    }).get();

    ::listen_options opts;
    opts.reuse_address = true;
    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(certs, addr, opts);

    tls::credentials_builder b2;
    b2.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();

    {
        auto sa = server.accept();
        auto c = tls::connect(b2.build_certificate_credentials(), addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);

        try {
            out.write("apa").get();
            auto f = out.flush();
            auto f2 = in.read();

            try {
                f.get();
                BOOST_FAIL("should not reach");
            } catch (tls::verification_error&) {
                // ok
            }
            try {
                out.close().get();
            } catch (...) {
            }

            try {
                f2.get();
                BOOST_FAIL("should not reach");
            } catch (...) {
                // ok
            }
            try {
                in.close().get();
            } catch (...) {
            }
        } catch (tls::verification_error&) {
            // ok
        }
    }

    // copy the right (trusted) certs over the old ones.
    fs::copy_file(certfile("test.crt"), tmp.path() / "test0.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test0.key");

    rename_file((tmp.path() / "test0.crt").native(), (tmp.path() / "test.crt").native()).get();
    rename_file((tmp.path() / "test0.key").native(), (tmp.path() / "test.key").native()).get();

    p.get_future().get();

    // now it should work
    {
        auto sa = server.accept();
        auto c = tls::connect(b2.build_certificate_credentials(), addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);

        out.write("apa").get();
        auto f = out.flush();
        auto buf = in.read().get();
        f.get();
        out.close().get();
        in.read().get(); // ignore - just want eof
        in.close().get();

        BOOST_CHECK_EQUAL(sstring(buf.begin(), buf.end()), "apa");
    }
}

SEASTAR_THREAD_TEST_CASE(test_reload_broken_certificates) {
    tmpdir tmp;

    namespace fs = std::filesystem;

    fs::copy_file(certfile("test.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    std::unordered_set<sstring> changed;
    promise<> p;

    tls::credentials_builder b;
    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_dh_level();

    queue<std::exception_ptr> q(10);

    auto certs = b.build_reloadable_server_credentials([&](const std::unordered_set<sstring>& files, std::exception_ptr ep) {
        if (ep) {
            q.push(std::move(ep));
            return;
        }
        changed.insert(files.begin(), files.end());
        if (changed.count(cert) && changed.count(key)) {
            p.set_value();
        }
    }).get();

    // very intentionally use blocking calls. We want all our modifications to happen
    // before any other continuation is allowed to process.

    fs::remove(cert);
    fs::remove(key);

    std::ofstream(cert.c_str()) << "lala land" << std::endl;
    std::ofstream(key.c_str()) << "lala land" << std::endl;

    // should get one or two exceptions
    q.pop_eventually().get();

    fs::remove(cert);
    fs::remove(key);

    fs::copy_file(certfile("test.crt"), cert);
    fs::copy_file(certfile("test.key"), key);

    // now it should reload
    p.get_future().get();
}

using namespace std::chrono_literals;

// the same as previous test, but we set a big tolerance for
// reload errors, and verify that either our scheduling/fs is
// super slow, or we got through the changes without failures.
SEASTAR_THREAD_TEST_CASE(test_reload_tolerance) {
    tmpdir tmp;

    namespace fs = std::filesystem;

    fs::copy_file(certfile("test.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    std::unordered_set<sstring> changed;
    promise<> p;

    tls::credentials_builder b;
    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_dh_level();

    int nfails = 0;

    // use 5s tolerance - this should ensure we don't generate any errors.
    auto certs = b.build_reloadable_server_credentials([&](const std::unordered_set<sstring>& files, std::exception_ptr ep) {
        if (ep) {
            ++nfails;
            return;
        }
        changed.insert(files.begin(), files.end());
        if (changed.count(cert) && changed.count(key)) {
            p.set_value();
        }
    }, std::chrono::milliseconds(5000)).get();

    // very intentionally use blocking calls. We want all our modifications to happen
    // before any other continuation is allowed to process.

    auto start = std::chrono::system_clock::now();

    fs::remove(cert);
    fs::remove(key);

    std::ofstream(cert.c_str()) << "lala land" << std::endl;
    std::ofstream(key.c_str()) << "lala land" << std::endl;

    fs::remove(cert);
    fs::remove(key);

    fs::copy_file(certfile("test.crt"), cert);
    fs::copy_file(certfile("test.key"), key);

    // now it should reload
    p.get_future().get();

    auto end = std::chrono::system_clock::now();

    SEASTAR_ASSERT(nfails == 0 || (end - start) > 4s);
}

SEASTAR_THREAD_TEST_CASE(test_reload_by_move) {
    tmpdir tmp;
    tmpdir tmp2;

    namespace fs = std::filesystem;

    fs::copy_file(certfile("test.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test.key");
    fs::copy_file(certfile("test.crt"), tmp2.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp2.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    auto cert2 = (tmp2.path() / "test.crt").native();
    auto key2 = (tmp2.path() / "test.key").native();

    std::unordered_set<sstring> changed;
    promise<> p;

    tls::credentials_builder b;
    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_dh_level();

    int nfails = 0;

    // use 5s tolerance - this should ensure we don't generate any errors.
    auto certs = b.build_reloadable_server_credentials([&](const std::unordered_set<sstring>& files, std::exception_ptr ep) {
        if (ep) {
            ++nfails;
            return;
        }
        changed.insert(files.begin(), files.end());
        if (changed.count(cert) && changed.count(key)) {
            p.set_value();
        }
    }, std::chrono::milliseconds(5000)).get();

    // very intentionally use blocking calls. We want all our modifications to happen
    // before any other continuation is allowed to process.

    fs::remove(cert);
    fs::remove(key);

    // deletes should _not_ cause errors/reloads
    try {
        with_timeout(std::chrono::steady_clock::now() + 3s, p.get_future()).get();
        BOOST_FAIL("should not reach");
    } catch (timed_out_error&) {
        // ok
    }

    BOOST_REQUIRE_EQUAL(changed.size(), 0);

    p = promise();

    fs::rename(cert2, cert);
    fs::rename(key2, key);

    // now it should reload
    p.get_future().get();

    BOOST_REQUIRE_EQUAL(changed.size(), 2);
    changed.clear();

    // again, without delete

    fs::copy_file(certfile("test.crt"), tmp2.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp2.path() / "test.key");

    p = promise();

    fs::rename(cert2, cert);
    fs::rename(key2, key);

    // it should reload here as well.
    p.get_future().get();

    // could get two notifications. but not more.
    for (int i = 0;; ++i) {
        p = promise();
        try {
            with_timeout(std::chrono::steady_clock::now() + 3s, p.get_future()).get();
            SEASTAR_ASSERT(i == 0);
        } catch (timed_out_error&) {
            // ok
            break;
        }
    }
}

SEASTAR_THREAD_TEST_CASE(test_closed_write) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_dh_level();
    b.set_system_trust().get();
    b.set_client_auth(tls::client_auth::REQUIRE);

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    auto check_same_message_two_writes = [](output_stream<char>& out) {
        std::exception_ptr ep1, ep2;

        try {
            out.write("apa").get();
            out.flush().get();
            BOOST_FAIL("should not reach");
        } catch (...) {
            // ok
            ep1 = std::current_exception();
        }

        try {
            out.write("apa").get();
            out.flush().get();
            BOOST_FAIL("should not reach");
        } catch (...) {
            // ok
            ep2 = std::current_exception();
        }

        try {
            std::rethrow_exception(ep1);
        } catch (std::exception& e1) {
            try {
                std::rethrow_exception(ep2);
            } catch (std::exception& e2) {
                BOOST_REQUIRE_EQUAL(std::string(e1.what()), std::string(e2.what()));
                return;
            }
        }

        BOOST_FAIL("should not reach");
    };


    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);
        // close on client end before writing
        out.close().get();

        check_same_message_two_writes(out);
    }

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);

        out.write("apa").get();
        auto f = out.flush();
        in.read().get();
        f.get();

        // close on server end before writing
        in.close().get();
        s.connection.shutdown_input();
        s.connection.shutdown_output();

        // we won't get broken pipe until
        // after a while (tm)
        for (;;) {
            try {
                out.write("apa").get();
                out.flush().get();
            } catch (...) {
                break;
            }
        }

        // now check we get the same message.
        check_same_message_two_writes(out);
    }

}

/*
 * Certificates:
 *
 * make -f tests/unit/mkmtls.gmk domain=scylladb.org server=test
 *
 * ->   mtls_ca.crt
 *      mtls_ca.key
 *      mtls_server.crt
 *      mtls_server.csr
 *      mtls_server.key
 *      mtls_client1.crt
 *      mtls_client1.csr
 *      mtls_client1.key
 *      mtls_client2.crt
 *      mtls_client2.csr
 *      mtls_client2.key
 *
 */
SEASTAR_THREAD_TEST_CASE(test_dn_name_handling) {
    // Connect to server using two different client certificates.
    // Make sure that for every client the server can fetch DN string
    // and the string is correct.
    // The setup consist of several certificates:
    // - CA
    // - mtls_server.crt - server certificate
    // - mtls_client1.crt - first client certificate
    // - mtls_client2.crt - second client certificate
    //
    // The test runs server that uses mtls_server.crt.
    // The server accepts two incoming connections, first one uses mtls_client1.crt
    // and the second one uses mtls_client2.crt. Every client sends a short string
    // that server receives and tries to find it in the DN string.

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});

    auto client1_creds = [] {
        tls::credentials_builder builder;
        builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        builder.set_x509_key_file(certfile("mtls_client1.crt"), certfile("mtls_client1.key"), tls::x509_crt_format::PEM).get();
        return builder.build_certificate_credentials();
    }();

    auto client2_creds = [] {
        tls::credentials_builder builder;
        builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        builder.set_x509_key_file(certfile("mtls_client2.crt"), certfile("mtls_client2.key"), tls::x509_crt_format::PEM).get();
        return builder.build_certificate_credentials();
    }();

    auto server_creds = [] {
        tls::credentials_builder builder;
        builder.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
        builder.set_x509_key_file(certfile("mtls_server.crt"), certfile("mtls_server.key"), tls::x509_crt_format::PEM).get();
        builder.set_client_auth(tls::client_auth::REQUIRE);
        return builder.build_server_credentials();
    }();

    auto fetch_dn = [server_creds, addr] (sstring id, shared_ptr<tls::certificate_credentials> client_cred) {
        listen_options lo{};
        lo.reuse_address = true;
        auto server_sock = tls::listen(server_creds, addr, lo);

        auto sa = server_sock.accept();
        auto c = tls::connect(client_cred, addr).get();
        auto s = sa.get();

        auto in = s.connection.input();
        output_stream<char> out(c.output().detach(), 1024);
        out.write(id).get();

        auto fdn = tls::get_dn_information(s.connection);

        auto fout = out.flush();
        auto fin = in.read();

        fout.get();

        auto dn = fdn.get();
        auto client_id = fin.get();

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();

        auto it = dn->subject.find(sstring(client_id.get(), client_id.size()));
        BOOST_REQUIRE(it != sstring::npos);
    };

    fetch_dn("client1.org", client1_creds);
    fetch_dn("client2.org", client2_creds);
}

SEASTAR_THREAD_TEST_CASE(test_alt_names) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_client_auth(tls::client_auth::REQUIRE);

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();

        auto in = s.connection.input();
        output_stream<char> out(c.output().detach(), 1024);
        out.write("nils").get();

        auto falt_names = tls::get_alt_name_information(s.connection);

        auto fout = out.flush();
        auto fin = in.read();

        fout.get();

        auto alt_names = falt_names.get();
        fin.get();

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();

        auto ensure_alt_name = [&](tls::subject_alt_name_type type, size_t min_count) {
            for (auto& v : alt_names) {
                if (type != v.type) {
                    continue;
                }
                std::visit([&](auto& val) {
                    BOOST_TEST_MESSAGE(fmt::format("Alt name type: {}: {}", int(type), val).c_str());
                }, v.value);
                if (--min_count == 0) {
                    return;
                }
            }
            BOOST_FAIL("Missing " + std::to_string(min_count) + " alt name attributes of type " + std::to_string(int(type)));
        };

        ensure_alt_name(tls::subject_alt_name_type::ipaddress, 1);
        ensure_alt_name(tls::subject_alt_name_type::rfc822name, 2);
        ensure_alt_name(tls::subject_alt_name_type::dnsname, 1);
    }

}

SEASTAR_THREAD_TEST_CASE(test_malformed_alt_names) {
    if (!using_gnutls()) {
        return;
    }
    for (const auto* name : {"oversized_ip_san", "nul_dns_san"}) {
        tls::credentials_builder b;
        b.set_x509_key_file(certfile(fmt::format("{}.crt", name)),
                certfile(fmt::format("{}.key", name)), tls::x509_crt_format::PEM).get();
        auto client_creds = ::make_shared<tls::certificate_credentials>();
        client_creds->set_enable_certificate_verification(false);

        auto tx = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
        auto rx = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);
        auto server = tls::wrap_server(b.build_server_credentials(),
                connected_socket(std::make_unique<loopback_connected_socket_impl>(tx, rx))).get();
        auto client = tls::wrap_client(client_creds,
                connected_socket(std::make_unique<loopback_connected_socket_impl>(rx, tx))).get();
        auto cleanup = defer([&] () noexcept {
            server.shutdown_input();
            server.shutdown_output();
            client.shutdown_input();
            client.shutdown_output();
        });

        auto in = server.input();
        auto out = client.output();
        auto write = out.write("x").then([&] { return out.flush(); });
        BOOST_REQUIRE_EQUAL(in.read_exactly(1).get().size(), 1);
        write.get();
        if (std::string_view(name) == "oversized_ip_san") {
            BOOST_REQUIRE_THROW(tls::get_alt_name_information(client).get(), std::runtime_error);
        } else {
            auto names = tls::get_alt_name_information(client).get();
            BOOST_REQUIRE_EQUAL(names.size(), 1);
            BOOST_REQUIRE(names.front().type == tls::subject_alt_name_type::dnsname);
            BOOST_REQUIRE(std::get<sstring>(names.front().value).empty());
        }
        out.close().get();
        in.close().get();
    }
}

SEASTAR_THREAD_TEST_CASE(test_empty_subject_dn) {
    tls::credentials_builder cb;
    cb.set_x509_key_file(certfile("mtls_client_empty_subject.crt"),
            certfile("mtls_client_empty_subject.key"), tls::x509_crt_format::PEM).get();
    cb.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();

    tls::credentials_builder sb;
    sb.set_x509_key_file(certfile("mtls_server.crt"), certfile("mtls_server.key"), tls::x509_crt_format::PEM).get();
    sb.set_x509_trust_file(certfile("mtls_ca.crt"), tls::x509_crt_format::PEM).get();
    sb.set_client_auth(tls::client_auth::REQUIRE);

    // Without the callback, get_dn_information() is the first to extract the DN.
    for (bool use_callback : {false, true}) {
        auto server_creds = sb.build_server_credentials();
        std::optional<session_dn> callback_dn;
        if (use_callback) {
            server_creds->set_dn_verification_callback([&] (tls::session_type, sstring subject, sstring issuer) {
                callback_dn = session_dn{.subject = std::move(subject), .issuer = std::move(issuer)};
            });
        }

        auto tx = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
        auto rx = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);
        auto server = tls::wrap_server(server_creds,
                connected_socket(std::make_unique<loopback_connected_socket_impl>(tx, rx))).get();
        auto client = tls::wrap_client(cb.build_certificate_credentials(),
                connected_socket(std::make_unique<loopback_connected_socket_impl>(rx, tx))).get();
        auto cleanup = defer([&] () noexcept {
            server.shutdown_input();
            server.shutdown_output();
            client.shutdown_input();
            client.shutdown_output();
        });

        // Asking both sides for the peer's DN also drives the handshake.
        auto [dn, server_dn] = when_all_succeed(tls::get_dn_information(server), tls::get_dn_information(client)).get();
        BOOST_REQUIRE(dn.has_value());
        BOOST_REQUIRE_EQUAL(dn->subject, "");
        BOOST_REQUIRE(dn->issuer.find("redpanda.com") != sstring::npos);

        BOOST_REQUIRE_EQUAL(callback_dn.has_value(), use_callback);
        if (callback_dn) {
            BOOST_REQUIRE_EQUAL(callback_dn->subject, "");
            BOOST_REQUIRE_EQUAL(callback_dn->issuer, dn->issuer);
        }

        auto names = tls::get_alt_name_information(server, {tls::subject_alt_name_type::uri}).get();
        BOOST_REQUIRE_EQUAL(names.size(), 1);
        BOOST_REQUIRE_EQUAL(std::get<sstring>(names.front().value), "spiffe://example.com/client");
    }
}

SEASTAR_THREAD_TEST_CASE(test_peer_certificate_chain_handling) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_client_auth(tls::client_auth::REQUIRE);

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();

        auto in = s.connection.input();
        output_stream<char> out(c.output().detach(), 1024);
        out.write("nils").get();

        auto fscrts = tls::get_peer_certificate_chain(s.connection);
        auto fccrts = tls::get_peer_certificate_chain(c);

        auto fout = out.flush();
        auto fin = in.read();

        fout.get();

        auto scrts = fscrts.get();
        auto ccrts = fccrts.get();
        fin.get();

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();

        auto read_file = [](std::filesystem::path const& path) {
            auto contents = tls::certificate_data(std::filesystem::file_size(path));
            std::ifstream{path, std::ios_base::binary}.read(reinterpret_cast<char *>(contents.data()), contents.size());
            return contents;
        };

        auto expected_leaf = read_file(certfile("test.crt.der"));

        // The chain must contain at least the peer's leaf certificate.
        // OpenSSL may also include additional chain certs (e.g. CA)
        // via auto-chain, while GnuTLS only sends what was explicitly
        // provided in the key file.
        BOOST_REQUIRE(!scrts.empty());
        BOOST_REQUIRE(scrts.front() == expected_leaf);
        BOOST_REQUIRE(!ccrts.empty());
        BOOST_REQUIRE(ccrts.front() == expected_leaf);
    }
}

SEASTAR_THREAD_TEST_CASE(test_skip_wait_for_eof) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_client_auth(tls::client_auth::REQUIRE);

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address({0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    {
        // Initiate a connection while specifying that it should not wait for eof on shutdown.
        auto sa = server.accept();
        auto c = engine().connect(addr).get();
        auto c_tls = tls::wrap_client(creds, std::move(c),
                                      tls::tls_options{.bye_timeout = std::chrono::seconds(0)}).get();
        auto s = sa.get();

        auto in = s.connection.input();
        auto out = c_tls.output();

        // Write some data in the socket to handshake.
        out.write("apa").get();
        auto f = out.flush();
        auto buf = in.read().get();
        f.get();
        BOOST_CHECK(sstring(buf.begin(), buf.end()) == "apa");

        // Prevent the server from reading from the connection.
        // This ensures that it will miss the bye message and not
        // reply with an eof.
        server.abort_accept();

        // Initiate closing of the TLS session
        c_tls.shutdown_input();
        c_tls.shutdown_output();

        // Ensure that the session is closed promptly. When wait_for_eof_on_shutdown is not
        // specified, the call to wait_input_shutdown will hang for 10 seconds waiting for
        // and eof from the server.
        try {
            with_timeout(std::chrono::steady_clock::now() + 1s, c_tls.wait_input_shutdown()).get();
        } catch (timed_out_error&) {
            BOOST_FAIL("Timed out while waiting for input shutdown."
                       "This indicates the EOF wait was not skipped");
        }
    }
}

static void do_test_tls13_session_tickets(bool reset_server) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_session_resume_mode(tls::session_resume_mode::TLS13_SESSION_TICKET);
    b.set_priority_string("SECURE128:+SECURE192:-VERS-TLS-ALL:+VERS-TLS1.3");

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    tls::session_data sess_data;

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();

        auto in = s.connection.input();
        auto cin = c.input();
        output_stream<char> out(c.output().detach(), 1024);
        output_stream<char> sout(s.connection.output().detach(), 1024);

        // write data in both directions. Required for session data to
        // become available.
        out.write("nils").get();
        auto fin = in.read();
        auto fout = out.flush();

        fout.get();
        fin.get();

        sout.write("banan").get();
        fin = cin.read();
        fout = sout.flush();

        fout.get();
        fin.get();

        BOOST_REQUIRE(!tls::check_session_is_resumed(c).get()); // no resume data

        // get ticket data
        sess_data = tls::get_session_resume_data(c).get();
        BOOST_REQUIRE(!sess_data.empty());

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();
    }

    if (reset_server) {
        server = {};
        // rebuild creds
        serv = b.build_server_credentials();
        server = tls::listen(serv, addr, opts);
    }

    {
        auto sa = server.accept();

        // tell client to try resuming.
        tls::tls_options tls_opts;
        tls_opts.session_resume_data = sess_data;

        auto c = tls::connect(creds, addr, tls_opts).get();
        auto s = sa.get();

        // This is ok. Will force a handshake.
        auto f = tls::check_session_is_resumed(c);

        // But we need to force some IO to make the
        // handshake actually happen.
        auto in = s.connection.input();
        output_stream<char> out(c.output().detach(), 1024);

        auto fin = in.read();

        out.write("nils").get();
        auto fout = out.flush();

        fout.get();
        fin.get();

        BOOST_REQUIRE(f.get()); // Should work

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();
    }

}

/**
 * Test TLS13 session ticket support.
*/
SEASTAR_THREAD_TEST_CASE(test_tls13_session_tickets) {
    do_test_tls13_session_tickets(false);
}

SEASTAR_THREAD_TEST_CASE(test_tls13_session_tickets_retain_session_key) {
    do_test_tls13_session_tickets(true);
}

SEASTAR_THREAD_TEST_CASE(test_tls13_session_tickets_invalidated_by_reload) {
    tls::credentials_builder b;
    tmpdir tmp;

    namespace fs = std::filesystem;

    // copy the wrong certs. We don't trust these
    // blocking calls, but this is a test and seastar does not have a copy
    // util and I am lazy...
    fs::copy_file(certfile("test.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    promise<> p;

    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_session_resume_mode(tls::session_resume_mode::TLS13_SESSION_TICKET);
    b.set_priority_string("SECURE128:+SECURE192:-VERS-TLS-ALL:+VERS-TLS1.3");

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_reloadable_server_credentials([&p](const std::unordered_set<sstring>&, std::exception_ptr) {
        p.set_value();
    }).get();

    auto reloaded = p.get_future();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    tls::session_data sess_data;

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();

        auto in = s.connection.input();
        auto cin = c.input();
        output_stream<char> out(c.output().detach(), 1024);
        output_stream<char> sout(s.connection.output().detach(), 1024);

        // write data in both directions. Required for session data to
        // become available.
        out.write("nils").get();
        auto fin = in.read();
        auto fout = out.flush();

        fout.get();
        fin.get();

        sout.write("banan").get();
        fin = cin.read();
        fout = sout.flush();

        fout.get();
        fin.get();

        BOOST_REQUIRE(!tls::check_session_is_resumed(c).get()); // no resume data

        // get ticket data
        sess_data = tls::get_session_resume_data(c).get();
        BOOST_REQUIRE(!sess_data.empty());

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();
    }

    BOOST_REQUIRE(!reloaded.available());

    fs::copy_file(certfile("test.crt"), tmp.path() / "test.crt", fs::copy_options::overwrite_existing);
    reloaded.get();

    {
        auto sa = server.accept();

        // tell client to try resuming.
        tls::tls_options tls_opts;
        tls_opts.session_resume_data = sess_data;

        auto c = tls::connect(creds, addr, tls_opts).get();
        auto s = sa.get();

        // This is ok. Will force a handshake.
        auto f = tls::check_session_is_resumed(c);

        // But we need to force some IO to make the
        // handshake actually happen.
        auto in = s.connection.input();
        output_stream<char> out(c.output().detach(), 1024);

        auto fin = in.read();

        out.write("nils").get();
        auto fout = out.flush();

        fout.get();
        fin.get();

        BOOST_REQUIRE(!f.get()); // Should NOT work. Keys should have been replaced

        in.close().get();
        out.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();
    }

}

SEASTAR_THREAD_TEST_CASE(test_reload_certificates_with_only_shard0_notify) {
    tmpdir tmp;

    namespace fs = std::filesystem;

    // copy the wrong certs. We don't trust these
    // blocking calls, but this is a test and seastar does not have a copy
    // util and I am lazy...
    fs::copy_file(certfile("other.crt"), tmp.path() / "test.crt");
    fs::copy_file(certfile("other.key"), tmp.path() / "test.key");

    auto cert = (tmp.path() / "test.crt").native();
    auto key = (tmp.path() / "test.key").native();
    promise<> p;

    tls::credentials_builder b;
    b.set_x509_key_file(cert, key, tls::x509_crt_format::PEM).get();
    b.set_dh_level();

    auto certs = b.build_server_credentials();

    auto shard_1_certs = smp::submit_to(1, [&]() -> future<shared_ptr<tls::server_credentials>> {
        co_return co_await b.build_reloadable_server_credentials([&, changed = std::unordered_set<sstring>{}](const tls::credentials_builder& builder, const std::unordered_set<sstring>& files, std::exception_ptr ep) mutable -> future<> {
            if (ep) {
                co_return;
            }
            changed.insert(files.begin(), files.end());
            if (changed.count(cert) && changed.count(key)) {
                // shard one certs are not reloadable. We issue a reload of them from shard 0
                // - to save inotify instances.
                co_await smp::submit_to(0, [&] {
                    builder.rebuild(*certs);
                    p.set_value();
                });
            }
        });
    }).get();

    auto def = defer([&]() noexcept {
        try {
            smp::submit_to(1, [&] {
                shard_1_certs = nullptr;
            }).get();
        } catch (...) {}
    });

    ::listen_options opts;
    opts.reuse_address = true;
    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(certs, addr, opts);

    tls::credentials_builder b2;
    b2.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();

    {
        auto sa = server.accept();
        auto c = tls::connect(b2.build_certificate_credentials(), addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);

        try {
            out.write("apa").get();
            auto f = out.flush();
            auto f2 = in.read();

            try {
                f.get();
                BOOST_FAIL("should not reach");
            } catch (tls::verification_error&) {
                // ok
            }
            try {
                out.close().get();
            } catch (...) {
            }

            try {
                f2.get();
                BOOST_FAIL("should not reach");
            } catch (...) {
                // ok
            }
            try {
                in.close().get();
            } catch (...) {
            }
        } catch (tls::verification_error&) {
            // ok
        }
    }

    // copy the right (trusted) certs over the old ones.
    fs::copy_file(certfile("test.crt"), tmp.path() / "test0.crt");
    fs::copy_file(certfile("test.key"), tmp.path() / "test0.key");

    rename_file((tmp.path() / "test0.crt").native(), (tmp.path() / "test.crt").native()).get();
    rename_file((tmp.path() / "test0.key").native(), (tmp.path() / "test.key").native()).get();

    p.get_future().get();

    // now it should work
    {
        auto sa = server.accept();
        auto c = tls::connect(b2.build_certificate_credentials(), addr).get();
        auto s = sa.get();
        auto in = s.connection.input();

        output_stream<char> out(c.output().detach(), 4096);

        out.write("apa").get();
        auto f = out.flush();
        auto buf = in.read().get();
        f.get();
        out.close().get();
        in.read().get(); // ignore - just want eof
        in.close().get();

        BOOST_CHECK_EQUAL(sstring(buf.begin(), buf.end()), "apa");
    }
}

SEASTAR_TEST_CASE(test_tls_cipher_suite_and_protocol_version, *enable_if_with_networking()) {
    auto certs = ::make_shared<tls::certificate_credentials>();
    co_await certs->set_system_trust();
    auto addr = co_await google_address();

    connected_socket c;
    for (int attempt = 1;; ++attempt) {
        // co_await is not permitted inside a catch handler, so the retry sleep
        // below happens after the try/catch, gated by this flag.
        bool retry = false;
        try {
            c = co_await tls::connect(certs, addr, tls::tls_options{ .server_name = google_name });
            break;
        } catch (const std::system_error&) {
            // As in connect_to_ssl_addr() above: a real server out on the internet is
            // subject to transient failures (connection reset, abrupt close, throttling)
            // that say nothing about what is being tested. Retry a bounded number of
            // times; a failure that is not transient survives every attempt.
            if (attempt >= max_connect_attempts) {
                throw;
            }
            retry = true;
        }
        if (retry) {
            co_await sleep(std::chrono::milliseconds(100 * attempt));
        }
    }
    BOOST_CHECK_EQUAL(co_await tls::get_cipher_suite(c), "TLS_AES_256_GCM_SHA384");
    BOOST_CHECK_EQUAL(co_await tls::get_protocol_version(c), "TLS1.3");
}

SEASTAR_TEST_CASE(test_cipher_suite_and_protocol_version_for_non_tls_connection, *enable_if_with_networking()) {
    auto c = co_await seastar::connect(co_await google_address());
    BOOST_CHECK_THROW(co_await tls::get_cipher_suite(c), std::invalid_argument);
    BOOST_CHECK_THROW(co_await tls::get_protocol_version(c), std::invalid_argument);
}

/**
 * Tests that re-handshaking during a connection lifetime
 * does not cause large buffer allocations inside gnutls.
 * #2859
 */
SEASTAR_THREAD_TEST_CASE(test_send_recv_alloc_limits) {
    tls::credentials_builder b;

    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_client_auth(tls::client_auth::REQUIRE);
    b.set_session_resume_mode(tls::session_resume_mode::TLS13_SESSION_TICKET);
    b.set_priority_string("SECURE128:+SECURE192:-VERS-TLS-ALL:-VERS-TLS1.2:+VERS-TLS1.3");

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    ::listen_options opts;
    opts.reuse_address = true;
    opts.set_fixed_cpu(this_shard_id());

    // cannot use 128k because auto-resize of recv buffers
    // in posix stack will hit 128 by default, and we cannot
    // control this on underlying socket side for tls.
    static constexpr size_t size_limit = 256 * 1024;
    // make data payload somewhat smaller than maximum
    static constexpr size_t buf_size = size_limit - 512;

    temporary_buffer<char> to_send(buf_size);
    std::fill(to_send.get_write(), to_send.get_write() + to_send.size(), 'a');

    auto stats_before = memory::stats();
    memory::scoped_large_allocation_warning_threshold sct(size_limit);

    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto server = tls::listen(serv, addr, opts);

    {
        auto sa = server.accept();
        auto c = tls::connect(creds, addr).get();
        auto s = sa.get();

        auto cin = c.input();
        auto cout = output_stream<char>(c.output().detach(), 1024);
        auto sin = s.connection.input();
        auto sout = output_stream<char>(s.connection.output().detach(), 1024);

        constexpr size_t num_loops = (1 << 10);

        auto write = [&](auto& out) {
            return out.write(to_send.share()).then([&] {
                return out.flush();
            });
        };
        auto read = [&](auto& in) {
            // ensure we don't try to read into a large buffer.
            return in.read_exactly(buf_size / 4).then([&](auto&&) {
                    return in.read_exactly(buf_size / 4);
                }).then([&](auto&&) {
                    return in.read_exactly(buf_size / 4);
                }).then([&](auto&&) {
                    return in.read_exactly(buf_size / 4);
                })
                ;
        };
        for (size_t i = 0; i < num_loops; ++i) {
            auto fout = write(sout);
            auto fin = read(cin);

            auto h = (i > 0 && (i & 0xff) == 0)
                ? BOOST_TEST_MESSAGE("Forcing re-handshake"), tls::force_rehandshake(s.connection)
                : make_ready_future<>()
                ;

            fin.get();
            fout.get();

            fout = write(cout);
            fin = read(sin);

            fin.get();
            fout.get();

            h.get();

            if ((i & 0xff) == 0) {
                BOOST_TEST_MESSAGE(fmt::format("Did {} loops", i));
            }
        }

        sout.close().get();
        sin.close().get();
        cout.close().get();
        cin.close().get();

        s.connection.shutdown_input();
        s.connection.shutdown_output();

        c.shutdown_input();
        c.shutdown_output();

        auto stats_after = memory::stats();

        BOOST_CHECK_EQUAL(stats_after.large_allocations(), stats_before.large_allocations());
    }
}

// Reproduces a crash specific to the OpenSSL TLS backend:
//
//   SEASTAR_ASSERT(!_p);   // posix_data_sink_impl::put(), posix-stack.cc
//
// The read and write paths use disjoint semaphores (_in_sem vs _out_sem) and
// both can write to the underlying socket. The read path produces output while
// processing an incoming TLS key-update/renegotiation: OpenSSL flushes the
// pending key-update response from inside SSL_read_ex, as a put() on the
// underlying data_sink. If an application write is in flight on that sink at the
// same time, the read issues a second, concurrent put(), which
// posix_data_sink_impl forbids (one put() at a time), tripping the assert.
//
// GnuTLS surfaces the rehandshake to the caller and re-runs it while holding
// both semaphores, so it never issues that concurrent put(); the scenario is
// OpenSSL-specific and the test is skipped for GnuTLS.
//
// The test installs an instrumented data_sink under the client that flags any
// put() issued while another is in flight (what the posix assert detects) and
// can hold a put() to open a deterministic window. It drives two server
// key-updates: OpenSSL only flushes the response to the first while reading the
// second, and that flush is the read-path put() held in flight while a
// concurrent client write tries to issue the colliding put().
SEASTAR_THREAD_TEST_CASE(test_concurrent_put_with_key_update) {
    if (using_gnutls()) {
        return;
    }

    tls::credentials_builder b;
    b.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    b.set_dh_level();
    // Force TLS 1.3 so force_rehandshake() becomes a key-update, which is what
    // makes the OpenSSL read path produce output.
    b.set_minimum_tls_version(tls::tls_version::tlsv1_3);

    auto creds = b.build_certificate_credentials();
    auto serv = b.build_server_credentials();

    // State shared between the test and the instrumented client sink.
    struct gate_state {
        unsigned outstanding = 0;   // put()s currently in flight on the sink
        bool overlap = false;       // a put() started while another was in flight
        bool arm = false;           // when set, the next put() is held
        promise<> entered;          // resolved once a put() has been held
        promise<> release;          // resolved by the test to release the held put()
    };
    // Held by lw_shared_ptr so it outlives the test body: openssl_session::close()
    // tears the connection down via a detached reactor task (run_in_background,
    // kept alive by shared_from_this()), so a sink put()'s finally can run after
    // this fiber has returned and freed its stack. A reference to a stack gate
    // would then be a use-after-return.
    auto gate = make_lw_shared<gate_state>();

    // A connected socket whose sink detects overlapping put()s (mirroring the
    // posix_data_sink_impl contract) and can hold the first put() on demand.
    class instrumented_socket_impl : public loopback_connected_socket_impl {
    public:
        lw_shared_ptr<gate_state> _gate;
        instrumented_socket_impl(lw_shared_ptr<gate_state> g, lw_shared_ptr<loopback_buffer> tx, lw_shared_ptr<loopback_buffer> rx)
            : loopback_connected_socket_impl(std::move(tx), std::move(rx))
            , _gate(std::move(g))
        {}
        class sink_impl : public data_sink_impl {
            data_sink _next;
            lw_shared_ptr<gate_state> _gate;
            future<> forward(std::vector<temporary_buffer<char>> bufs) {
                if (_gate->outstanding != 0) {
                    // Equivalent to SEASTAR_ASSERT(!_p) firing in
                    // posix_data_sink_impl: a put() was issued while a previous
                    // one had not yet completed.
                    _gate->overlap = true;
                }
                ++_gate->outstanding;
                future<> hold = make_ready_future<>();
                if (_gate->arm) {
                    _gate->arm = false;            // one-shot
                    _gate->entered.set_value();    // announce the held put()
                    hold = _gate->release.get_future();
                }
                return hold.then([this, bufs = std::move(bufs)] () mutable {
                    return _next.put(std::move(bufs));
                }).finally([gate = _gate] {
                    --gate->outstanding;
                });
            }
        public:
            sink_impl(data_sink next, lw_shared_ptr<gate_state> g) : _next(std::move(next)), _gate(std::move(g)) {}
            future<> flush() override { return _next.flush(); }
            future<> close() override { return _next.close(); }
            bool can_batch_flushes() const noexcept override { return false; }
#if SEASTAR_API_LEVEL >= 9
            future<> put(std::span<temporary_buffer<char>> bufs) override {
                return forward(std::vector<temporary_buffer<char>>(
                    std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end())));
            }
#else
            using data_sink_impl::put;
            future<> put(net::packet p) override {
                return forward(p.release());
            }
#endif
        };
        data_sink sink() override {
            return data_sink(std::make_unique<sink_impl>(loopback_connected_socket_impl::sink(), _gate));
        }
    };

    auto b1 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
    auto b2 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);
    auto ssi = std::make_unique<loopback_connected_socket_impl>(b1, b2);
    auto csi = std::make_unique<instrumented_socket_impl>(gate, b2, b1);

    auto server = tls::wrap_server(serv, connected_socket(std::move(ssi))).get();
    auto client = tls::wrap_client(creds, connected_socket(std::move(csi))).get();

    auto cin = client.input();
    auto cout = output_stream<char>(client.output().detach(), 1024);
    auto sin = server.input();
    auto sout = output_stream<char>(server.output().detach(), 1024);

    auto exchange = [&](output_stream<char>& out, input_stream<char>& in, const char* msg) {
        out.write(msg).get();
        auto fin = in.read();
        out.flush().get();
        return fin.get();
    };

    // Complete the handshake and exchange data both ways so both sides are fully
    // connected and the client's output is idle before we arm the trap.
    exchange(cout, sin, "hello");
    exchange(sout, cin, "hello");

    // OpenSSL only flushes the key-update response while processing a subsequent
    // incoming key-update (or on the next write). So the read path produces
    // output only on the second key-update. Drive the first one here: the client
    // reads it and schedules a response, but emits nothing yet.
    tls::force_rehandshake(server).get();
    exchange(sout, cin, "a");  // carries the 1st key-update; client schedules a response

    // Queue the second key-update (plus a byte to flush it). The loopback
    // delivers the key-update record and the data byte as separate buffers, so
    // the client's read of the key-update returns WANT_READ after flushing the
    // pending response -- meaning that flush lands as a read-path put().
    tls::force_rehandshake(server).get();
    sout.write("b").get();
    sout.flush().get();

    // Arm the trap: the next put() on the client socket (the flushed key-update
    // response, emitted from the read path) will be held in flight.
    gate->arm = true;

    // Read on the client. While processing the second key-update it flushes the
    // pending response as a put() -- which the gate holds -- then suspends in
    // wait_for_output() awaiting it (holding _in_sem, not _out_sem).
    auto fR = cin.read();
    gate->entered.get_future().get();

    // Now write on the client. With the read's put held in flight, the buggy code
    // lets this write issue a second, concurrent put() on the same sink. The
    // fixed code makes the write wait for the in-flight put().
    auto fW = cout.write("world").then([&cout] { return cout.flush(); });

    // Give the write path time to reach the point where it would issue the
    // colliding put(). The read's put stays held, so the window stays open.
    seastar::sleep(std::chrono::milliseconds(200)).get();

    bool overlap = gate->overlap;

    // Release the held put; both directions drain from here.
    gate->release.set_value();

    auto ignore = [](auto f) { try { f.get(); } catch (...) {} };
    ignore(std::move(fW));
    ignore(std::move(fR));
    ignore(cout.close());
    ignore(cin.close());
    ignore(sout.close());
    ignore(sin.close());
    client.shutdown_input();
    client.shutdown_output();
    server.shutdown_input();
    server.shutdown_output();

    BOOST_CHECK_MESSAGE(!overlap,
        "TLS layer issued two concurrent put()s on the underlying data_sink "
        "(this is what trips SEASTAR_ASSERT(!_p) in posix_data_sink_impl)");
}

static std::pair<connected_socket, connected_socket> tls_socketpair() {
    auto certs = ::make_shared<tls::server_credentials>(::make_shared<tls::dh_params>());
    certs->set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();

    ::listen_options opts;
    opts.reuse_address = true;
    auto addr = ::make_ipv4_address( {0x7f000001, 4712});
    auto ss = tls::listen(certs, addr, opts);
    tls::credentials_builder b;
    b.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();

    auto cf = tls::connect(b.build_certificate_credentials(), addr);
    auto ar = ss.accept().get();
    auto cs = cf.get();

    return std::make_pair(std::move(ar.connection), std::move(cs));
}

SEASTAR_THREAD_TEST_CASE(test_session_close_with_unread_data) {
    auto p = tls_socketpair();

    auto c = seastar::async([c = std::move(p.first)] () mutable {
        auto in = c.input();
        auto b = in.read_exactly(1).get();
        in.close().get();
        c.shutdown_output();
    });

    auto s = seastar::async([s = std::move(p.second)] () mutable {
        auto out = s.output();
        size_t bytes_sent = 0;
        auto buf = temporary_buffer<char>(1024);
        std::memset(buf.get_write(), '\0', buf.size());
        auto start = std::chrono::steady_clock::now();
        while (true) {
            try {
                out.write(buf.get(), buf.size()).get();
                out.flush().get();
                bytes_sent += buf.size();
            } catch (...) {
                break;
            }
        }
        auto delay = std::chrono::duration_cast<std::chrono::duration<double>>(std::chrono::steady_clock::now() - start);
        BOOST_TEST_MESSAGE(fmt::format("Wrote {} bytes in {:.3f} seconds\n", bytes_sent, delay.count()));
        out.close().handle_exception([] (auto x) {}).get();
        s.shutdown_input();
        BOOST_CHECK_LT(delay.count(), 1.0);
    });

    seastar::when_all(std::move(c), std::move(s)).discard_result().get();
}

SEASTAR_THREAD_TEST_CASE(test_send_two_large) {
    // send two 20MB buffers over a tls socket pair
    // which gives additoiinal coverage since it
    // triggers cases inside openssl/gnutls which occur
    // when the underlying output buffer cannot fully
    // absorb the write, and also the case of > 1 buffer
    // flushed at once.

    auto p = tls_socketpair();

    constexpr size_t buf_size = 20 * 1024 * 1024;
    constexpr size_t total_size = 2 * buf_size;

    std::default_random_engine random_engine(42);
    auto dist = std::uniform_int_distribution<int>();

    auto expected_data = temporary_buffer<char>(total_size);
    std::generate(expected_data.get_write(), expected_data.get_write() + total_size,
                  [&] { return dist(random_engine); });

    auto sender = seastar::async([s = std::move(p.second), data = expected_data.share()] () mutable {
        auto out = s.output();

        // Create two temporary buffers from the expected data
        auto buf1 = temporary_buffer<char>(buf_size);
        std::copy_n(data.get(), buf_size, buf1.get_write());

        auto buf2 = temporary_buffer<char>(buf_size);
        std::copy_n(data.get() + buf_size, buf_size, buf2.get_write());

        out.write(buf1.get(), buf1.size()).get();
        out.write(buf2.get(), buf2.size()).get();
        out.flush().get();

        out.close().get();
        s.shutdown_input();
    });

    auto receiver = seastar::async([c = std::move(p.first), expected = expected_data.share(), total_size] () mutable {
        auto in = c.input();
        size_t bytes_received = 0;
        temporary_buffer<char> received_data(total_size);

        while (!in.eof()) {
            auto buf = in.read().get();
            std::copy_n(buf.get(), buf.size(), received_data.get_write() + bytes_received);
            bytes_received += buf.size();
        }

        BOOST_CHECK_EQUAL(bytes_received, total_size);
        BOOST_CHECK(std::equal(expected.get(), expected.get() + total_size, received_data.get()));

        in.close().get();
        c.shutdown_output();
    });

    seastar::when_all(std::move(sender), std::move(receiver)).discard_result().get();
}

// Reproduces an abandoned-failed-future leak in tls::session::~session(). #3497
//
// The reproduction path:
//  1. The server issues a write during the handshake. deferred_sink_impl delays
//     the write by one reactor tick, so the session holds a not-yet-resolved
//     future in _output_pending.
//  2. The handshake layer reports success and immediately invokes the registered
//     DN verification callback, while _output_pending is still pending.
//  3. The DN callback aborts the server's TX buffer and throws. verify() lets
//     the exception escape do_handshake_invoke() through its catch block, so the
//     trailing wait_for_output() call (the one commented "make sure we reset
//     output_pending") is skipped and _output_pending is never drained.
//  4. Asynchronously, the deferred write resolves with EPIPE because the buffer
//     was aborted. _output_pending is now a ready, failed future — but nothing
//     drains it because the wait_for_output() step was skipped in step 3.
//  5. The session is destroyed while still holding that failed future, which
//     triggers the "abandoned failed future" warning.
SEASTAR_THREAD_TEST_CASE(test_output_pending_exception_on_destroy) {
    static const sstring tls12_priority = "NORMAL:-VERS-TLS-ALL:+VERS-TLS1.2";

    tls::credentials_builder cb;
    cb.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    cb.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    cb.set_priority_string(tls12_priority);
    cb.set_dh_level();
    auto client_creds = cb.build_certificate_credentials();

    tls::credentials_builder sb;
    sb.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    sb.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    sb.set_priority_string(tls12_priority);
    sb.set_client_auth(tls::client_auth::REQUIRE);
    sb.set_dh_level();
    auto server_creds = sb.build_server_credentials();

    // Defers every write by seastar::yield(). Without the yield the loopback
    // buffer's put() may complete synchronously (ready future), making
    // _output_pending available before gnutls_handshake() returns and before
    // verify() runs. In that case do_handshake_invoke() sees an already-resolved
    // _output_pending and drains it correctly, so the bug is not triggered and
    // the test becomes flaky.
    class deferred_sink_impl : public data_sink_impl {
        data_sink _sink;

    public:
        explicit deferred_sink_impl(data_sink sink)
            : _sink(std::move(sink)) {
        }

        future<> put(std::span<temporary_buffer<char>> bufs) override {
            std::vector<temporary_buffer<char>> owned(std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end()));
            return seastar::yield().then([this, owned = std::move(owned)]() mutable {
                return _sink.put(std::move(owned));
            });
        }

        future<> flush() override {
            return _sink.flush();
        }

        future<> close() override {
            return _sink.close();
        }

        size_t buffer_size() const noexcept override {
            return _sink.buffer_size();
        }
    };

    class deferred_socket_impl : public loopback_connected_socket_impl {
    public:
        using loopback_connected_socket_impl::loopback_connected_socket_impl;
        data_sink sink() override {
            return data_sink(std::make_unique<deferred_sink_impl>(loopback_connected_socket_impl::sink()));
        }
    };

    auto b1 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
    auto b2 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);

    auto ssi = std::make_unique<deferred_socket_impl>(b1, b2);
    auto csi = std::make_unique<loopback_connected_socket_impl>(b2, b1);

    server_creds->set_dn_verification_callback([b1](tls::session_type, sstring, sstring) {
        // Abort the server's TX buffer while the verification callback is
        // running so that the deferred write already in flight resolves with
        // an error once control returns to the reactor.
        b1->abort();
        throw tls::verification_error("aborting handshake from DN callback");
    });

    // This scope block ensures the session is destroyed, leaving an abandoned failed future in _output_pending.
    uint64_t before = engine().abandoned_failed_futures();
    {
        auto ss = tls::wrap_server(server_creds, connected_socket(std::move(ssi))).get();
        auto cs = tls::wrap_client(client_creds, connected_socket(std::move(csi)), tls::tls_options{.server_name = "test.scylladb.org"}).get();

        auto strms = ::make_lw_shared<streams>(std::move(cs));

        // Start writing on the client side.
        auto client_loop = strms->out.write(temporary_buffer<char>(10))
                               .then([strms] { return strms->out.flush(); })
                               .handle_exception([strms](std::exception_ptr) {});

        BOOST_REQUIRE_THROW(ss.input().read().get(), tls::verification_error);
    }

    // Verify that no abandoned failed futures were created during the test
    uint64_t after = engine().abandoned_failed_futures();
    BOOST_REQUIRE_EQUAL(after, before);
}

static void require_contains(const sstring& text, std::string_view expected) {
    BOOST_REQUIRE_MESSAGE(text.find(expected) != sstring::npos,
        "expected to find \"" << expected << "\" in \"" << text << "\"");
}

static void require_not_contains(const sstring& text, std::string_view unexpected) {
    BOOST_REQUIRE_MESSAGE(text.find(unexpected) == sstring::npos,
        "expected not to find \"" << unexpected << "\" in \"" << text << "\"");
}

// Runs a handshake expected to fail over a loopback socket pair and returns the
// server-side exception message. The client's own failure is ignored.
static sstring failed_handshake_server_error(
        ::shared_ptr<tls::server_credentials> server_creds,
        ::shared_ptr<tls::certificate_credentials> client_creds) {
    auto b1 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
    auto b2 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);

    auto ssi = std::make_unique<loopback_connected_socket_impl>(b1, b2);
    auto csi = std::make_unique<loopback_connected_socket_impl>(b2, b1);

    auto ss = tls::wrap_server(server_creds, connected_socket(std::move(ssi))).get();
    auto cs = tls::wrap_client(client_creds, connected_socket(std::move(csi)),
                               tls::tls_options{.server_name = "test.scylladb.org"}).get();

    auto strms = ::make_lw_shared<streams>(std::move(cs));
    auto client_loop = strms->out.write(message)
        .then([strms] { return strms->out.flush(); })
        .then([strms] { return strms->in.read().discard_result(); })
        .handle_exception([](std::exception_ptr) {});

    sstring server_error;
    try {
        ss.input().read().get();
        BOOST_FAIL("Expected the server side of the handshake to fail");
    } catch (const std::exception& e) {
        server_error = e.what();
    }
    client_loop.get();

    BOOST_TEST_MESSAGE(fmt::format("server side error: {}", server_error).c_str());
    return server_error;
}

// A client cert signed by a CA the server does not trust must be reported with
// the offending certificate's DN, so an operator can tell which client
// misbehaved. OpenSSL backend only; GnuTLS words these errors differently.
SEASTAR_THREAD_TEST_CASE(test_x509_server_rejects_client_cert_from_unknown_ca) {
    if (using_gnutls()) {
        return;
    }

    tls::credentials_builder cb;
    // other.crt is signed by caother, which the server does not trust.
    cb.set_x509_key_file(certfile("other.crt"), certfile("other.key"), tls::x509_crt_format::PEM).get();
    cb.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    auto client_creds = cb.build_certificate_credentials();

    tls::credentials_builder sb;
    sb.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    sb.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    sb.set_client_auth(tls::client_auth::REQUIRE);
    sb.set_dh_level();
    auto server_creds = sb.build_server_credentials();

    auto err = failed_handshake_server_error(server_creds, client_creds);

    require_contains(err, "Issuer");
    require_contains(err, "Subject");
    require_contains(err, "other.apa.org");
}

// A client that rejects the server's certificate chain aborts with an
// unknown_ca(48) alert, before sending a certificate of its own. The server-side
// error must name that received alert - not local certificate state such as
// "no certificate presented by peer", which is a consequence of the abort.
// OpenSSL backend only; GnuTLS words these errors differently.
SEASTAR_THREAD_TEST_CASE(test_server_handshake_error_preserves_ssl_error_detail) {
    if (using_gnutls()) {
        return;
    }

    tls::credentials_builder cb;
    // A trust store that does not contain the server's CA.
    cb.set_x509_trust_file(certfile("tls-ca-bundle.pem"), tls::x509_crt_format::PEM).get();
    auto client_creds = cb.build_certificate_credentials();

    tls::credentials_builder sb;
    sb.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    sb.set_x509_trust_file(certfile("catest.pem"), tls::x509_crt_format::PEM).get();
    sb.set_client_auth(tls::client_auth::REQUIRE);
    sb.set_dh_level();
    auto server_creds = sb.build_server_credentials();

    auto err = failed_handshake_server_error(server_creds, client_creds);

    require_contains(err, "Received TLS alert from peer");
    require_contains(err, "unknown ca");
    require_not_contains(err, "no certificate presented by peer");
}

// A failure the server diagnoses itself, with no alert arriving from the peer,
// must not be reported as a received alert.
// OpenSSL backend only; GnuTLS words these errors differently.
SEASTAR_THREAD_TEST_CASE(test_handshake_error_without_alert_is_not_from_peer) {
    if (using_gnutls()) {
        return;
    }

    tls::credentials_builder sb;
    sb.set_x509_key_file(certfile("test.crt"), certfile("test.key"), tls::x509_crt_format::PEM).get();
    auto server_creds = sb.build_server_credentials();

    auto b1 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::SERVER_TX);
    auto b2 = ::make_lw_shared<loopback_buffer>(nullptr, loopback_buffer::type::CLIENT_TX);
    auto ssi = std::make_unique<loopback_connected_socket_impl>(b1, b2);
    auto csi = std::make_unique<loopback_connected_socket_impl>(b2, b1);

    auto ss = tls::wrap_server(server_creds, connected_socket(std::move(ssi))).get();

    // Plain HTTP to a TLS server: the server diagnoses the failure itself.
    ::connected_socket cs(std::move(csi));
    output_stream<char> out(cs.output().detach(), 1024);
    out.write(sstring("GET / HTTP/1.1\r\n\r\n")).get();
    out.flush().get();

    sstring err;
    try {
        ss.input().read().get();
        BOOST_FAIL("Expected the server side of the handshake to fail");
    } catch (const std::exception& e) {
        err = e.what();
    }
    BOOST_TEST_MESSAGE(fmt::format("server side error: {}", err).c_str());

    require_contains(err, "Failed to establish SSL handshake");
    require_contains(err, "Received HTTP request on HTTPS server");
    require_not_contains(err, "Received TLS alert from peer");
}
