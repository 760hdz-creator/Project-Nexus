// Direct play (docs/design_online.md "Direct play"): the second way to play online, without Steam. Included by
// relay.cpp inside its anonymous namespace. One player hosts and gets a join code (the public IPv4 address and UDP
// port, 10 characters, XXXXX-XXXXX); the others join with the code or with an address. The game's data never passes
// through a server of ours.
//
// The game is unchanged, as with Steam: it talks TCP to this process on 127.0.0.1 (PM_NET=host|join, port 28100).
// Here every player is one UDP link that carries the game's byte stream in order and without loss (segments with
// sequence numbers, selective acks, resends), plus text lines of our own on a second channel (HELLO, WELCOME, ROOM,
// START, KICK, REFUSE). Star: every joiner links to the host; on the host each joiner gets its own connection to
// the game's port, like players 3-4 over Steam.
//
// Getting through routers: the host asks the router to forward its UDP port (UPnP) and reads the public address
// of its socket from two STUN servers (the code works without UPnP on most routers once both sides send). If a
// joiner cannot get in, it gives the host its own code and the host uses "Let in": both routers then open (hole
// punching). The meeting point (tools/meet_server.py) does that by itself: the host reports there while its room is
// open, a joiner asks there with the code, and both learn the other's address and send at once. It also gives two
// PCs behind one router their local addresses (few routers send a packet for their own public address back in).
// Without an answer from it everything works as before. A router that picks a new port per destination (symmetric NAT) needs a forwarded port or a VPN.
//
//   pm_net --direct-control <port>      for the launcher and the in-game Online menu (text lines, as --control):
//     in:  TAG <tag> | LIST <tag> | DHOST <tag> <udp port> | DJOIN <tag> <code or address[:port]> | LETIN <code or
//          address:port> | START | LEAVE | KICK <slot>
//     out: ME 0 Direct | LIST_END | NOTE <text> | DHOSTED <code|-> <lan address:port> <upnp 0|1> <open|symmetric|
//          unknown> | MYCODE <code> | JOINED 0 0 | ROOM priv <code|-> then MEMBER <slot> <slot> <name> lines and
//          ROOM_END | KICKED | GO host 0 <players> | GO join 0 | ERROR <text>
//   pm_net --direct-host <players> [--direct-port <udp port>] [--tag <tag>] [--game-connect <port>]
//   pm_net --direct-join <code or address[:port]> [--tag <tag>] [--game-listen <port>]
//                                       tests, no launcher: the host starts once <players> are in.
// Test hooks: PM_DIRECT_LAG=<ms> delays every packet sent, PM_DIRECT_LOSS=<percent> drops that share,
// PM_DIRECT_STUN=0|<host:port>, PM_DIRECT_UPNP=0, PM_DIRECT_MEET=0|<host:port>.
// Logs get shared: no address and no code is ever written to the log.
namespace direct
{
constexpr int kSeg = 1100;         // stream bytes per packet (fits every common MTU with the 11 byte header)
constexpr size_t kSmall = 200;     // a segment this short is repeated with the next ones
constexpr int kDefaultPort = 28120;
constexpr size_t kMaxPeers = 3;    // joiners: up to 4 players
constexpr uint8_t kProto = 1;
constexpr uint64_t kDeadMs = 15000;
enum : uint8_t { D_SYN = 1, D_SYNACK, D_DATA, D_ACK, D_PUNCH, D_BYE };
const char kB32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"; // Crockford base 32
uint64_t NowMs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void Put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
uint32_t Get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
struct Seg
{
    uint32_t seq = 0;
    std::vector<uint8_t> data;
    uint64_t sentAt = 0;
    int sends = 0;
    bool sacked = false;
};

struct Peer
{
    sockaddr_in addr{};
    uint32_t conn = 0;      // link id, chosen by the joiner
    int slot = 0;           // player number, 2-4 (host: set once the build tag matched)
    bool up = false;        // joiner: the host answered
    bool hello = false;     // host: tag checked, in the room
    bool dead = false;
    uint64_t lastSeen = 0, lastSent = 0, lossAt = 0, dropAt = 0;
    // Sending: out holds segments [sndUna, sndEnd); [sndUna, sndNxt) were sent at least once.
    std::deque<Seg> out;
    uint32_t sndUna = 0, sndNxt = 0, sndEnd = 0;
    double srtt = 0, cwnd = 64, ssthresh = 1024;
    int rto = 200;
    // Receiving
    uint32_t rcvNxt = 0;
    std::map<uint32_t, std::vector<uint8_t>> ahead; // segments after a gap
    std::vector<uint8_t> rx;                        // in-order bytes not yet a whole frame
    // This player's game connection (after START)
    SOCKET game = INVALID_SOCKET;
    std::deque<std::vector<uint8_t>> toGame;
};

using PeerPtr = std::shared_ptr<Peer>;
SOCKET g_udp = INVALID_SOCKET;
std::mutex g_lock; // all the state below, and every peer
std::condition_variable g_cv;
std::vector<PeerPtr> g_peers;
std::thread g_thread;
bool g_host = false, g_started = false, g_stop = false;
int g_autoStart = 0;            // tests: the host starts with this many players
int g_gamePort = 28100;
uint16_t g_port = 0;            // our UDP port
std::string g_tag, g_code;      // build tag; host: the join code
uint64_t g_joinSince = 0;       // joiner: first SYN
bool g_joinHasCode = false;     // joiner: it has a code of its own for "Let in" (waits longer)
SOCKET g_ctl = INVALID_SOCKET;
std::mutex g_ctlLock;
sockaddr_in g_stunSrv{};
bool g_stunOk = false;
struct Punch { sockaddr_in a; uint64_t until; };
std::vector<Punch> g_punch;
// Meeting point: its address (port 0: none), the code we report or ask for, and the cookie it gave us.
constexpr const char* kMeetServer = "meet.8gramlabs.com:28130";
constexpr int kMeetSize = 40;
sockaddr_in g_meetSrv{}, g_meetCode{};
uint8_t g_meetCookie[8] = {};
uint64_t g_meetNext = 0;
bool g_meetSeen = false, g_meetMet = false, g_meetNoRoom = false;
std::vector<sockaddr_in> g_paths; // joiner: every address the host may answer from

// To the launcher (or the log, in a test run). Lines with a code or an address are logged as their first word.
void Emit(const std::string& line)
{
    const size_t sp = line.find(' ');
    const std::string word = line.substr(0, sp);
    const bool priv = word == "DHOSTED" || word == "MYCODE" || word == "ROOM";
    Log("-> %s", priv ? word.c_str() : line.c_str());
    if (g_ctl == INVALID_SOCKET)
        return;
    std::lock_guard l(g_ctlLock);
    const std::string s = line + "\n";
    SendAll(g_ctl, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

// ---- Packets ------------------------------------------------------------------------------------------------
struct Lagged { uint64_t due; sockaddr_in to; std::vector<uint8_t> b; };
std::deque<Lagged> g_lagq;
int g_lagMs = -1, g_lossPct = 0;
uint32_t g_lossRng = 0x9E3779B9u;
void LagPump()
{
    const uint64_t now = NowMs();
    while (!g_lagq.empty() && g_lagq.front().due <= now)
    {
        const Lagged& q = g_lagq.front();
        sendto(g_udp, reinterpret_cast<const char*>(q.b.data()), int(q.b.size()), 0, reinterpret_cast<const sockaddr*>(&q.to), sizeof(q.to));
        g_lagq.pop_front();
    }
}

void RawSend(const sockaddr_in& to, const uint8_t* p, int n)
{
    if (g_lagMs < 0)
    {
        const char* e = std::getenv("PM_DIRECT_LAG");
        g_lagMs = e ? std::atoi(e) : 0;
        e = std::getenv("PM_DIRECT_LOSS");
        g_lossPct = e ? std::atoi(e) : 0;
        if (g_lagMs || g_lossPct)
            Log("test: %d ms lag, %d %% loss on sent packets", g_lagMs, g_lossPct);
    }
    if (g_lossPct)
    {
        g_lossRng ^= g_lossRng << 13, g_lossRng ^= g_lossRng >> 17, g_lossRng ^= g_lossRng << 5;
        if (int(g_lossRng % 100) < g_lossPct)
            return;
    }
    if (g_lagMs > 0)
    {
        g_lagq.push_back({ NowMs() + uint64_t(g_lagMs), to, std::vector<uint8_t>(p, p + n) });
        return;
    }
    sendto(g_udp, reinterpret_cast<const char*>(p), n, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

int Head(uint8_t* b, uint8_t type, uint32_t conn)
{
    b[0] = 'N', b[1] = 'X', b[2] = type;
    Put32(b + 3, conn);
    return 7;
}

void SendSmall(const sockaddr_in& to, uint8_t type, uint32_t conn)
{
    uint8_t b[8];
    int n = Head(b, type, conn);
    b[n++] = kProto;
    RawSend(to, b, n);
}

void SendSeg(Peer& p, Seg& s)
{
    uint8_t b[11 + kSeg];
    int n = Head(b, D_DATA, p.conn);
    Put32(b + n, s.seq);
    n += 4;
    std::memcpy(b + n, s.data.data(), s.data.size());
    RawSend(p.addr, b, n + int(s.data.size()));
    s.sentAt = p.lastSent = NowMs();
    s.sends++;
}

void SendAck(Peer& p)
{
    uint8_t b[19];
    int n = Head(b, D_ACK, p.conn);
    Put32(b + n, p.rcvNxt);
    uint64_t sack = 0; // bit i: segment rcvNxt + 1 + i is here
    for (const auto& a : p.ahead)
    {
        const uint32_t d = a.first - p.rcvNxt - 1;
        if (d < 64)
            sack |= 1ull << d;
    }
    Put32(b + n + 4, uint32_t(sack));
    Put32(b + n + 8, uint32_t(sack >> 32));
    RawSend(p.addr, b, n + 12);
    p.lastSent = NowMs();
}

void Flush(Peer& p)
{
    while (p.sndNxt < p.sndEnd && p.sndNxt - p.sndUna < uint32_t(p.cwnd))
    {
        const uint32_t i = p.sndNxt++ - p.sndUna;
        SendSeg(p, p.out[i]);
        // Small packets (pad inputs, one per frame): the last unacked ones go again with each new one, so a lost
        // packet costs one frame, not a resend timeout.
        if (p.out[i].data.size() <= kSmall)
            for (uint32_t k = i > 2 ? i - 2 : 0; k < i; ++k)
                if (!p.out[k].sacked && p.out[k].data.size() <= kSmall && p.out[k].sends < 3)
                    SendSeg(p, p.out[k]);
    }
}

// One frame {channel, length, bytes} into the stream. Channel 0: game bytes, 1: one of our text lines.
void PushLocked(Peer& p, uint8_t chan, const uint8_t* data, size_t n)
{
    std::vector<uint8_t> f(3 + n);
    f[0] = chan, f[1] = uint8_t(n), f[2] = uint8_t(n >> 8);
    if (n)
        std::memcpy(f.data() + 3, data, n);
    for (size_t at = 0; at < f.size(); at += kSeg)
    {
        Seg s;
        s.seq = p.sndEnd++;
        s.data.assign(f.begin() + at, f.begin() + (std::min)(f.size(), at + kSeg));
        p.out.push_back(std::move(s));
    }
    Flush(p);
}

void Say(Peer& p, const std::string& line) { PushLocked(p, 1, reinterpret_cast<const uint8_t*>(line.data()), line.size()); }

// A lost packet: send slower (at most once per round trip).
void Loss(Peer& p, uint64_t now)
{
    if (now - p.lossAt < uint64_t((std::max)(50.0, p.srtt)))
        return;
    p.lossAt = now;
    p.ssthresh = (std::max)(64.0, p.cwnd / 2);
    p.cwnd = p.ssthresh;
}

void OnAck(Peer& p, uint32_t ack, uint64_t sack)
{
    const uint64_t now = NowMs();
    if (ack > p.sndNxt)
        return; // not ours
    int acked = 0;
    while (p.sndUna < ack)
    {
        const Seg& s = p.out.front();
        if (s.sends == 1)
        {
            const double r = double(now - s.sentAt);
            p.srtt = p.srtt == 0 ? r : p.srtt * 0.875 + r * 0.125;
        }
        p.out.pop_front();
        p.sndUna++;
        acked++;
    }
    if (acked)
    {
        p.cwnd = (std::min)(2048.0, p.cwnd < p.ssthresh ? p.cwnd + acked : p.cwnd + double(acked) / p.cwnd);
        p.rto = std::clamp(int(p.srtt * 2) + 10, 30, 1000);
        g_cv.notify_all();
    }
    // Segments the other side holds after a gap: resend the ones missing before them.
    uint32_t top = 0;
    for (uint32_t i = 0; i < 64; ++i)
        if (sack >> i & 1)
        {
            const uint32_t seq = ack + 1 + i;
            if (seq >= p.sndUna && seq < p.sndNxt)
                p.out[seq - p.sndUna].sacked = true, top = seq;
        }
    if (top)
    {
        const uint64_t wait = uint64_t((std::max)(20.0, p.srtt * 1.25));
        for (uint32_t seq = p.sndUna; seq < top; ++seq)
        {
            Seg& s = p.out[seq - p.sndUna];
            // First resend as soon as three later segments arrived; again only after a round trip.
            if (!s.sacked && (s.sends == 1 ? top >= seq + 3 || now - s.sentAt >= wait : now - s.sentAt >= wait))
                SendSeg(p, s), Loss(p, now);
        }
    }
    Flush(p);
}

[[noreturn]] void Finish(const char* why);
void Drop(const PeerPtr& p, const char* why);
void Control(const PeerPtr& p, const std::string& line);
void OnData(const PeerPtr& pp, uint32_t seq, const uint8_t* data, size_t n)
{
    Peer& p = *pp;
    if (seq == p.rcvNxt)
    {
        p.rx.insert(p.rx.end(), data, data + n);
        p.rcvNxt++;
        for (auto it = p.ahead.begin(); it != p.ahead.end() && it->first == p.rcvNxt; it = p.ahead.erase(it))
            p.rx.insert(p.rx.end(), it->second.begin(), it->second.end()), p.rcvNxt++;
    }
    else if (seq > p.rcvNxt && seq - p.rcvNxt < 4096)
        p.ahead.emplace(seq, std::vector<uint8_t>(data, data + n));
    SendAck(p);
    size_t at = 0;
    while (p.rx.size() - at >= 3)
    {
        const size_t len = size_t(p.rx[at + 1]) | size_t(p.rx[at + 2]) << 8;
        if (p.rx.size() - at < 3 + len)
            break;
        const uint8_t chan = p.rx[at];
        const uint8_t* body = p.rx.data() + at + 3;
        at += 3 + len;
        if (chan == 0)
        {
            p.toGame.emplace_back(body, body + len);
            g_cv.notify_all();
        }
        else
        {
            const std::string line(reinterpret_cast<const char*>(body), len);
            p.rx.erase(p.rx.begin(), p.rx.begin() + at);
            at = 0;
            Control(pp, line); // may drop the peer or end the room
            if (p.dead || g_stop)
                return;
        }
    }
    p.rx.erase(p.rx.begin(), p.rx.begin() + at);
}

// ---- Codes, STUN, UPnP (as in Project Gauntlet's netplay) --------------------------------------------------------
std::string MakeCode(uint32_t ipBe, uint16_t port)
{
    uint64_t v = uint64_t(ntohl(ipBe)) << 16 | port;
    char t[11] = {};
    for (int i = 9; i >= 0; --i)
        t[i] = kB32[v & 31], v >>= 5;
    return std::string(t, 5) + "-" + std::string(t + 5, 5);
}

// A code (dashes and spaces ignored, O = 0, I and L = 1, any case) -> address.
bool ParseCode(const std::string& s, sockaddr_in& a)
{
    uint64_t v = 0;
    int n = 0;
    for (char c0 : s)
    {
        int ch = std::toupper(static_cast<unsigned char>(c0));
        if (ch == '-' || ch == ' ')
            continue;
        if (ch == 'O')
            ch = '0';
        if (ch == 'I' || ch == 'L')
            ch = '1';
        const char* p = ch ? std::strchr(kB32, ch) : nullptr;
        if (!p)
            return false;
        v = v << 5 | uint64_t(p - kB32);
        n++;
    }
    if (n != 10 || (v >> 48))
        return false;
    a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(uint32_t(v >> 16));
    a.sin_port = htons(uint16_t(v & 0xFFFF));
    return a.sin_addr.s_addr && a.sin_port;
}

bool Resolve4(const std::string& name, int port, sockaddr_in& out)
{
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(name.c_str(), std::to_string(port).c_str(), &hints, &res) || !res)
        return false;
    std::memcpy(&out, res->ai_addr, sizeof(out));
    freeaddrinfo(res);
    return true;
}

// A code, or address[:port].
bool ParseTarget(std::string t, sockaddr_in& a)
{
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back())))
        t.pop_back();
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front())))
        t.erase(0, 1);
    if (t.empty())
        return false;
    if (t.find('.') == std::string::npos && t.find(':') == std::string::npos)
        return ParseCode(t, a) || Resolve4(t, kDefaultPort, a);
    int port = kDefaultPort;
    const size_t c = t.rfind(':');
    if (c != std::string::npos)
        port = std::atoi(t.c_str() + c + 1), t.erase(c);
    return port > 0 && port < 65536 && Resolve4(t, port, a);
}

