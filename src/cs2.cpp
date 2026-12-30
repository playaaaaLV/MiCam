#include "cs2.h"

#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>

namespace {
constexpr uint8_t kMagic = 0xF1, kDataMagic = 0xD1, kTcpMagic = 0x68;
constexpr uint8_t kLanSearch = 0x30, kPunch = 0x41, kReadyUdp = 0x42, kReadyTcp = 0x43, kData = 0xD0, kDataAck = 0xD1,
                  kPing = 0xE0, kPong = 0xE1, kClose = 0xF0;
constexpr size_t kMaxMessage = 8 << 20;
constexpr size_t kMaxEarly = 250;

uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

bool WaitReadable(SOCKET s, int ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{ms / 1000, ms % 1000 * 1000};
    return select(0, &set, nullptr, nullptr, &tv) > 0;
}

// The broadcast address of the local network that `ip` belongs to, or 0.
uint32_t BroadcastFor(uint32_t ip) {
    ULONG size = 0;
    GetIpAddrTable(nullptr, &size, FALSE);
    Bytes buf(size);
    auto table = (MIB_IPADDRTABLE*)buf.data();
    if (!size || GetIpAddrTable(table, &size, FALSE) != NO_ERROR) return 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& a = table->table[i];
        if (a.dwAddr && a.dwMask && (a.dwAddr & a.dwMask) == (ip & a.dwMask)) return a.dwAddr | ~a.dwMask;
    }
    return 0;
}
}  // namespace

Cs2::~Cs2() {
    if (sock_ == INVALID_SOCKET) return;
    // Without this the camera keeps the session, one of its few, until its own timeout.
    const uint8_t bye[] = {kMagic, kClose, 0, 0};
    try { Write(bye, sizeof bye); } catch (const Error&) {}
    closesocket(sock_);
}

void Cs2::Connect(const std::string& ip, const std::atomic<bool>& stop, uint16_t port) {
    peer_.sin_family = AF_INET;
    peer_.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &peer_.sin_addr) != 1) throw Error("The camera has no local address");
    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == INVALID_SOCKET) throw Error("No network socket");
    int size = 1 << 20;
    setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, (char*)&size, sizeof size);

    // The camera answers from another port than it is asked on, which the Windows firewall drops, unless the question
    // was a broadcast: so it is asked both ways.
    BOOL allow = TRUE;
    setsockopt(sock_, SOL_SOCKET, SO_BROADCAST, (char*)&allow, sizeof allow);
    sockaddr_in everyone = peer_;
    everyone.sin_addr.s_addr = BroadcastFor(peer_.sin_addr.s_addr);

    // Search, then echo the camera's punch packet until it says it is ready.
    Bytes request = {kMagic, kLanSearch, 0, 0};
    bool punched = false;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    Clock::time_point nextSend{};
    while (Clock::now() < deadline) {
        if (stop) throw Error("Stopped");
        if (Clock::now() >= nextSend) {
            Write(request.data(), request.size());
            if (!punched && everyone.sin_addr.s_addr)
                sendto(sock_, (char*)request.data(), (int)request.size(), 0, (sockaddr*)&everyone, sizeof everyone);
            nextSend = Clock::now() + std::chrono::milliseconds(500);
        }
        if (!WaitReadable(sock_, 100)) continue;
        uint8_t buf[2048];
        sockaddr_in from{};
        int len = sizeof from;
        int n = recvfrom(sock_, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &len);
        if (n < 4 || from.sin_addr.s_addr != peer_.sin_addr.s_addr || buf[0] != kMagic) continue;
        if (!punched && buf[1] == kPunch) {
            punched = true;
            peer_.sin_port = from.sin_port;
            request.assign(buf, buf + n);
            nextSend = {};
        } else if (punched && (buf[1] == kReadyUdp || buf[1] == kReadyTcp)) {
            peer_.sin_port = from.sin_port;
            if (buf[1] == kReadyTcp) OpenTcp(peer_);
            Log("cs2: connected over %s", tcp_ ? "TCP" : "UDP");
            return;
        }
    }
    throw Error(punched ? "The camera did not open a connection" : "The camera does not answer on the local network");
}

void Cs2::OpenTcp(const sockaddr_in& to) {
    closesocket(sock_);
    sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock_ == INVALID_SOCKET) throw Error("No network socket");
    tcp_ = true;
    u_long on = 1;
    ioctlsocket(sock_, FIONBIO, &on);
    connect(sock_, (const sockaddr*)&to, sizeof to);
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(sock_, &writable);
    FD_SET(sock_, &failed);
    timeval tv{3, 0};
    if (select(0, nullptr, &writable, &failed, &tv) <= 0 || !FD_ISSET(sock_, &writable))
        throw Error("The camera refused the connection");
    on = 0;
    ioctlsocket(sock_, FIONBIO, &on);
    DWORD timeout = 2000;
    setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof timeout);
    BOOL noDelay = TRUE;
    setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, (char*)&noDelay, sizeof noDelay);
}

void Cs2::Write(const uint8_t* p, size_t n) {
    if (!tcp_) {
        // A lost datagram is repeated by the protocol, so a send error needs no reaction here.
        sendto(sock_, (const char*)p, (int)n, 0, (sockaddr*)&peer_, sizeof peer_);
        return;
    }
    Bytes framed(8);
    framed[0] = (uint8_t)(n >> 8);
    framed[1] = (uint8_t)n;
    framed[2] = kTcpMagic;
    framed.insert(framed.end(), p, p + n);
    for (size_t at = 0; at < framed.size();) {
        int sent = send(sock_, (char*)framed.data() + at, (int)(framed.size() - at), 0);
        if (sent <= 0) throw Error("The camera closed the connection");
        at += sent;
    }
}

