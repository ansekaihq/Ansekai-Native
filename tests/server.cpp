#include "server.hpp"

#include "tls.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

/**
 * Constants
 */
constexpr int kQuietMs = 5000; // A client that says nothing for this long is taken as gone

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL; // A client that went away is an error, not a signal that ends the test
#else
constexpr int kSendFlags = 0; // Apple says it on the socket
#endif

namespace
{
    struct Random
    {
        mbedtls_entropy_context entropy;
        mbedtls_ctr_drbg_context random;

        Random()
        {
            ansekai::tls::start();
            mbedtls_entropy_init(&entropy);
            mbedtls_ctr_drbg_init(&random);
            mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, nullptr, 0);
        }

        ~Random()
        {
            mbedtls_ctr_drbg_free(&random);
            mbedtls_entropy_free(&entropy);
        }
    };

    // A certificate signed by the issuer, for a key of its own that comes back in PEM
    std::string write_certificate(Random &random, mbedtls_pk_context &key, const char *subject, mbedtls_pk_context &issuer_key, const char *issuer, bool authority, bool for_server)
    {
        mbedtls_x509write_cert certificate;
        unsigned char serial[1] = {static_cast<unsigned char>(authority ? 1 : 2)};
        unsigned char pem[4096];
        char name[] = "localhost";
        mbedtls_x509_san_list names{};
        mbedtls_asn1_sequence usage{};

        names.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        names.node.san.unstructured_name.p = reinterpret_cast<unsigned char *>(name);
        names.node.san.unstructured_name.len = std::strlen(name);
        usage.buf.tag = MBEDTLS_ASN1_OID;
        usage.buf.p = reinterpret_cast<unsigned char *>(const_cast<char *>(for_server ? MBEDTLS_OID_SERVER_AUTH : MBEDTLS_OID_CLIENT_AUTH));
        usage.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);

        mbedtls_x509write_crt_init(&certificate);
        mbedtls_x509write_crt_set_version(&certificate, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&certificate, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_serial_raw(&certificate, serial, sizeof(serial));
        mbedtls_x509write_crt_set_validity(&certificate, "20200101000000", "20991231235959");
        mbedtls_x509write_crt_set_subject_name(&certificate, subject);
        mbedtls_x509write_crt_set_issuer_name(&certificate, issuer);
        mbedtls_x509write_crt_set_subject_key(&certificate, &key);
        mbedtls_x509write_crt_set_issuer_key(&certificate, &issuer_key);
        mbedtls_x509write_crt_set_basic_constraints(&certificate, authority ? 1 : 0, -1);

        if (!authority)
        {
            mbedtls_x509write_crt_set_subject_alternative_name(&certificate, &names);
            mbedtls_x509write_crt_set_ext_key_usage(&certificate, &usage);
        }

        int result = mbedtls_x509write_crt_pem(&certificate, pem, sizeof(pem), mbedtls_ctr_drbg_random, &random.random);

        mbedtls_x509write_crt_free(&certificate);
        return result == 0 ? reinterpret_cast<const char *>(pem) : "";
    }

    void new_key(Random &random, mbedtls_pk_context &key)
    {
        mbedtls_pk_init(&key);
        mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), mbedtls_ctr_drbg_random, &random.random);
    }

    // Bytes of a socket within the time, 0 when it ended
    int wait_and_read(int socket, unsigned char *data, std::size_t size)
    {
        pollfd entry{socket, POLLIN, 0};

        return poll(&entry, 1, kQuietMs) > 0 ? static_cast<int>(recv(socket, data, size, 0)) : 0;
    }

    int send_bio(void *context, const unsigned char *data, std::size_t size)
    {
        return static_cast<int>(send(*static_cast<int *>(context), data, size, kSendFlags));
    }

    int receive_bio(void *context, unsigned char *data, std::size_t size)
    {
        return wait_and_read(*static_cast<int *>(context), data, size);
    }

    struct Plain : test::Connection
    {
        int socket;

        explicit Plain(int handle) : socket(handle)
        {
        }

        void write(const std::string &bytes) override
        {
            send(socket, bytes.data(), bytes.size(), kSendFlags);
        }

        void finish() override
        {
            shutdown(socket, SHUT_WR);
        }

        std::string read() override
        {
            unsigned char chunk[16384];
            int got = wait_and_read(socket, chunk, sizeof(chunk));

            return got > 0 ? std::string(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(got)) : "";
        }
    };

    struct Secure : test::Connection
    {
        int socket;
        mbedtls_ssl_context context;

        Secure(int handle, const mbedtls_ssl_config &config) : socket(handle)
        {
            mbedtls_ssl_init(&context);
            mbedtls_ssl_setup(&context, &config);
            mbedtls_ssl_set_bio(&context, &socket, send_bio, receive_bio, nullptr);
        }

        ~Secure()
        {
            mbedtls_ssl_close_notify(&context);
            mbedtls_ssl_free(&context);
        }

        void write(const std::string &bytes) override
        {
            for (std::size_t sent = 0; sent < bytes.size();)
            {
                int written = mbedtls_ssl_write(&context, reinterpret_cast<const unsigned char *>(bytes.data()) + sent, bytes.size() - sent);

                if (written <= 0)
                {
                    return;
                }

                sent += static_cast<std::size_t>(written);
            }
        }

        std::string read() override
        {
            unsigned char chunk[16384];
            int got = mbedtls_ssl_read(&context, chunk, sizeof(chunk));

            return got > 0 ? std::string(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(got)) : "";
        }
    };
} // namespace

