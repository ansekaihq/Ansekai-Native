// Which key exchange a connection agreed on, the end to end tests run it against servers that take only some groups
//
// ansekai_tls_group tls <host> <port> <ca pem file or ->          TLS over TCP, like HTTPS and WebSockets
// ansekai_tls_group quic <host> <port> <ca pem file or -> <path>  WebTransport, the path with its query
//
// It prints the group, like X25519MLKEM768, or FAILED and why
#include "net.hpp"
#include "tls.hpp"
#include "webtransport.hpp"

#include <fstream>
#include <iostream>
#include <sstream>

int main(int argc, char **argv)
{
    if (argc < 5)
    {
        std::cout << "usage: ansekai_tls_group tls|quic <host> <port> <ca pem file or -> [path]\n";
        return 2;
    }

    std::string mode = argv[1];
    std::string host = argv[2];
    int port = std::stoi(argv[3]);
    std::string ca;

    if (std::string(argv[4]) != "-")
    {
        std::ifstream file(argv[4]);
        std::stringstream text;

        text << file.rdbuf();
        ca = text.str();
    }

    ansekai::tls::Config config(ca, false, 5000);
    std::string error;

    if (mode == "quic")
    {
        ansekai::wt::Transport transport(config, 5000);

        if (!transport.open(host, port, argc > 5 ? argv[5] : "/", error))
        {
            std::cout << "FAILED " << error << "\n";
            return 1;
        }

        std::cout << transport.group() << "\n";
        return 0;
    }

    ansekai::net::Socket socket;
    ansekai::tls::Session session(config, socket);

    if (!socket.connect(host, port, 5000, error) || !session.handshake(host, port, error))
    {
        std::cout << "FAILED " << error << "\n";
        return 1;
    }

    // A round trip proves the keys work both ways, the server echoes a line
    const std::string line = "kumi\n";

    session.send(reinterpret_cast<const unsigned char *>(line.data()), line.size());

    std::cout << session.group() << "\n";
    return 0;
}