// This PC's address on the local network: the source address the system would use for the internet (no packet sent).
uint32_t LocalIp()
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(53), a.sin_addr.s_addr = htonl(0x08080808u);
    uint32_t ip = 0;
    if (!connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)))
    {
        sockaddr_in me{};
        socklen_t ml = sizeof(me);
        if (!getsockname(s, reinterpret_cast<sockaddr*>(&me), &ml))
            ip = me.sin_addr.s_addr;
    }
    closesocket(s);
    return ip;
}

bool IsPrivate(uint32_t ipBe)
{
    const uint32_t ip = ntohl(ipBe);
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == (100u << 2 | 1) /* 100.64/10 */ ||
           (ip >> 24) == 127 || (ip >> 16) == 0xA9FE || ip == 0;
}

std::string IpText(uint32_t ipBe)
{
    char t[32];
    const uint32_t ip = ntohl(ipBe);
    std::snprintf(t, sizeof(t), "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
    return t;
}

void SetNonBlocking(SOCKET s, bool on)
{
#ifdef _WIN32
    u_long nb = on ? 1 : 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    const int f = fcntl(s, F_GETFL);
    fcntl(s, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK);
#endif
}

// STUN Binding request from the play socket (so the answer is the mapping the other players will use).
void StunRequest(const sockaddr_in& to, uint8_t req[20])
{
    static std::mt19937 rng{ std::random_device{}() };
    req[0] = 0, req[1] = 1, req[2] = 0, req[3] = 0;
    req[4] = 0x21, req[5] = 0x12, req[6] = 0xA4, req[7] = 0x42;
    for (int i = 8; i < 20; ++i)
        req[i] = uint8_t(rng());
    sendto(g_udp, reinterpret_cast<const char*>(req), 20, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

bool StunOne(const std::string& server, sockaddr_in& pub)
{
    std::string name = server;
    int sport = 3478;
    const size_t c = name.rfind(':');
    if (c != std::string::npos)
        sport = std::atoi(name.c_str() + c + 1), name.erase(c);
    sockaddr_in to{};
    if (!Resolve4(name, sport, to))
    {
        Log("STUN server %s not found", name.c_str());
        return false;
    }
    uint8_t req[20], buf[600];
    const uint64_t t0 = NowMs();
    uint64_t last = t0;
    StunRequest(to, req);
    while (NowMs() - t0 < 2000)
    {
        if (NowMs() - last >= 500)
        {
            last = NowMs();
            sendto(g_udp, reinterpret_cast<const char*>(req), 20, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        }
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        const int n = int(recvfrom(g_udp, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl));
        if (n < 20 || buf[0] != 0x01 || buf[1] != 0x01 || std::memcmp(buf + 4, req + 4, 16))
        {
            SleepMs(5);
            continue;
        }
        int len = buf[2] << 8 | buf[3];
        len = (std::min)(len, n - 20);
        for (int at = 20; at + 4 <= 20 + len;)
        {
            const int type = buf[at] << 8 | buf[at + 1], al = buf[at + 2] << 8 | buf[at + 3];
            const uint8_t* v = buf + at + 4;
            if (at + 4 + al > 20 + len)
                break;
            if ((type == 0x0020 || type == 0x0001) && al >= 8 && v[1] == 0x01)
            {
                uint16_t p = uint16_t(v[2] << 8 | v[3]);
                uint32_t ip = uint32_t(v[4]) << 24 | uint32_t(v[5]) << 16 | uint32_t(v[6]) << 8 | v[7];
                if (type == 0x0020)
                    p ^= 0x2112, ip ^= 0x2112A442u;
                pub = {};
                pub.sin_family = AF_INET, pub.sin_port = htons(p), pub.sin_addr.s_addr = htonl(ip);
                g_stunSrv = to, g_stunOk = true;
                return true;
            }
            at += 4 + ((al + 3) & ~3);
        }
    }
    Log("no answer from the STUN server %s", name.c_str());
    return false;
}

// Public address and the router's kind of NAT, from two STUN servers on different networks. 0: no answer, 1: one
// public port for every destination (codes work), 2: a new port per destination ("symmetric": codes cannot work).
int StunQuery(sockaddr_in& pub)
{
    const char* srv = std::getenv("PM_DIRECT_STUN");
    if (srv && (!*srv || !std::strcmp(srv, "0")))
        return 0;
    if (srv)
        return StunOne(srv, pub) ? 1 : 0;
    if (!StunOne("stun.l.google.com:19302", pub))
        return StunOne("stun.cloudflare.com:3478", pub) ? 1 : 0;
    const sockaddr_in keep = g_stunSrv;
    sockaddr_in second{};
    const bool two = StunOne("stun.cloudflare.com:3478", second);
    g_stunSrv = keep;
    if (two && (second.sin_port != pub.sin_port || second.sin_addr.s_addr != pub.sin_addr.s_addr))
        return 2;
    return 1;
}

// TCP with time limits (the router's UPnP web server).
SOCKET TcpConnect(uint32_t ipBe, int port, int ms)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return s;
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(uint16_t(port)), a.sin_addr.s_addr = ipBe;
    SetNonBlocking(s, true);
    connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    timeval tv{ ms / 1000, (ms % 1000) * 1000 };
    int err = 1;
    socklen_t el = sizeof(err);
    if (select(int(s) + 1, nullptr, &w, nullptr, &tv) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &el) || err)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }
    SetNonBlocking(s, false);
#ifdef _WIN32
    DWORD to = DWORD(ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
#else
    tv = { ms / 1000, (ms % 1000) * 1000 }; // select changed it
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    return s;
}

// One HTTP request, the whole answer (headers too).
bool HttpDo(uint32_t ipBe, int port, const std::string& req, std::string& resp)
{
    resp.clear();
    SOCKET s = TcpConnect(ipBe, port, 2000);
    if (s == INVALID_SOCKET)
        return false;
    if (!SendAll(s, reinterpret_cast<const uint8_t*>(req.data()), req.size()))
    {
        closesocket(s);
        return false;
    }
    char buf[4096];
    while (resp.size() < 256 * 1024)
    {
        const int k = int(recv(s, buf, sizeof(buf), 0));
        if (k <= 0)
            break;
        resp.append(buf, size_t(k));
    }
    closesocket(s);
    return !resp.empty();
}

// "http://1.2.3.4:5000/path" -> address, port, path
bool ParseUrl(const std::string& url, uint32_t& ipBe, int& port, std::string& path)
{
    if (url.compare(0, 7, "http://") != 0)
        return false;
    const size_t slash = url.find('/', 7);
    std::string host = url.substr(7, slash == std::string::npos ? std::string::npos : slash - 7);
    port = 80;
    const size_t c = host.find(':');
    if (c != std::string::npos)
        port = std::atoi(host.c_str() + c + 1), host.erase(c);
    sockaddr_in a{};
    if (host.empty() || !Resolve4(host, port, a))
        return false;
    ipBe = a.sin_addr.s_addr;
    path = slash == std::string::npos ? "/" : url.substr(slash);
    return true;
}

size_t FindCi(const std::string& hay, const std::string& needle, size_t from = 0)
{
    const auto it = std::search(hay.begin() + (std::min)(from, hay.size()), hay.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it == hay.end() ? std::string::npos : size_t(it - hay.begin());
}

// Text between <tag> and </tag> at or after `from`.
bool XmlValue(const std::string& xml, size_t from, const std::string& tag, std::string& out)
{
    size_t a = FindCi(xml, "<" + tag + ">", from);
    if (a == std::string::npos)
        return false;
    a += tag.size() + 2;
    const size_t b = FindCi(xml, "</" + tag + ">", a);
    if (b == std::string::npos || b - a > 300)
        return false;
    out = xml.substr(a, b - a);
    return true;
}

struct
{
    uint32_t ip = 0;
    int port = 0, mappedPort = 0;
    std::string path, service;
} g_upnp;

bool UpnpSoap(const std::string& action, const std::string& args, std::string& resp)
{
    const std::string body = "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + " xmlns:u=\"" +
                             g_upnp.service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    const std::string req = "POST " + g_upnp.path + " HTTP/1.1\r\nHost: " + IpText(g_upnp.ip) + ":" + std::to_string(g_upnp.port) +
                            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + g_upnp.service + "#" + action +
                            "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    return HttpDo(g_upnp.ip, g_upnp.port, req, resp) && resp.find(" 200 ") != std::string::npos;
}

void UpnpUnmap()
{
    if (!g_upnp.mappedPort)
        return;
    std::string resp;
    const bool ok = UpnpSoap("DeletePortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(g_upnp.mappedPort) +
                                                      "</NewExternalPort><NewProtocol>UDP</NewProtocol>", resp);
    Log("UPnP: forwarding of the UDP port %s", ok ? "removed" : "not removed (it ends by itself)");
    g_upnp.mappedPort = 0;
}

// Forward UDP `port` on the router to this PC; the router's internet address into ext.
bool UpnpMap(int port, uint32_t& ext)
{
    if (const char* e = std::getenv("PM_DIRECT_UPNP"); e && *e == '0')
        return false;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return false;
    SetNonBlocking(s, true);
    const uint32_t me = LocalIp();
    {
        // Send on the network interface that reaches the internet (not a WSL / Hyper-V / VPN adapter).
        in_addr ifa{};
        ifa.s_addr = me;
        sockaddr_in b{};
        b.sin_family = AF_INET, b.sin_addr = ifa;
        bind(s, reinterpret_cast<sockaddr*>(&b), sizeof(b));
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&ifa), sizeof(ifa));
        int ttl = 2;
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
    }
    sockaddr_in mc{};
    mc.sin_family = AF_INET, mc.sin_port = htons(1900), mc.sin_addr.s_addr = htonl(0xEFFFFFFAu); // 239.255.255.250
    static const char* const kTargets[] = { "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                            "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
                                            "urn:schemas-upnp-org:service:WANIPConnection:1" };
    std::string loc;
    char buf[1500];
    const uint64_t t0 = NowMs();
    uint64_t last = 0;
    while (loc.empty() && NowMs() - t0 < 2500)
    {
        if (!last || NowMs() - last >= 700)
        {
            last = NowMs();
            for (const char* t : kTargets)
            {
                const std::string ms = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: ") + t + "\r\n\r\n";
                sendto(s, ms.data(), int(ms.size()), 0, reinterpret_cast<sockaddr*>(&mc), sizeof(mc));
            }
        }
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        const int n = int(recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl));
        if (n <= 0)
        {
            SleepMs(10);
            continue;
        }
        const std::string ans(buf, size_t(n));
        size_t l = FindCi(ans, "\nLOCATION:");
        if (l == std::string::npos)
            continue;
        l += 10;
        while (l < ans.size() && ans[l] == ' ')
            l++;
        loc = ans.substr(l, ans.find_first_of("\r\n", l) - l);
    }
    closesocket(s);
    if (loc.empty())
    {
        Log("UPnP: no router answered");
        return false;
    }
    uint32_t dip = 0;
    int dport = 0;
    std::string dpath, xml;
    if (!ParseUrl(loc, dip, dport, dpath))
        return false;
    if (!HttpDo(dip, dport, "GET " + dpath + " HTTP/1.1\r\nHost: " + IpText(dip) + ":" + std::to_string(dport) + "\r\nConnection: close\r\n\r\n", xml))
    {
        Log("UPnP: router description unreadable");
        return false;
    }
    size_t svc = std::string::npos;
    for (size_t p = 0; (p = FindCi(xml, "<serviceType>", p)) != std::string::npos; p++)
    {
        std::string st;
        if (!XmlValue(xml, p, "serviceType", st))
            break;
        if (st.find("WANIPConnection:") != std::string::npos || st.find("WANPPPConnection:") != std::string::npos)
        {
            svc = p, g_upnp.service = st;
            break;
        }
    }
    std::string ctrl;
    if (svc == std::string::npos || !XmlValue(xml, svc, "controlURL", ctrl))
    {
        Log("UPnP: the router has no port forwarding service");
        return false;
    }
    g_upnp.ip = dip, g_upnp.port = dport;
    if (ctrl.compare(0, 7, "http://") == 0)
    {
        if (!ParseUrl(ctrl, g_upnp.ip, g_upnp.port, g_upnp.path))
            return false;
    }
    else
        g_upnp.path = (ctrl[0] == '/' ? "" : "/") + ctrl;
    std::string resp;
    bool ok = false;
    for (int lease = 3600;; lease = 0) // some routers only take permanent mappings (error 725)
    {
        ok = UpnpSoap("AddPortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
                                            "</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>" + std::to_string(port) +
                                            "</NewInternalPort><NewInternalClient>" + IpText(me) +
                                            "</NewInternalClient><NewEnabled>1</NewEnabled><NewPortMappingDescription>Project Nexus"
                                            "</NewPortMappingDescription><NewLeaseDuration>" + std::to_string(lease) + "</NewLeaseDuration>", resp);
        if (ok || !lease)
            break;
    }
    if (!ok)
    {
        Log("UPnP: the router refused to forward the UDP port");
        return false;
    }
    g_upnp.mappedPort = port;
    Log("UPnP: the router forwards the UDP port to this PC");
    std::string ipt;
    in_addr x{};
    if (UpnpSoap("GetExternalIPAddress", "", resp) && XmlValue(resp, 0, "NewExternalIPAddress", ipt) && inet_pton(AF_INET, ipt.c_str(), &x) == 1)
        ext = x.s_addr;
    return true;
}

