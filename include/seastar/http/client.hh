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
 * Copyright (C) 2022 Scylladb, Ltd.
 */

#pragma once

#include <array>
#include <chrono>
#include <boost/intrusive/list.hpp>
#include <seastar/net/api.hh>
#include <seastar/http/common.hh>
#include <seastar/http/connection_factory.hh>
#include <seastar/http/reply.hh>
#include <seastar/http/retry_strategy.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/iostream.hh>
#include <seastar/util/integrated-length.hh>

namespace bi = boost::intrusive;

namespace seastar {


namespace tls { class certificate_credentials; }

namespace http {

class client;
struct request;
struct reply;

/**
 * \brief Per-HTTP-method I/O statistics
 *
 * Counters are accumulated for the lifetime of the owning \ref client and
 * cover all requests of a single \ref httpd::operation_type.
 */
struct http_method_stats {
    /// Number of completed requests (both successful and failed)
    uint64_t ops = 0;
    /// Number of retry attempts performed across all requests
    uint64_t retries = 0;
    /// Cumulative request latency; divide by \ref ops to get the average
    std::chrono::duration<double> latency{0};
};

/**
 * \brief Per-method HTTP client statistics, indexed by \ref httpd::operation_type
 */
class client_stats {
    static constexpr size_t num_methods = httpd::operation_type::NUM_OPERATION;
    std::array<http_method_stats, num_methods> methods{};
public:
    http_method_stats& operator[](httpd::operation_type method) { return methods[method]; }

    const http_method_stats& operator[](httpd::operation_type method) const { return methods[method]; }
};

namespace internal {

class client_ref {
    http::client* _c;
public:
    client_ref(http::client* c) noexcept;
    ~client_ref();
    client_ref(client_ref&& o) noexcept : _c(std::exchange(o._c, nullptr)) {}
    client_ref(const client_ref&) = delete;
};

}

/**
 * \brief Class connection represents an HTTP connection over a given transport
 *
 * Check the demos/http_client_demo.cc for usage example
 */

class connection : public enable_shared_from_this<connection> {
    friend class client;
    using hook_t = bi::list_member_hook<bi::link_mode<bi::auto_unlink>>;
    using reply_ptr = std::unique_ptr<reply>;

    connected_socket _fd;
    input_stream<char> _read_buf;
    output_stream<char> _write_buf;
    hook_t _hook;
    future<> _closed;
    internal::client_ref _ref;
    // Client sends HTTP-1.1 version and assumes the server is 1.1-compatible
    // too and thus the connection will be persistent by default. If the server
    // responds with older version, this flag will be dropped (see recv_reply())
    bool _persistent = true;
    // The reason the connection can't carry another request, or null. make_request() fails when it is set.
    const char* _no_more_requests = nullptr;
    // Set to stop sending the request body: after an early error response, a failed read or an abort. Further
    // writes of the body fail.
    bool _stop_body = false;
    // Set when a write of the request body failed because the server reset or closed the connection.
    bool _connection_broken = false;
    // Set when a request body was not sent whole, so that closing the connection doesn't flush what of it was
    // left in the output buffer.
    bool _body_cut = false;

    static future<> wait_input_shutdown_in_default_group(connected_socket& fd, shared_ptr<connection> me);

public:
    /**
     * \brief Create an http connection
     *
     * Construct the connection that will work over the provided \fd transport socket
     *
     */
    connection(connected_socket&& fd, internal::client_ref cr);

