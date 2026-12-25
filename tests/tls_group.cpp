// Which key exchange a connection agreed on, the end to end tests run it against servers that take only some groups
//
// ansekai_tls_group tls <host> <port> <ca pem file or -> [twice]  TLS over TCP, like HTTPS and WebSockets, twice says if the second one resumed
// ansekai_tls_group quic <host> <port> <ca pem file or -> <path> [twice]  WebTransport, the path with its query
//
// The ca "insecure" is insecure_tls of the SDK, it only skips the check of a server on this machine
//
// It prints the group, like X25519MLKEM768, or FAILED and why. Over QUIC several threads ask the server whether it is there first, each has to hear it
#include "net.hpp"
#include "tls.hpp"
#include "webtransport.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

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

    bool insecure = std::string(argv[4]) == "insecure";

    if (std::string(argv[4]) != "-" && !insecure)
    {
        std::ifstream file(argv[4]);
        std::stringstream text;

        text << file.rdbuf();
        ca = text.str();
    }

    ansekai::tls::Config config(ca, insecure, 5000);
    std::string error;

    if (mode == "quic")
    {
        // twice after the path: the second session comes back with the ticket of the first
        bool again = argc > 6 && std::string(argv[6]) == "twice";

        for (int round = 0; round < (again ? 2 : 1); round++)
        {
            ansekai::wt::Transport transport(config, 5000);

            if (!transport.open(host, port, argc > 5 ? argv[5] : "/", error))
            {
                std::cout << "FAILED " << error << "\n";
                return 1;
            }

            // The ticket comes in a packet right after the handshake, the reader takes it meanwhile
            std::this_thread::sleep_for(std::chrono::milliseconds(again ? 300 : 0));

            // Threads that ask whether the server is there at the same moment all hear it
            transport.listen([](const std::string &) {}, [] {});

            for (int turn = 0; turn < 100; turn++)
            {
                std::atomic<int> unheard{0};
                std::vector<std::thread> asking;

                for (int index = 0; index < 3; index++)
                {
                    asking.emplace_back([&] { unheard += !transport.answers(2000); });
                }

                for (auto &thread : asking)
                {
                    thread.join();
                }

                if (unheard > 0)
                {
                    std::cout << "FAILED " << unheard << " of 3 threads that asked at once heard nothing\n";
                    return 1;
                }
            }

            if (round == (again ? 1 : 0))
            {
                std::cout << transport.group() << (again ? (transport.resumed() ? " resumed" : " full") : "") << "\n";
            }

            transport.close();
        }

        return 0;
    }

    // twice: a second connection to the same server comes back with the ticket of the first one
    bool twice = argc > 5 && std::string(argv[5]) == "twice";

    for (int round = 0; round < (twice ? 2 : 1); round++)
    {
        ansekai::net::Socket socket;
        ansekai::tls::Session session(config, socket);

        if (!socket.connect(host, port, 5000, error) || !session.handshake(host, port, error))
        {
            std::cout << "FAILED " << error << "\n";
            return 1;
        }

        // A request the server answers, its tickets come with or right after the answer and are read with it
        const std::string line = "GET / HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
        unsigned char chunk[4096];

        session.send(reinterpret_cast<const unsigned char *>(line.data()), line.size());
        session.stop_waiting();

        for (int wait = 0; wait < 30 && session.receive(chunk, sizeof(chunk)) != ansekai::net::kClosed; wait++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (round == (twice ? 1 : 0))
        {
            std::cout << session.group() << (twice ? (session.resumed() ? " resumed" : " full") : "") << "\n";
        }
    }

    return 0;
}
