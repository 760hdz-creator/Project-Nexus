// Loopback/LAN transport over TCP (see transport.h). Frame on the wire: u32 size (type + payload, little
// endian), u8 type, payload. One receive thread fills a queue; the game thread polls it.
#include "transport.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using Socket = SOCKET;
static void CloseSocket(Socket s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using Socket = int;
constexpr Socket INVALID_SOCKET = -1;
static void CloseSocket(Socket s) { close(s); }
#endif

namespace net
{
namespace
{
// Player peers: the host has one per joiner (index = joiner order), a joiner/spectator has one (the host).
struct Peer
{
    Socket sock = INVALID_SOCKET;
    std::atomic<bool> up{ false };
};
std::vector<std::shared_ptr<Peer>> g_peers;
bool g_abortWait = false;
std::atomic<bool> g_connected{ false }; // every peer still up
std::mutex g_lock, g_sendLock;
std::condition_variable g_cv;
std::deque<Message> g_queue;
std::deque<std::chrono::steady_clock::time_point> g_due; // per queued message: when it may be delivered
// PM_NET_LAG=<ms>: test latency, every received message is held this long before delivery.
const std::chrono::milliseconds g_lag{ std::getenv("PM_NET_LAG") ? std::atoi(std::getenv("PM_NET_LAG")) : 0 };

bool Startup()
{
#ifdef _WIN32
    static bool done = false;
    if (!done)
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
            return false;
        done = true;
    }
#endif
    return true;
}

bool RecvAll(Socket sock, void* p, size_t n)
{
    auto* b = static_cast<char*>(p);
    while (n)
    {
        const int got = recv(sock, b, int(n), 0);
        if (got <= 0)
            return false;
        b += got;
        n -= size_t(got);
    }
    return true;
}

// One framed message from `sock` (false when the connection closed).
bool RecvMessage(Socket sock, Message& m)
{
    uint8_t head[5];
    if (!RecvAll(sock, head, 5))
        return false;
    const uint32_t size = uint32_t(head[0]) | (uint32_t(head[1]) << 8) | (uint32_t(head[2]) << 16) | (uint32_t(head[3]) << 24);
    if (size == 0)
        return false;
    m.type = head[4];
    m.data.resize(size - 1);
    return size == 1 || RecvAll(sock, m.data.data(), m.data.size());
}

std::vector<char> Framed(uint8_t type, const void* data, size_t size)
{
    const uint32_t n = uint32_t(size + 1);
    std::vector<char> buf(5 + size);
    buf[0] = char(n), buf[1] = char(n >> 8), buf[2] = char(n >> 16), buf[3] = char(n >> 24), buf[4] = char(type);
    if (size)
        std::memcpy(buf.data() + 5, data, size);
    return buf;
}

bool SendAll(Socket sock, const char* p, size_t left)
{
    while (left)
    {
        const int sent = send(sock, p, int(left), 0);
        if (sent <= 0)
            return false;
        p += sent;
        left -= size_t(sent);
    }
    return true;
}

void Reader(std::shared_ptr<Peer> peer, uint8_t from)
{
    for (;;)
    {
        Message m;
        if (!RecvMessage(peer->sock, m))
            break;
        m.from = from;
        {
            std::lock_guard<std::mutex> l(g_lock);
            g_queue.push_back(std::move(m));
            g_due.push_back(std::chrono::steady_clock::now() + g_lag);
        }
        g_cv.notify_one();
    }
    peer->up = false;
    g_connected = false;
    g_cv.notify_all();
    std::printf("[net] peer %u disconnected\n", from);
    std::fflush(stdout);
}

// A listening socket's bind option. Windows: exclusive, because it lets a second listener bind a port in use (with
// SO_REUSEADDR, and by default for 127.0.0.1 next to 0.0.0.0): a pm_net left over from an earlier game held
// 127.0.0.1:28100 and took the connection meant for this game, which then waited for its peer forever.
void ListenOption(Socket l)
{
    int one = 1;
#ifdef _WIN32
    setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof(one));
#else
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#endif
}

void Started(Socket s)
{
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    auto peer = std::make_shared<Peer>();
    peer->sock = s;
    peer->up = true;
    g_peers.push_back(peer);
    g_connected = true;
    std::thread(Reader, peer, uint8_t(g_peers.size() - 1)).detach();
}
} // namespace