// ---- Meeting point (packets: tools/meet_server.py) ---------------------------------------------------------------
bool SameAddr(const sockaddr_in& a, const sockaddr_in& b) { return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port; }
void PutAddr(uint8_t* p, uint32_t ipBe, uint16_t portBe) { std::memcpy(p, &ipBe, 4), std::memcpy(p + 4, &portBe, 2); }
sockaddr_in GetAddr(const uint8_t* p)
{
    sockaddr_in a{};
    a.sin_family = AF_INET;
    std::memcpy(&a.sin_addr.s_addr, p, 4), std::memcpy(&a.sin_port, p + 4, 2);
    return a;
}

// Before the network thread starts (the name lookup may take a moment). code: the room's join code as an address.
void MeetStart(const sockaddr_in& code)
{
    g_meetSrv = {}, g_meetCode = code;
    std::memset(g_meetCookie, 0, sizeof(g_meetCookie));
    g_meetNext = 0, g_meetSeen = g_meetMet = g_meetNoRoom = false;
    const char* e = std::getenv("PM_DIRECT_MEET");
    std::string name = e ? e : kMeetServer;
    const size_t c = name.rfind(':');
    if (name == "0" || c == std::string::npos)
        return;
    const int port = std::atoi(name.c_str() + c + 1);
    if (!Resolve4(name.substr(0, c), port, g_meetSrv))
        g_meetSrv = {}, Log("meeting point not found (codes still work on routers that let the first packet in)");
}

