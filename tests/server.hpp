// A server on this machine for the tests that reach inside the library: plain, or over TLS with a certificate made for the run
// Every connection has a thread of its own and says what the test tells it to, right or wrong
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace test
{
    struct Certificate
    {
        std::string ca; // PEM, a client that trusts it takes the other one
        std::string certificate;
        std::string key;
    };

    // For localhost, made to be the one of a server or only the one of a client
    Certificate make_certificate(bool for_server);

    // One connection a client opened
    class Connection
    {
    public:
        virtual ~Connection() = default;

        // Send bytes as they are
        virtual void write(const std::string &bytes) = 0;

        // Say that nothing more comes and go on reading, only without TLS
        virtual void finish()
        {
        }

        // Wait for the next bytes, empty when the client is gone or said nothing for some seconds
        virtual std::string read() = 0;

        // The next request with its body, empty when the client is gone
        std::string request();

        // Bytes until there are this many
        std::string read(std::size_t size);

    private:
        std::string buffer_;
    };

    class Server
    {
    public:
        using Talk = std::function<void(Connection &)>;

        // Plain when there is no certificate, old speaks TLS 1.2 at most
        explicit Server(Talk talk, const Certificate *certificate = nullptr, bool old = false);

        // Destructor
        ~Server();

        Server(const Server &) = delete;
        Server &operator=(const Server &) = delete;

        int port() const;

        // How many clients connected
        int connections() const;

    private:
        struct Tls;

        void accept();

        Talk talk_;
        std::unique_ptr<Tls> tls_;
        int listener_ = -1;
        int port_ = 0;
        std::atomic<int> connections_{0};
        std::atomic<bool> stopping_{false};
        std::mutex mutex_;
        std::vector<std::thread> threads_;
        std::vector<int> open_;
        std::thread acceptor_;
    };

    // A server that answers every request with JSON, what the function gives is {status, body}
    using Reply = std::pair<int, std::string>;
    Server::Talk answers(std::function<Reply(const std::string &path, const std::string &request)> reply);

    // The other side of a WebSocket: the answer to an upgrade, a frame to the client and the whole frame a client sent without its mask,
    // whose first byte is the opcode with the bit of the last part; empty when the client is gone
    std::string upgrade(const std::string &request);
    std::string server_frame(unsigned char opcode, const std::string &text);
    std::string client_frame(Connection &connection);

    // Print the check that failed, the name of a test ends its program with it
    bool check(bool ok, const std::string &what);
} // namespace test