bool Cs2::Read(Bytes& packet, int timeoutMs) {
    if (!tcp_) {
        if (!WaitReadable(sock_, timeoutMs)) return false;
        packet.resize(2048);
        sockaddr_in from{};
        int len = sizeof from;
        int n = recvfrom(sock_, (char*)packet.data(), (int)packet.size(), 0, (sockaddr*)&from, &len);
        if (n < 4 || from.sin_addr.s_addr != peer_.sin_addr.s_addr) return false;
        packet.resize(n);
        return true;
    }
    auto take = [&] {
        if (tcpIn_.size() < 8) return false;
        size_t n = tcpIn_[0] << 8 | tcpIn_[1];
        if (tcpIn_.size() < 8 + n) return false;
        packet.assign(tcpIn_.begin() + 8, tcpIn_.begin() + 8 + n);
        tcpIn_.erase(tcpIn_.begin(), tcpIn_.begin() + 8 + n);
        return true;
    };
    if (take()) return true;
    if (!WaitReadable(sock_, timeoutMs)) return false;
    uint8_t buf[16384];
    int n = recv(sock_, (char*)buf, sizeof buf, 0);
    if (n <= 0) throw Error("The camera closed the connection");
    tcpIn_.insert(tcpIn_.end(), buf, buf + n);
    return take();
}

void Cs2::Send(uint32_t command, const Bytes& payload) {
    const size_t body = payload.size() + 4;
    if (body > 1000) throw Error("Command too long");
    Bytes p = {kMagic, kData, (uint8_t)((body + 8) >> 8), (uint8_t)(body + 8), kDataMagic, kCommands,
               (uint8_t)(commandSeq_ >> 8), (uint8_t)commandSeq_, 0, 0, (uint8_t)(body >> 8), (uint8_t)body};
    for (int i = 0; i < 4; ++i) p.push_back((uint8_t)(command >> (24 - 8 * i)));
    p.insert(p.end(), payload.begin(), payload.end());
    Write(p.data(), p.size());
    if (!tcp_) unacked_.push_back({commandSeq_, std::move(p), Clock::now(), 1});
    ++commandSeq_;
}

void Cs2::Poll(int timeoutMs) {
    const auto now = Clock::now();
    if (now - lastPing_ >= std::chrono::seconds(1)) {
        const uint8_t ping[] = {kMagic, kPing, 0, 0};
        Write(ping, sizeof ping);
        lastPing_ = now;
    }
    for (auto& u : unacked_) {
        if (now - u.sent < std::chrono::milliseconds(500)) continue;
        if (++u.tries > 10) throw Error("The camera stopped answering");
        Write(u.packet.data(), u.packet.size());
        u.sent = now;
    }
    Bytes packet;
    if (!Read(packet, timeoutMs)) return;
    do Handle(packet); while (Read(packet, 0));
}

void Cs2::Handle(const Bytes& p) {
    if (p.size() < 4 || p[0] != kMagic) return;
    switch (p[1]) {
    case kData:
        HandleData(p);
        break;
    case kDataAck:  // f1 d1 size(2) d1 channel count(2) seq(2)...
        if (p.size() < 8 || p[5] != kCommands) break;
        for (size_t i = 8; i + 1 < p.size(); i += 2) {
            uint16_t seq = (uint16_t)(p[i] << 8 | p[i + 1]);
            std::erase_if(unacked_, [&](const Unacked& u) { return u.seq == seq; });
        }
        break;
    case kPing: {
        const uint8_t pong[] = {kMagic, kPong, 0, 0};
        Write(pong, sizeof pong);
        break;
    }
    case kClose:
        throw Error("The camera ended the session");
    }
}

void Cs2::HandleData(const Bytes& p) {
    if (p.size() < 8) return;
    const uint8_t ch = p[5];
    const uint16_t seq = (uint16_t)(p[6] << 8 | p[7]);
    const bool known = ch < std::size(channels_);
    if (tcp_) {
        if (known) Append(ch, p.data() + 8, p.size() - 8);
        return;
    }
    if (known) {
        Channel& c = channels_[ch];
        const int16_t ahead = (int16_t)(seq - c.next);
        if (ahead > 0) {
            if (c.early.size() >= kMaxEarly) return;  // not acknowledged: the camera repeats it
            c.early.try_emplace(seq, p.begin() + 8, p.end());
        } else if (ahead == 0) {
            Append(ch, p.data() + 8, p.size() - 8);
            for (++c.next;; ++c.next) {
                auto it = c.early.find(c.next);
                if (it == c.early.end()) break;
                Append(ch, it->second.data(), it->second.size());
                c.early.erase(it);
            }
        }
    }
    const uint8_t ack[] = {kMagic, kDataAck, 0, 6, kDataMagic, ch, 0, 1, p[6], p[7]};
    Write(ack, sizeof ack);
}

// The channel is a byte stream of messages, each behind its size.
void Cs2::Append(uint8_t channel, const uint8_t* p, size_t n) {
    Bytes& b = channels_[channel].partial;
    b.insert(b.end(), p, p + n);
    size_t at = 0;
    while (b.size() - at >= 4) {
        const size_t size = Be32(&b[at]);
        if (size > kMaxMessage) throw Error("Broken data from the camera");
        if (b.size() - at - 4 < size) break;
        inbox.push_back({channel, Bytes(b.begin() + at + 4, b.begin() + at + 4 + size)});
        at += 4 + size;
    }
    b.erase(b.begin(), b.begin() + at);
}