void MeetSend()
{
    uint8_t b[kMeetSize] = { 'N', 'X', 'M', '1', uint8_t(g_host ? 'H' : 'J') };
    std::memcpy(b + 8, g_meetCookie, 8);
    PutAddr(b + 16, g_meetCode.sin_addr.s_addr, g_meetCode.sin_port);
    PutAddr(b + 22, LocalIp(), htons(g_port));
    RawSend(g_meetSrv, b, sizeof(b));
}

// The host sends to this address for a while, so our router lets its packets in.
void PunchTo(const sockaddr_in& a, uint64_t ms)
{
    if (!a.sin_addr.s_addr || !a.sin_port)
        return;
    const uint64_t until = NowMs() + ms;
    for (Punch& q : g_punch)
        if (SameAddr(q.a, a))
        {
            q.until = (std::max)(q.until, until);
            return;
        }
    if (g_punch.size() < 16)
        g_punch.push_back({ a, until });
}

void MeetHandle(const uint8_t* b, int n)
{
    if (n != kMeetSize)
        return;
    if (!g_meetSeen)
        g_meetSeen = true, Log("meeting point answers");
    const sockaddr_in pub = GetAddr(b + 8), lan = GetAddr(b + 14);
    if (b[4] == 'C')
        std::memcpy(g_meetCookie, b + 8, 8), g_meetNext = 0;
    else if (b[4] == 'P' && g_host && !g_started)
    {
        if (!g_meetMet)
            g_meetMet = true, Log("meeting point: a player is on the way");
        PunchTo(pub, 20000), PunchTo(lan, 20000);
    }
    else if (b[4] == 'R' && !g_host)
    {
        if (!g_meetMet)
            g_meetMet = true, Log("meeting point: the host is there%s", lan.sin_port ? " (same network)" : "");
        for (const sockaddr_in& a : { pub, lan })
            if (a.sin_port && g_paths.size() < 4 && std::none_of(g_paths.begin(), g_paths.end(), [&](const sockaddr_in& q) { return SameAddr(q, a); }))
                g_paths.push_back(a);
    }
    else if (b[4] == 'N' && !g_host && !g_meetNoRoom)
        g_meetNoRoom = true, Log("meeting point: no open room with that code");
}

