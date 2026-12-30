// CS2 P2P transport of Xiaomi cameras, local network only, over UDP or TCP as the camera chooses.
// Used from one thread: everything happens inside Poll.
#pragma once
#include <atomic>
#include <chrono>
#include <deque>
#include <map>

#include "util.h"

class Cs2 {
public:
    using Clock = std::chrono::steady_clock;
    struct Message { uint8_t channel; Bytes data; };

    Cs2() = default;
    ~Cs2();
    Cs2(const Cs2&) = delete;

    void Connect(const std::string& ip, const std::atomic<bool>& stop, uint16_t port = 32108);
    void Send(uint32_t command, const Bytes& payload);
    // Waits up to timeoutMs for traffic; complete messages go to `inbox`.
    void Poll(int timeoutMs);
    bool IsTcp() const { return tcp_; }

    std::deque<Message> inbox;

    static constexpr uint8_t kCommands = 0, kMedia = 2, kAudio = 3;

private:
    struct Channel {
        uint16_t next = 0;
        std::map<uint16_t, Bytes> early;  // UDP packets that overtook others
        Bytes partial;
    };
    struct Unacked { uint16_t seq; Bytes packet; Clock::time_point sent; int tries; };

    void OpenTcp(const sockaddr_in& to);
    void Write(const uint8_t* p, size_t n);
    bool Read(Bytes& packet, int timeoutMs);
    void Handle(const Bytes& p);
    void HandleData(const Bytes& p);
    void Append(uint8_t channel, const uint8_t* p, size_t n);

    SOCKET sock_ = INVALID_SOCKET;
    bool tcp_ = false;
    sockaddr_in peer_{};
    Bytes tcpIn_;
    Channel channels_[4];
    uint16_t commandSeq_ = 0;
    std::deque<Unacked> unacked_;
    Clock::time_point lastPing_{};
};