    /**
     * \brief Send the request and wait for response
     *
     * Sends the provided request to the server, and returns a future that will resolve
     * into the server response.
     *
     * If the request was configured with set_expects_continue() and the server answers with a
     * final response instead of 100 Continue, that response is returned and the body is not sent.
     *
     * The response is watched for while the request body is sent (RFC 9112 section 9.5). If an
     * error response (4xx or 5xx) arrives before the whole body was sent, for example because the
     * server rejects the body as too large, the rest of the body is not sent: the body writer's
     * next write that reaches the connection fails. Any other early response leaves the body to be
     * sent whole. When the body was not sent whole, the connection is not reused, and can't carry
     * another request either: later calls to make_request() fail. A body given as a string of up
     * to 128 KiB is written at once, as nothing of it would be left to stop, and the response is
     * read after it.
     *
     * When sending the body fails, an error response read before the write failed is returned. So
     * is one that arrives after it, when the write failed because the server reset or closed the
     * connection: the client then goes on reading until the connection ends. When reading the
     * response failed first, as when the server closed the connection without answering, the error
     * of the read is returned, whatever error the body writer reports. Otherwise the write error is
     * returned, also after any other response, since the server may not have received the whole
     * body. Over TLS, a session fails every read after a failed write, so only the part of the
     * response body read by then can be read.
     *
     * An abort of a request made through client::make_request() with an abort source shuts the
     * connection down both ways, which also ends a write of the body that waits for a server which
     * neither reads nor closes: at once on plain TCP over the POSIX network stack, and over TLS
     * once the session's bye timeout has passed.
     *
     * Interim (1xx) responses that were not asked for are skipped. A 101 Switching Protocols is
     * returned, and the connection can't carry another request after it: later calls to
     * make_request() fail.
     *
     * The returned reply only contains the status and headers. To get the reply body the
     * caller should read it via the input_stream provided by the connection.in() method.
     *
     * \param rq -- request to be sent
     *
     */
    future<reply> make_request(request rq);

    /**
     * \brief Get a reference on the connection input stream
     *
     * The stream can be used to get back the server response body. After the stream is
     * finished, the reply can be additionally updated with trailing headers and chunk
     * extentions
     *
     */
    input_stream<char> in(reply& rep);

    /**
     * \brief Closes the connection
     *
     * Connection must be closed regardless of whether there was an exception making the
     * request or not
     */
    future<> close() noexcept;

private:
    // Which responses recv_reply_skipping() reads past: every interim one but a 101 Switching Protocols, or the
    // same except for a 100 Continue, which is then returned.
    enum class skip { interim, interim_but_continue };

    future<reply_ptr> do_make_request(const request& rq);
    future<> send_request_head(const request& rq);
    future<reply_ptr> maybe_wait_for_continue(const request& req);
    future<> write_body(const request& rq);
    future<reply_ptr> send_body_and_recv_reply(const request& rq);
    // Reads one response.
    future<reply_ptr> recv_reply();
    // Reads responses until one that `what` doesn't skip, and returns that one.
    future<reply_ptr> recv_reply_skipping(skip what);
    // Keeps the connection from being reused or carrying another request, as its request body was not sent
    // whole.
    void mark_body_not_sent_whole() noexcept;

    void shutdown() noexcept;
};

/**
 * \brief Class client wraps communications using HTTP protocol
 *
 * The class allows making HTTP requests and handling replies. It's up to the caller to
 * provide a transport, though for simple cases the class provides out-of-the-box
 * facilities.
 *
 * The main benefit client provides against \ref connection is the transparent support
 * for Keep-Alive transport sockets.
 */

class client {
public:
    using reply_handler = noncopyable_function<future<>(const reply&, input_stream<char>&& body)>;
    using retry_requests = bool_class<struct retry_requests_tag>;

private:
    friend class http::internal::client_ref;
    using connections_list_t = bi::list<connection, bi::member_hook<connection, typename connection::hook_t, &connection::_hook>, bi::constant_time_size<false>>;
    static constexpr unsigned default_max_connections = 100;
    static constexpr size_t default_max_bytes_to_drain = 128 * 1024;

    std::unique_ptr<connection_factory> _new_connections;
    unsigned _nr_connections = 0;
    unsigned _max_connections;
    size_t _max_bytes_to_drain;
    unsigned long _total_new_connections = 0;
    std::unique_ptr<retry_strategy> _retry_strategy;
    condition_variable _wait_con;
    util::integrated_length<unsigned, lowres_clock, std::chrono::microseconds> _requests_queued;
    connections_list_t _pool;
    http::client_stats _http_stats;

    using connection_ptr = seastar::shared_ptr<connection>;

    future<connection_ptr> get_connection(abort_source* as);
    future<connection_ptr> make_connection(abort_source* as);
    future<> put_connection(connection_ptr con);
    future<> shrink_connections();

    template <std::invocable<connection&> Fn>
    auto with_connection(Fn&& fn, abort_source*);

    template <typename Fn>
    requires std::invocable<Fn, connection&>
    auto with_new_connection(Fn&& fn, abort_source*);