// ---- Room ------------------------------------------------------------------------------------------------------
bool OpenSocket(int port)
{
    g_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_udp == INVALID_SOCKET)
        return false;
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(uint16_t(port)), a.sin_addr.s_addr = htonl(INADDR_ANY);
    socklen_t al = sizeof(a);
    if (bind(g_udp, reinterpret_cast<sockaddr*>(&a), sizeof(a)) || getsockname(g_udp, reinterpret_cast<sockaddr*>(&a), &al))
    {
        closesocket(g_udp);
        g_udp = INVALID_SOCKET;
        return false;
    }
    g_port = ntohs(a.sin_port);
    int big = 1 << 20;
    setsockopt(g_udp, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&big), sizeof(big));
    setsockopt(g_udp, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&big), sizeof(big));
    SetNonBlocking(g_udp, true);
    return true;
}

// Host: the room as the launcher shows it, and to every joiner.
void RoomChanged()
{
    int slot = 2;
    for (const PeerPtr& p : g_peers)
        if (p->hello)
            p->slot = slot++;
    const int count = slot - 1;
    Emit("ROOM priv " + (g_code.empty() ? std::string("-") : g_code));
    Emit("MEMBER 1 1 You");
    for (const PeerPtr& p : g_peers)
        if (p->hello)
        {
            Emit("MEMBER " + std::to_string(p->slot) + " " + std::to_string(p->slot) + " Player " + std::to_string(p->slot));
            Say(*p, "ROOM " + std::to_string(count) + " " + std::to_string(p->slot));
        }
    Emit("ROOM_END");
}