struct test::Server::Tls
{
    Random random;
    mbedtls_x509_crt certificate;
    mbedtls_pk_context key;
    mbedtls_ssl_config config;

    Tls(const Certificate &made, bool old)
    {
        mbedtls_x509_crt_init(&certificate);
        mbedtls_pk_init(&key);
        mbedtls_ssl_config_init(&config);
        mbedtls_x509_crt_parse(&certificate, reinterpret_cast<const unsigned char *>(made.certificate.c_str()), made.certificate.size() + 1);
        mbedtls_pk_parse_key(&key, reinterpret_cast<const unsigned char *>(made.key.c_str()), made.key.size() + 1, nullptr, 0, mbedtls_ctr_drbg_random, &random.random);
        mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_rng(&config, mbedtls_ctr_drbg_random, &random.random);
        mbedtls_ssl_conf_own_cert(&config, &certificate, &key);
        mbedtls_ssl_conf_max_tls_version(&config, old ? MBEDTLS_SSL_VERSION_TLS1_2 : MBEDTLS_SSL_VERSION_TLS1_3);
    }

    ~Tls()
    {
        mbedtls_ssl_config_free(&config);
        mbedtls_pk_free(&key);
        mbedtls_x509_crt_free(&certificate);
    }
};

test::Certificate test::make_certificate(bool for_server)
{
    Random random;
    Certificate made;
    mbedtls_pk_context root;
    mbedtls_pk_context key;
    unsigned char pem[2048];

    new_key(random, root);
    new_key(random, key);
    made.ca = write_certificate(random, root, "CN=Ansekai Test Root", root, "CN=Ansekai Test Root", true, true);
    made.certificate = write_certificate(random, key, "CN=localhost", root, "CN=Ansekai Test Root", false, for_server);

    if (mbedtls_pk_write_key_pem(&key, pem, sizeof(pem)) == 0)
    {
        made.key = reinterpret_cast<const char *>(pem);
    }

    mbedtls_pk_free(&root);
    mbedtls_pk_free(&key);
    return made;
}

std::string test::Connection::read(std::size_t size)
{
    while (buffer_.size() < size)
    {
        std::string more = read();

        if (more.empty())
        {
            return "";
        }

        buffer_ += more;
    }

    std::string bytes = buffer_.substr(0, size);

    buffer_.erase(0, size);
    return bytes;
}

std::string test::Connection::request()
{
    std::size_t end;

    while ((end = buffer_.find("\r\n\r\n")) == std::string::npos)
    {
        std::string more = read();

        if (more.empty())
        {
            return "";
        }

        buffer_ += more;
    }

    std::string head = read(end + 4);
    auto length = head.find("Content-Length: ");

    return length == std::string::npos ? head : head + read(static_cast<std::size_t>(std::atoi(head.c_str() + length + 16)));
}

