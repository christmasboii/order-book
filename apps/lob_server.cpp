// TCP order gateway in front of the matching engine.
//
//   network thread:  accept / read lines / parse  -> Engine::submit
//   matching thread: Engine::run (owns the book)
//   network thread:  Engine::poll -> format -> write to the right socket
//
// The network thread is the single producer and the single consumer of the
// engine's two SPSC queues, which is exactly what those queues require.
// Uses select() so the same code builds on Linux, macOS and Windows.
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t INVALID_SOCKET = -1;
static void close_socket(socket_t s) { close(s); }
#endif

#include "lob/engine.hpp"
#include "lob/protocol.hpp"

using namespace lob;

struct Client {
    socket_t sock;
    std::string inbuf;
};

int main(int argc, char** argv) {
    const int port = argc > 1 ? std::atoi(argv[1]) : 9000;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    socket_t listener = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<unsigned short>(port));
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(listener, 16) != 0) {
        std::fprintf(stderr, "cannot listen on port %d\n", port);
        return 1;
    }
    std::printf("order gateway listening on 127.0.0.1:%d\n", port);

    Engine engine(1 << 16);
    engine.start();
    std::map<std::uint32_t, Client> clients;
    std::uint32_t next_client = 1;

    for (;;) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(listener, &rd);
        socket_t maxfd = listener;
        for (auto& [id, c] : clients) {
            FD_SET(c.sock, &rd);
            if (c.sock > maxfd) maxfd = c.sock;
        }
        timeval tv{0, 1000};  // wake every 1ms to flush engine events
        int n = select(static_cast<int>(maxfd + 1), &rd, nullptr, nullptr, &tv);

        if (n > 0 && FD_ISSET(listener, &rd)) {
            socket_t s = accept(listener, nullptr, nullptr);
            if (s != INVALID_SOCKET) {
                // Disable Nagle: send small replies immediately instead of batching.
                setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof yes);
                clients[next_client] = Client{s, {}};
                std::printf("client %u connected\n", next_client);
                ++next_client;
            }
        }

        for (auto it = clients.begin(); n > 0 && it != clients.end();) {
            Client& c = it->second;
            if (!FD_ISSET(c.sock, &rd)) { ++it; continue; }
            char buf[4096];
            int got = recv(c.sock, buf, sizeof buf, 0);
            if (got <= 0) {
                std::printf("client %u disconnected\n", it->first);
                close_socket(c.sock);
                it = clients.erase(it);
                continue;
            }
            c.inbuf.append(buf, static_cast<std::size_t>(got));
            std::size_t pos;
            while ((pos = c.inbuf.find('\n')) != std::string::npos) {
                std::string line = c.inbuf.substr(0, pos);
                c.inbuf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                if (auto cmd = proto::parse(line, it->first)) {
                    while (!engine.submit(*cmd)) {}
                } else {
                    const char* err = "ERROR bad command\n";
                    send(c.sock, err, static_cast<int>(std::strlen(err)), 0);
                }
            }
            ++it;
        }

        Event e;
        while (engine.poll(e)) {
            auto it = clients.find(e.client);
            if (it == clients.end()) continue;  // client already gone
            std::string out = proto::format(e);
            send(it->second.sock, out.data(), static_cast<int>(out.size()), 0);
        }
    }
}