void JoinerRoom(int count, int mine)
{
    Emit("ROOM priv -");
    for (int s = 1; s <= count; ++s)
        Emit("MEMBER " + std::to_string(s) + " " + std::to_string(s) + (s == 1 ? " Host" : s == mine ? " You" : " Player " + std::to_string(s)));
    Emit("ROOM_END");
}

void GameReader(PeerPtr p);
void GameWriter(PeerPtr p);
void StartMatch()
{
    if (g_started)
        return;
    std::vector<PeerPtr> in;
    for (const PeerPtr& p : g_peers)
        if (p->hello && !p->dead)
            in.push_back(p);
    if (in.empty())
        return;
    for (const PeerPtr& p : std::vector<PeerPtr>(g_peers))
        if (!p->hello)
            Drop(p, "not in the room at the start");
    g_started = true;
    const int players = 1 + int(in.size());
    for (const PeerPtr& p : in)
        Say(*p, "START " + std::to_string(players));
    Log("starting with %d players", players);
    Emit("GO host 0 " + std::to_string(players));
    // One connection to the game's port per joiner, in player order (the game opens its port when its session starts).
    std::thread([in] {
        for (const PeerPtr& p : in)
        {
            const SOCKET s = ConnectRetry(uint16_t(g_gamePort));
            std::lock_guard l(g_lock);
            p->game = s;
            std::thread(GameReader, p).detach();
            std::thread(GameWriter, p).detach();
        }
        Log("game connected");
    }).detach();
}

// A text line from the other side.
void Control(const PeerPtr& p, const std::string& line)
{
    const size_t sp = line.find(' ');
    const std::string cmd = line.substr(0, sp), arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    if (g_host)
    {
        if (cmd == "HELLO" && !p->hello && !g_started)
        {
            if (arg != g_tag)
            {
                Log("refused a player: other build (%s)", arg.c_str());
                Say(*p, "REFUSE The host runs another game or Project Nexus version (host: " + g_tag + ", you: " + arg + ").");
                p->dropAt = NowMs() + 1500;
                return;
            }
            p->hello = true;
            Say(*p, "WELCOME");
            RoomChanged();
            Log("player %d joined", p->slot);
            if (g_autoStart && p->slot == g_autoStart)
                StartMatch();
        }
        return;
    }
    if (cmd == "WELCOME")
        Emit("JOINED 0 0");
    else if (cmd == "ROOM")
        JoinerRoom(std::atoi(arg.c_str()), std::atoi(arg.c_str() + (std::min)(arg.size(), arg.find(' '))));
    else if (cmd == "REFUSE")
        Emit("ERROR " + arg), Drop(p, "refused");
    else if (cmd == "KICK")
        Emit("KICKED"), Drop(p, "kicked");
    else if (cmd == "START" && !g_started)
    {
        g_started = true;
        const SOCKET l = ListenSocket(uint16_t(g_gamePort), 1); // open before the game starts
        if (l == INVALID_SOCKET)
        {
            Emit("ERROR Port " + std::to_string(g_gamePort) + " on this PC is in use (is another Project Nexus online game open?).");
            return Finish("no game port");
        }
        Emit("GO join 0");
        std::thread([p, l] {
            const SOCKET s = accept(l, nullptr, nullptr);
            closesocket(l);
            if (s == INVALID_SOCKET)
                return;
            NoDelay(s);
            std::lock_guard k(g_lock);
            p->game = s;
            Log("game connected");
            std::thread(GameReader, p).detach();
            std::thread(GameWriter, p).detach();
        }).detach();
    }
}

void Bye(const Peer& p)
{
    uint8_t b[8];
    const int n = Head(b, D_BYE, p.conn);
    for (int i = 0; i < 3; ++i)
        RawSend(p.addr, b, n);
}

// Ends the process (a started session is over). g_lock held.
[[noreturn]] void Finish(const char* why)
{
    Log("session over: %s", why);
    for (const PeerPtr& p : g_peers)
        Bye(*p);
    g_lagMs = 0;
    while (!g_lagq.empty())
        g_lagq.front().due = 0, LagPump();
    UpnpUnmap();
    std::_Exit(0);
}

// This link is gone. g_lock held.
void Drop(const PeerPtr& p, const char* why)
{
    if (p->dead)
        return;
    p->dead = true;
    Bye(*p);
    g_peers.erase(std::remove(g_peers.begin(), g_peers.end(), p), g_peers.end());
    g_cv.notify_all();
    Log("player link closed: %s", why);
    if (g_started)
    {
        if (p->game != INVALID_SOCKET)
            shutdown(p->game, SD_BOTH); // its reader ends, and the process with the last link
        else if (g_peers.empty())
            Finish("the other player left before the game connected");
        return;
    }
    if (g_host)
    {
        if (p->hello)
            RoomChanged();
    }
    else
    {
        if (!std::strcmp(why, "closed by the other side") || !std::strcmp(why, "no packets"))
            Emit("ERROR The host closed the room, or the connection was lost.");
        g_stop = true; // back to "not in a room"
    }
}

// Game -> stream.
void GameReader(PeerPtr p)
{
    std::vector<uint8_t> buf(32 * 1024);
    for (;;)
    {
        const int k = int(recv(p->game, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0));
        std::unique_lock l(g_lock);
        if (k <= 0)
        {
            if (p->dead && !g_peers.empty())
                return; // this player left; the others play on
            Finish(p->dead ? "the last player left" : "game closed");
        }
        g_cv.wait(l, [&] { return p->out.size() < 4096 || p->dead; });
        if (!p->dead)
            PushLocked(*p, 0, buf.data(), size_t(k));
    }
}

// Stream -> game.
void GameWriter(PeerPtr p)
{
    std::unique_lock l(g_lock);
    for (;;)
    {
        g_cv.wait(l, [&] { return !p->toGame.empty() || p->dead; });
        if (p->toGame.empty())
            return;
        const std::vector<uint8_t> b = std::move(p->toGame.front());
        p->toGame.pop_front();
        l.unlock();
        const bool ok = SendAll(p->game, b.data(), b.size());
        l.lock();
        if (!ok)
            return;
    }
}