bool Listen(uint16_t port, void (*idle)(), int count)
{
    if (!Startup())
        return false;
    Socket l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET)
        return false;
    ListenOption(l);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0)
    {
        std::printf("[net] cannot listen on port %u\n", port);
        CloseSocket(l);
        return false;
    }
    std::printf("[net] waiting for %d peer(s) on port %u\n", count, port);
    std::fflush(stdout);
    g_abortWait = false;
    while (int(g_peers.size()) < count)
    {
        while (idle)
        {
            if (g_abortWait)
            {
                CloseSocket(l);
                std::printf("[net] stopped waiting for peers\n");
                Close();
                return false;
            }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(l, &fds);
            timeval tv{ 0, 16000 };
            if (select(int(l + 1), &fds, nullptr, nullptr, &tv) > 0)
                break;
            idle();
        }
        Socket s = accept(l, nullptr, nullptr);
        if (s == INVALID_SOCKET)
        {
            CloseSocket(l);
            Close();
            return false;
        }
        Started(s);
        std::printf("[net] peer %zu connected\n", g_peers.size() - 1);
        std::fflush(stdout);
    }
    CloseSocket(l);
    return true;
}

int PeerCount() { return int(g_peers.size()); }

void AbortWait() { g_abortWait = true; }

bool Connect(const char* address, uint16_t port, void (*idle)())
{
    g_abortWait = false;
    if (!Startup())
        return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, address, &a.sin_addr) != 1)
        return false;
    for (int tries = 0; tries < (idle ? 3000 : 300); ++tries)
    {
        Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
            return false;
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0)
        {
            Started(s);
            std::printf("[net] connected to %s:%u\n", address, port);
            return true;
        }
        CloseSocket(s);
        if (g_abortWait)
            break;
        if (!idle)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        else
            for (int k = 0; k < 6; ++k)
                idle();
    }
    std::printf("[net] no host at %s:%u\n", address, port);
    return false;
}

bool SendTo(int peer, uint8_t type, const void* data, size_t size)
{
    if (peer < 0 || peer >= int(g_peers.size()) || !g_peers[peer]->up)
        return false;
    const std::vector<char> buf = Framed(type, data, size);
    std::lock_guard<std::mutex> l(g_sendLock);
    return SendAll(g_peers[peer]->sock, buf.data(), buf.size());
}

bool Send(uint8_t type, const void* data, size_t size)
{
    if (!g_connected)
        return false;
    const std::vector<char> buf = Framed(type, data, size);
    std::lock_guard<std::mutex> l(g_sendLock);
    bool ok = true;
    for (auto& p : g_peers)
        ok = SendAll(p->sock, buf.data(), buf.size()) && ok;
    return ok;
}

bool Poll(Message& out)
{
    std::lock_guard<std::mutex> l(g_lock);
    if (g_queue.empty() || g_due.front() > std::chrono::steady_clock::now())
        return false;
    out = std::move(g_queue.front());
    g_queue.pop_front();
    g_due.pop_front();
    return true;
}

bool Wait(Message& out, int timeoutMs)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::unique_lock<std::mutex> l(g_lock);
    g_cv.wait_until(l, end, [] { return !g_queue.empty() || !g_connected; });
    if (g_queue.empty())
        return false;
    if (g_due.front() > end) // held back by PM_NET_LAG past our window: still take the whole timeout (returned
    {                        // at once before: callers that count timeouts per call spun through theirs)
        l.unlock();
        std::this_thread::sleep_until(end);
        return false;
    }
    const auto due = g_due.front();
    l.unlock();
    std::this_thread::sleep_until(due);
    l.lock();
    out = std::move(g_queue.front());
    g_queue.pop_front();
    g_due.pop_front();
    return true;
}

bool Connected() { return g_connected; }

void Close()
{
    for (auto& p : g_peers)
        if (p->sock != INVALID_SOCKET)
            CloseSocket(p->sock);
    g_peers.clear(); // readers keep their own shared_ptr until their recv fails
    g_connected = false;
}