    future<> maybe_retry_request(std::exception_ptr ex,
                                 unsigned retry_count,
                                 httpd::operation_type method,
                                 const request& req,
                                 reply_handler& handle,
                                 const retry_strategy& strategy,
                                 std::optional<reply::status_type> expected,
                                 abort_source* as);

    future<> do_make_request(connection& con, const request& req, reply_handler& handle, abort_source*, std::optional<reply::status_type> expected);
    static input_stream<char> make_body_stream(connection& con, const request& req, reply& rep);
    future<> drain_reply(connection& con, const reply& rep, std::exception_ptr ex) const;

public:
    /**
     * \brief Construct a simple client
     *
     * This creates a simple client that connects to provided address via plain (non-TLS)
     * socket
     *
     * \param addr -- host address to connect to
     *
     */
    explicit client(socket_address addr);

    /**
     * \brief Construct a secure client
     *
     * This creates a client that connects to provided address via TLS socket with
     * given credentials. In simple words -- this makes an HTTPS client
     *
     * \param addr -- host address to connect to
     * \param creds -- credentials
     * \param host -- optional host name
     *
     */
    client(socket_address addr, shared_ptr<tls::certificate_credentials> creds, sstring host = {});

    /**
     * \brief Construct a client with connection factory
     *
     * This creates a client that uses factory to get \ref connected_socket that is then
     * used as transport. The client may withdraw more than one socket from the factory and
     * may re-use the sockets on its own
     *
     * \param f -- the factory pointer
     * \param max_connections -- maximum number of connection a client is allowed to maintain
     * (both active and cached in pool)
     * \param retry_strategy -- optional custom logic for retrying failed requests
     *
     * The client uses connections provided by factory to send requests over and receive responses
     * back. Once request-response cycle is over the connection used for that is kept by a client
     * in a "pool". Making another http request may then pick up the existing connection from the
     * pool thus avoiding the extra latency of establishing new connection. Pool may thus accumulate
     * more than one connection if user sends several requests in parallel.
     *
     * HTTP servers may sometimes want to terminate the connections it keeps. This can happen in
     * one of several ways.
     *
     * The "gentle" way is when server adds the "connection: close" header to its response. In that
     * case client would handle the response and will just close the connection without putting it
     * to pool.
     *
     * Less gentle way a server may terminate a connection is by closing it, so the underlying TCP
     * stack would communicate regular TCP FIN-s. If the connection happens to be in pool when it
     * happens the client would just clean the connection from pool in the background.
     *
     * Sometimes the least gentle closing occurs when server closes the connection on the fly and
     * TCP starts communicating FIN-s in parallel with client using it. In that case, user would
     * receive exception from the \ref make_request() call and will have to do something about it.
     * Client provides a transparent way of handling it called "retry".
     *
     * When enabled, it makes client catch the transport error, close the broken connection, open
     * another one and retry the very same request one more time over this new connection. If the
     * second attempt fails, this error is reported back to user.
     */
    explicit client(std::unique_ptr<connection_factory> f, unsigned max_connections = default_max_connections, retry_requests retry = retry_requests::no, size_t max_bytes_to_drain = default_max_bytes_to_drain);
    client(std::unique_ptr<connection_factory> f, unsigned max_connections, size_t max_bytes_to_drain, std::unique_ptr<retry_strategy>&& retry_strategy);

    /**
     * \brief Send the request and handle the response
     *
     * Sends the provided request to the server and calls the provided callback to handle
     * the response when it arrives. If the expected status is specified and the response's
     * status is not the expected one, the handler is not called and the method resolves
     * with exceptional future. Otherwise returns the handler's future
     *
     * \param req -- request to be sent
     * \param handle -- the response handler
     * \param expected -- the optional expected reply status code, default is std::nullopt
     * \param as -- abort source that aborts the request
     *
     * Note that the handle callback should be prepared to be called more than once, because
     * client may restart the whole request processing in case server closes the connection
     * in the middle of operation
     *
     * Whether the handler succeeds or fails, and when the status is not the expected one, the
     * client skips what is left of a reply body of known length, up to the limit given to the
     * constructor, on a connection that can be reused, and keeps it for the next request if the
     * skip succeeds. The returned future resolves, or fails, only after that skip, so it waits
     * for those bytes to arrive. A longer remainder, or one of unknown length, closes the
     * connection instead. If that skip fails after the handler succeeded, an abort included, the
     * request still succeeds and only the connection is closed.
     *
     * The response is watched for while the request body is sent, and an error response that
     * arrives early stops sending the body, see connection::make_request().
     */
    future<> make_request(request&& req, reply_handler&& handle, std::optional<reply::status_type>&& expected = std::nullopt, abort_source* as = nullptr);