void Handle(const uint8_t* b, int n, const sockaddr_in& from)
{
    if (g_meetSrv.sin_port && SameAddr(from, g_meetSrv) && n >= 5 && !std::memcmp(b, "NXM1", 4))
        return MeetHandle(b, n);
    if (n < 7 || b[0] != 'N' || b[1] != 'X')
        return;
    const uint8_t type = b[2];
    const uint32_t conn = Get32(b + 3);
    const uint64_t now = NowMs();
    PeerPtr p;
    for (const PeerPtr& q : g_peers)
        if (q->conn == conn)
            p = q;
    if (type == D_SYN)
    {
        if (!g_host || n < 8)
            return;
        if (!p)
        {
            if (b[7] != kProto || g_started || g_peers.size() >= kMaxPeers)
            {
                uint8_t r[8];
                RawSend(from, r, Head(r, D_BYE, conn)); // full, started, or another protocol
                return;
            }
            p = std::make_shared<Peer>();
            p->conn = conn;
            p->up = true;
            g_peers.push_back(p);
            Log("a player is connecting");
        }
        p->addr = from, p->lastSeen = now;
        SendSmall(from, D_SYNACK, conn);
        return;
    }
    if (!p || type == D_PUNCH)
        return;
    if (g_host)
        p->addr = from; // a router may move the joiner to another port
    else if (type == D_SYNACK && !p->up)
    {
        // The first address that answers is the one we use.
        if (std::none_of(g_paths.begin(), g_paths.end(), [&](const sockaddr_in& q) { return q.sin_addr.s_addr == from.sin_addr.s_addr; }))
            return;
        p->addr = from;
    }
    else if (from.sin_addr.s_addr != p->addr.sin_addr.s_addr)
        return;
    p->lastSeen = now;
    if (type == D_SYNACK)
    {
        if (!g_host && !p->up)
        {
            p->up = true;
            Log("the host answered");
            Say(*p, "HELLO " + g_tag);
        }
    }
    else if (type == D_BYE)
        Drop(p, "closed by the other side");
    else if (type == D_ACK && n >= 19)
        OnAck(*p, Get32(b + 7), uint64_t(Get32(b + 11)) | uint64_t(Get32(b + 15)) << 32);
    else if (type == D_DATA && n > 11 && p->up)
        OnData(p, Get32(b + 7), b + 11, size_t(n - 11));
}

void Timers()
{
    static uint64_t lastSyn = 0, lastPunch = 0, lastKeep = 0;
    const uint64_t now = NowMs();
    for (const PeerPtr& pp : std::vector<PeerPtr>(g_peers))
    {
        Peer& p = *pp;
        if (!g_host && !p.up)
        {
            if (now - g_joinSince > (g_joinHasCode ? 180000u : 45000u))
            {
                Emit(g_meetNoRoom && !g_meetMet ? "ERROR No open room has that code. Check the code, and that the host's room is still open."
                                                : "ERROR No answer from the host. Check the code or address, and that the host's room is open.");
                Drop(pp, "no answer");
                continue;
            }
            if (now - lastSyn >= 250)
            {
                lastSyn = now;
                for (const sockaddr_in& a : g_paths)
                    SendSmall(a, D_SYN, p.conn);
            }
            continue;
        }
        if (now - p.lastSeen > kDeadMs)
        {
            Drop(pp, "no packets");
            continue;
        }
        if (p.dropAt && now >= p.dropAt)
        {
            Drop(pp, "removed");
            continue;
        }
        if (p.sndNxt > p.sndUna && now - p.out.front().sentAt >= uint64_t(p.rto))
        {
            int resent = 0;
            for (uint32_t seq = p.sndUna; seq < p.sndNxt && resent < 16; ++seq)
            {
                Seg& s = p.out[seq - p.sndUna];
                if (!s.sacked && now - s.sentAt >= uint64_t(p.rto))
                    SendSeg(p, s), resent++;
            }
            p.rto = (std::min)(1000, p.rto * 3 / 2);
            Loss(p, now);
        }
        Flush(p);
        static const bool stats = std::getenv("PM_DIRECT_STATS") != nullptr;
        static uint64_t lastStats = 0;
        if (stats && now - lastStats >= 2000)
            lastStats = now, Log("stats: una %u nxt %u end %u cwnd %.0f rto %d srtt %.0f | rcv %u ahead %zu togame %zu", p.sndUna, p.sndNxt,
                                 p.sndEnd, p.cwnd, p.rto, p.srtt, p.rcvNxt, p.ahead.size(), p.toGame.size());
        if (now - p.lastSent >= 1000)
            SendAck(p); // keeps the link (and the routers' mappings) alive
    }
    // The host reports every 10 s, a joiner asks every second until the host answers it.
    if (g_meetSrv.sin_port && !g_started && now >= g_meetNext && (g_host || (!g_peers.empty() && !g_peers[0]->up)))
        g_meetNext = now + (g_host && g_meetSeen ? 10000 : 1000), MeetSend();
    if (g_host && !g_started)
    {
        g_punch.erase(std::remove_if(g_punch.begin(), g_punch.end(), [&](const Punch& q) { return now >= q.until; }), g_punch.end());
        if (!g_punch.empty() && now - lastPunch >= 200)
        {
            lastPunch = now;
            for (const Punch& q : g_punch)
            {
                uint8_t b[8];
                RawSend(q.a, b, Head(b, D_PUNCH, 0));
            }
        }
        if (g_stunOk && now - lastKeep >= 15000) // keeps the router's mapping of our port alive while we wait
        {
            lastKeep = now;
            uint8_t req[20];
            StunRequest(g_stunSrv, req);
        }
    }
    LagPump();
}

void NetLoop()
{
    uint8_t buf[1600];
    for (;;)
    {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(g_udp, &r);
        timeval tv{ 0, 2000 };
        select(int(g_udp) + 1, &r, nullptr, nullptr, &tv);
        std::lock_guard l(g_lock);
        for (int i = 0; i < 512 && !g_stop; ++i)
        {
            sockaddr_in from{};
            socklen_t fl = sizeof(from);
            const int n = int(recvfrom(g_udp, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl));
            if (n < 0)
            {
#ifdef _WIN32
                if (WSAGetLastError() == WSAECONNRESET)
                    continue; // an ICMP "port unreachable" from an earlier send
#endif
                break;
            }
            Handle(buf, n, from);
        }
        if (!g_stop)
            Timers();
        if (g_stop)
        {
            for (const PeerPtr& p : g_peers)
                Bye(*p), p->dead = true;
            g_peers.clear();
            g_cv.notify_all();
            closesocket(g_udp);
            g_udp = INVALID_SOCKET;
            UpnpUnmap();
            g_punch.clear();
            g_paths.clear();
            g_meetSrv = {};
            g_stunOk = false;
            g_code.clear();
            return;
        }
    }
}

// Out of the room (nothing happens once the match started: that ends with the game).
void Leave()
{
    {
        std::lock_guard l(g_lock);
        if (g_started)
            return;
        g_stop = true;
    }
    if (g_thread.joinable())
        g_thread.join();
    g_stop = false;
}

