// Giving up on a connect() that hangs: a server whose backlog is full
// ignores new connections, and a client that doesn't give up waits for
// its TCP to give up, which takes minutes.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/timer.hh>
#include <seastar/net/api.hh>
#include <fmt/format.h>
#include <chrono>
#include <exception>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;
using clk = std::chrono::steady_clock;

// snippet: connect
// Connects to addr, or fails if that takes longer than timeout.
future<connected_socket> connect(socket_address addr,
                                 std::chrono::milliseconds timeout) {
    auto s = make_socket();
    timer<> giving_up([&s] { s.shutdown(); });
    giving_up.arm(timeout);
    co_return co_await s.connect(addr);
}
// end snippet: connect

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] -> future<> {
        // A server that never accepts, with a backlog of one, which two
        // connections fill (Linux takes one more than the backlog).
        listen_options lo;
        lo.listen_backlog = 1;
        auto listener = listen(make_ipv4_address({"127.0.0.1", 0}), lo);
        auto addr = listener.local_address();
        std::vector<connected_socket> waiting;
        waiting.push_back(co_await connect(addr));
        waiting.push_back(co_await connect(addr));
        // snippet: try
        auto start = clk::now();
        try {
            auto s = co_await connect(addr, 200ms);
            fmt::print("connected\n");
        } catch (std::exception& e) {
            fmt::print("gave up after {:.2f} s: {}\n",
                       std::chrono::duration<double>(clk::now() - start).count(),
                       e.what());
        }
        // end snippet: try
        listener.abort_accept();
    });
}