    /**
     * \brief Send the request and handle the response with retry strategy
     *
     * Same as \ref make_request()
     * The retry strategy defines how the client should behave in case of transient failures.
     *
     * \param req -- request to be sent
     * \param handle -- the response handler
     * \param strategy -- retry strategy to apply on transient failures
     * \param expected -- the optional expected reply status code, default is std::nullopt
     * \param as -- abort source that aborts the request
     *
     * Note that the handle callback should be prepared to be called more than once, because
     * client may restart the whole request processing in case server closes the connection
     * in the middle of operation
     *
     * The response is watched for while the request body is sent, and an error response that
     * arrives early stops sending the body, see connection::make_request().
     */
    future<> make_request(request&& req, reply_handler&& handle, const retry_strategy& strategy, std::optional<reply::status_type>&& expected = std::nullopt, abort_source* as = nullptr);

    /**
     * \brief Send the request and handle the response (abortable), same as \ref make_request()
     *
     *  @attention Note that the method does not take the ownership of the
     * `request and the `handle`, it caller's responsibility the make sure they
     * are referencing valid instances
     */
    future<> make_request(const request& req, reply_handler& handle, std::optional<reply::status_type> expected = std::nullopt, abort_source* as = nullptr);

    /**
     * \brief Send the request and handle the response with retry strategy (abortable), same as \ref make_request()
     *
     * Same as \ref make_request()
     * The retry strategy defines how the client should behave in case of transient failures.
     *
     * \param req -- request to be sent (non-owning reference)
     * \param handle -- the response handler (non-owning reference)
     * \param strategy -- retry strategy to apply on transient failures
     * \param expected -- the optional expected reply status code, default is std::nullopt
     * \param as -- abort source that aborts the request
     *
     * @attention Note that the method does not take the ownership of the
     * `request` and the `handle`, it is the caller's responsibility to ensure they
     * are referencing valid instances
     */
    future<> make_request(const request& req, reply_handler& handle, const retry_strategy& strategy, std::optional<reply::status_type> expected = std::nullopt, abort_source* as = nullptr);

    /**
     * \brief Updates the maximum number of connections a client may have
     *
     * If the new limit is less than the amount of connections a client has, they will be
     * closed. The returned future resolves when all excessive connections get closed
     *
     * \param nr -- the new limit on the number of connections
     */
    future<> set_maximum_connections(unsigned nr);

    /**
     * \brief Closes the client
     *
     * Client must be closed before destruction unconditionally
     */
    future<> close() noexcept;

    /**
     * \brief Returns the total number of connections
     */

    unsigned connections_nr() const noexcept {
        return _nr_connections;
    }

    /**
     * \brief Returns the number of idle connections
     */

    unsigned idle_connections_nr() const noexcept {
        return _pool.size();
    }

    /**
     * \brief Returns the total number of connection factory invocations made so far
     *
     * This is the monotonically-increasing counter describing how "frequently" the
     * client kicks its factory for new connections.
     */

    unsigned long total_new_connections_nr() const noexcept {
        return _total_new_connections;
    }

    /**
     * \brief Returns the integrated_length<> for the number of requests waiting for connection
     *
     * The caller may choose to
     * - export the immediate .value() as GAUGE metrics or
     * - export the .integral() value as COUNTER metrics
     *
     * The latter option is preferred, when rate()-d it provides an average over scrape time
     * value of the queue length.
     */
    const auto& integrated_requests_queued() const noexcept {
        return _requests_queued;
    }

    /**
     * \brief Returns the per-method HTTP statistics
     *
     * This is a container holding per-method I/O statistics indexed by operation type.
     */
    const http::client_stats& get_stats() const noexcept {
        return _http_stats;
    }
};

} // http namespace

} // seastar namespace