// ---- Spectators (host side) ----
namespace
{
struct Spectator
{
    Socket sock = INVALID_SOCKET;
    std::atomic<bool> up{ true };
    std::mutex lock;
    std::condition_variable cv;
    std::deque<std::vector<char>> out; // framed messages waiting for the writer thread
};
std::mutex g_specLock;                           // guards g_specs and g_specEvents
std::vector<std::shared_ptr<Spectator>> g_specs; // index = spectator id
std::deque<std::pair<int, Message>> g_specEvents;
bool g_specServing = false;

void SpecWriter(std::shared_ptr<Spectator> sp)
{
    for (;;)
    {
        std::vector<char> buf;
        {
            std::unique_lock<std::mutex> l(sp->lock);
            sp->cv.wait(l, [&] { return !sp->out.empty() || !sp->up; });
            if (!sp->up)
                return;
            buf = std::move(sp->out.front());
            sp->out.pop_front();
        }
        if (!SendAll(sp->sock, buf.data(), buf.size()))
        {
            sp->up = false;
            return;
        }
    }
}

void SpecReader(int id, std::shared_ptr<Spectator> sp)
{
    for (;;)
    {
        Message m;
        if (!sp->up || !RecvMessage(sp->sock, m))
            break;
        std::lock_guard<std::mutex> l(g_specLock);
        g_specEvents.push_back({ id, std::move(m) });
    }
    {
        std::lock_guard<std::mutex> l(sp->lock);
        sp->up = false;
    }
    sp->cv.notify_all();
    std::printf("[net] spectator %d disconnected\n", id);
    std::fflush(stdout);
}

void SpecAcceptor(Socket l)
{
    for (;;)
    {
        Socket s = accept(l, nullptr, nullptr);
        if (s == INVALID_SOCKET)
            return;
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
        auto sp = std::make_shared<Spectator>();
        sp->sock = s;
        int id;
        {
            std::lock_guard<std::mutex> g(g_specLock);
            id = int(g_specs.size());
            g_specs.push_back(sp);
            g_specEvents.push_back({ id, Message{} }); // type 0: connected
        }
        std::thread(SpecWriter, sp).detach();
        std::thread(SpecReader, id, sp).detach();
        std::printf("[net] spectator %d connected\n", id);
        std::fflush(stdout);
    }
}

std::shared_ptr<Spectator> SpecGet(int id)
{
    std::lock_guard<std::mutex> l(g_specLock);
    return id >= 0 && size_t(id) < g_specs.size() ? g_specs[size_t(id)] : nullptr;
}

void SpecQueue(const std::shared_ptr<Spectator>& sp, const std::vector<char>& buf)
{
    {
        std::lock_guard<std::mutex> l(sp->lock);
        if (!sp->up)
            return;
        sp->out.push_back(buf);
    }
    sp->cv.notify_one();
}
} // namespace

void SpecServe(uint16_t port)
{
    if (g_specServing || !Startup())
        return;
    Socket l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET)
        return;
    ListenOption(l);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 8) != 0)
    {
        std::printf("[net] cannot listen for spectators on port %u\n", port);
        CloseSocket(l);
        return;
    }
    g_specServing = true;
    std::thread(SpecAcceptor, l).detach();
    std::printf("[net] spectators: port %u\n", port);
    std::fflush(stdout);
}

bool SpecPoll(int& id, Message& out)
{
    std::lock_guard<std::mutex> l(g_specLock);
    if (g_specEvents.empty())
        return false;
    id = g_specEvents.front().first;
    out = std::move(g_specEvents.front().second);
    g_specEvents.pop_front();
    return true;
}

void SpecSend(int id, uint8_t type, const void* data, size_t size)
{
    if (auto sp = SpecGet(id); sp && sp->up)
        SpecQueue(sp, Framed(type, data, size));
}

void SpecSendAll(uint8_t type, const void* data, size_t size)
{
    std::vector<std::shared_ptr<Spectator>> all;
    {
        std::lock_guard<std::mutex> l(g_specLock);
        all = g_specs;
    }
    const std::vector<char> buf = Framed(type, data, size);
    for (auto& sp : all)
        if (sp->up)
            SpecQueue(sp, buf);
}

void SpecDrop(int id)
{
    if (auto sp = SpecGet(id))
    {
        {
            std::lock_guard<std::mutex> l(sp->lock);
            sp->up = false;
        }
        sp->cv.notify_all();
        CloseSocket(sp->sock); // ends the reader
    }
}
} // namespace net