test::Server::Server(Talk talk, const Certificate *certificate, bool old) : talk_(std::move(talk)), tls_(certificate ? std::make_unique<Tls>(*certificate, old) : nullptr)
{
    sockaddr_in address{};
    socklen_t size = sizeof(address);

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    listener_ = socket(AF_INET, SOCK_STREAM, 0);

    if (bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener_, 16) != 0 ||
        getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &size) != 0)
    {
        std::puts("FAILED a server for the test");
        std::exit(1);
    }

    port_ = ntohs(address.sin_port);
    acceptor_ = std::thread([this] { accept(); });
}

test::Server::~Server()
{
    stopping_ = true;
    acceptor_.join();
    close(listener_);

    {
        std::lock_guard lock(mutex_);

        for (int socket : open_)
        {
            shutdown(socket, SHUT_RDWR);
        }
    }

    for (auto &thread : threads_)
    {
        thread.join();
    }

    for (int socket : open_)
    {
        close(socket);
    }
}

int test::Server::port() const
{
    return port_;
}

int test::Server::connections() const
{
    return connections_;
}

void test::Server::accept()
{
    while (!stopping_)
    {
        pollfd entry{listener_, POLLIN, 0};

        if (poll(&entry, 1, 50) <= 0)
        {
            continue;
        }

        int socket = ::accept(listener_, nullptr, nullptr);

        if (socket < 0)
        {
            continue;
        }

#if defined(SO_NOSIGPIPE)
        int one = 1;

        setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        connections_++;

        std::lock_guard lock(mutex_);

        open_.push_back(socket);
        threads_.emplace_back([this, socket] {
            if (!tls_)
            {
                Plain connection(socket);

                talk_(connection);
            }
            else
            {
                Secure connection(socket, tls_->config);

                if (mbedtls_ssl_handshake(&connection.context) == 0)
                {
                    talk_(connection);
                }
            }

            shutdown(socket, SHUT_RDWR);
        });
    }
}

test::Server::Talk test::answers(std::function<Reply(const std::string &path, const std::string &request)> reply)
{
    return [reply = std::move(reply)](Connection &connection) {
        for (std::string request = connection.request(); !request.empty(); request = connection.request())
        {
            auto start = request.find(' ') + 1;
            auto [status, body] = reply(request.substr(start, request.find(' ', start) - start), request);

            connection.write("HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        }
    };
}

std::string test::upgrade(const std::string &request)
{
    std::string key = request.substr(request.find("Sec-WebSocket-Key: ") + 19, 24) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[20];
    unsigned char proof[64];
    std::size_t size = 0;

    mbedtls_sha1(reinterpret_cast<const unsigned char *>(key.data()), key.size(), digest);
    mbedtls_base64_encode(proof, sizeof(proof), &size, digest, sizeof(digest));

    return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + std::string(reinterpret_cast<const char *>(proof), size) + "\r\n\r\n";
}

std::string test::server_frame(unsigned char opcode, const std::string &text)
{
    std::string head(1, static_cast<char>(0x80 | opcode));

    if (text.size() < 126)
    {
        return head + static_cast<char>(text.size()) + text;
    }

    return head + static_cast<char>(126) + static_cast<char>(text.size() >> 8) + static_cast<char>(text.size() & 0xFF) + text;
}

std::string test::client_frame(Connection &connection)
{
    std::string head = connection.read(std::size_t{2});

    if (head.empty() || (head[1] & 0x80) == 0)
    {
        return "";
    }

    std::size_t size = head[1] & 0x7F;
    std::size_t more = size == 126 ? 2 : size == 127 ? 8 : 0;

    if (more > 0)
    {
        size = 0;

        for (unsigned char byte : connection.read(more))
        {
            size = size << 8 | byte;
        }
    }

    std::string mask = connection.read(std::size_t{4});
    std::string text = size == 0 ? "" : connection.read(size);

    if (mask.empty() || text.size() != size)
    {
        return "";
    }

    for (std::size_t index = 0; index < text.size(); index++)
    {
        text[index] = static_cast<char>(text[index] ^ mask[index % 4]);
    }

    return head[0] + text;
}

bool test::check(bool ok, const std::string &what)
{
    if (!ok)
    {
        std::printf("FAILED %s\n", what.c_str());
        std::fflush(stdout);
    }

    return ok;
}