void Host(int port)
{
    Leave();
    if (g_thread.joinable())
        return; // a match runs
    g_host = true;
    if (port <= 0 || port > 65535)
        port = kDefaultPort;
    if (!OpenSocket(port) && !OpenSocket(0))
        return Emit("ERROR Could not open a UDP port on this PC.");
    Emit("NOTE Opening the room: asking the router and finding your internet address...");
    // The public address: the router's (UPnP) or what STUN servers see of our socket.
    uint32_t ext = 0;
    sockaddr_in pub{};
    const bool mapped = UpnpMap(g_port, ext);
    const int stun = StunQuery(pub);
    const std::string lan = IpText(LocalIp()) + ":" + std::to_string(g_port);
    std::string note;
    if (mapped && ext && !IsPrivate(ext))
        g_code = MakeCode(ext, g_port), note = "Room open. Your router forwards the port (UPnP): give your friends the code.";
    else if (stun && !IsPrivate(pub.sin_addr.s_addr))
    {
        g_code = MakeCode(pub.sin_addr.s_addr, ntohs(pub.sin_port));
        note = "Room open: give your friends the code. If a friend cannot get in, ask for their code and use Let in.";
    }
    else
        note = "Room open, but no internet address was found: players on your network can join with the address below.";
    if (mapped && ext && IsPrivate(ext))
        note = "Your internet provider shares one address between customers (CGNAT): the code may fail. A VPN such as Tailscale, ZeroTier or Radmin VPN works.";
    if (stun == 2 && !mapped)
        note = "Your router gives a new port for every destination (symmetric NAT): codes cannot work here. Forward UDP port " +
               std::to_string(g_port) + " to this PC in the router, or play over Tailscale, ZeroTier or Radmin VPN.";
    Log("room open (UPnP %d, STUN %d, code %s)", int(mapped), stun, g_code.empty() ? "no" : "yes");
    Emit("DHOSTED " + (g_code.empty() ? std::string("-") : g_code) + " " + lan + " " + (mapped ? "1 " : "0 ") +
         (stun == 2 ? "symmetric" : stun ? "open" : "unknown"));
    Emit("NOTE " + note);
    {
        std::lock_guard l(g_lock);
        RoomChanged();
    }
    if (sockaddr_in code{}; !g_code.empty() && ParseCode(g_code, code))
        MeetStart(code);
    g_thread = std::thread(NetLoop);
}

void Join(const std::string& target)
{
    Leave();
    if (g_thread.joinable())
        return; // a match runs
    g_host = false;
    sockaddr_in to{};
    if (!ParseTarget(target, to))
        return Emit("ERROR That is not a join code or an address. A code looks like ABCDE-12345.");
    if (!OpenSocket(0))
        return Emit("ERROR Could not open a UDP port on this PC.");
    g_joinHasCode = false;
    if (!IsPrivate(to.sin_addr.s_addr)) // over the internet: our own code, for the host's "Let in"
    {
        Emit("NOTE Connecting...");
        sockaddr_in me{};
        const int nat = StunQuery(me);
        if (nat == 1 && !IsPrivate(me.sin_addr.s_addr))
            Emit("MYCODE " + MakeCode(me.sin_addr.s_addr, ntohs(me.sin_port))), g_joinHasCode = true;
        MeetStart(to);
    }
    g_paths.assign(1, to);
    Emit("NOTE Connecting to the host...");
    {
        std::lock_guard l(g_lock);
        auto p = std::make_shared<Peer>();
        p->addr = to;
        std::random_device rd;
        p->conn = rd() | 1;
        p->lastSeen = g_joinSince = NowMs();
        g_peers.push_back(p);
    }
    g_thread = std::thread(NetLoop);
}

// The host lets a joiner's code (or address:port) in: packets to it open our router for its packets.
void LetIn(const std::string& code)
{
    sockaddr_in a{};
    if (!ParseTarget(code, a))
        return Emit("ERROR That is not a player's code.");
    std::lock_guard l(g_lock);
    if (!g_host || g_udp == INVALID_SOCKET)
        return;
    PunchTo(a, 120000);
    Log("letting a player in");
    Emit("NOTE Letting that player in: they should connect within a few seconds.");
}

void Command(const std::string& line)
{
    std::vector<std::string> w;
    for (size_t p = 0; p < line.size();)
    {
        const size_t e = (std::min)(line.find(' ', p), line.size());
        if (e > p)
            w.push_back(line.substr(p, e - p));
        p = e + 1;
    }
    if (w.empty())
        return;
    auto word = [&](size_t n) { return n < w.size() ? w[n] : std::string(); };
    if (w[0] == "TAG")
        g_tag = word(1);
    else if (w[0] == "LIST")
        Emit("LIST_END");
    else if (w[0] == "DHOST")
        g_tag = word(1), Host(std::atoi(word(2).c_str()));
    else if (w[0] == "DJOIN")
        g_tag = word(1), Join(line.substr((std::min)(line.size(), line.find(word(2), 6 + word(1).size()))));
    else if (w[0] == "LETIN" && w.size() > 1)
        LetIn(line.substr(6));
    else if (w[0] == "LEAVE")
        Leave();
    else if (w[0] == "START")
    {
        std::lock_guard l(g_lock);
        if (g_host && g_udp != INVALID_SOCKET)
            StartMatch();
    }
    else if (w[0] == "KICK")
    {
        std::lock_guard l(g_lock);
        for (const PeerPtr& p : g_peers)
            if (g_host && !g_started && p->slot == std::atoi(word(1).c_str()) && !p->dropAt)
                Say(*p, "KICK"), p->dropAt = NowMs() + 1000;
    }
}

[[noreturn]] void Forever()
{
    for (;;)
        std::this_thread::sleep_for(std::chrono::seconds(1));
}

int ControlMain(uint16_t port)
{
    g_ctl = ConnectRetry(port);
    Emit("ME 0 Direct");
    std::string line;
    char c;
    while (recv(g_ctl, &c, 1, 0) == 1)
    {
        if (c == '\r')
            continue;
        if (c != '\n')
        {
            line += c;
            continue;
        }
        const std::string first = line.substr(0, line.find(' '));
        Log("<- %s", first.c_str()); // the rest may hold a code or an address
        Command(line);
        line.clear();
    }
    Log("launcher closed");
    {
        std::lock_guard l(g_ctlLock);
        g_ctl = INVALID_SOCKET;
    }
    bool started = false;
    {
        // Started and a game is connected. Started with no game yet (it closed before it connected): nothing
        // would ever end this process, so it leaves like an unstarted one.
        std::lock_guard l(g_lock);
        if (g_started)
            for (const PeerPtr& p : g_peers)
                started = started || p->game != INVALID_SOCKET;
    }
    if (started)
        Forever(); // a session runs: it ends the process when the game closes
    Leave();
    return 0;
}

// Tests: no launcher.
int CliMain(int hostPlayers, int port, const std::string& join, const std::string& tag, int gamePort)
{
    g_tag = tag;
    if (gamePort)
        g_gamePort = gamePort;
    if (hostPlayers)
        g_autoStart = std::clamp(hostPlayers, 2, 4), Host(port);
    else
        Join(join);
    if (!g_thread.joinable())
        return 3;
    g_thread.join(); // returns only if the room ended before a match
    return 3;
}
} // namespace direct
