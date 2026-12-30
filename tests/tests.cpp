// Known-answer tests for the ciphers, a scripted Xiaomi cloud, and a mock camera that loses and reorders packets.
#include <cstdio>
#include <cstring>
#include <random>
#include <ws2tcpip.h>

#include "session.h"
#include "snap.h"

static int failed;
#define CHECK(x) do { if (!(x)) { ++failed; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static Key K(const char* hex) { Bytes b = Unhex(hex); Key k; std::copy(b.begin(), b.end(), k.begin()); return k; }
template <class T> static std::string H(const T& b) { return Hex(b.data(), b.size()); }

static void Ciphers() {
    // RFC 7748, 5.2 and 6.1
    CHECK(H(X25519(K("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4"),
                   K("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c"))) ==
          "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
    Key b = K("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    CHECK(H(X25519Public(b)) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    // NaCl's core1 test
    CHECK(H(HSalsa20(K("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"))) ==
          "1b27556473e985d462cd51197a9a46c76009549eac6474f206c4ee0844f68389");
    // RFC 8439, A.1 #1: the key stream of a zero key
    Bytes z(64);
    uint8_t nonce[12] = {};
    ChaCha20(Key{}, nonce, z.data(), z.size());
    CHECK(H(z) == "76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586");
    // RFC 6229: RC4, key 0102030405, stream from offset 1024
    std::string s = Rc4Drop1024({1, 2, 3, 4, 5}, std::string(16, 0));
    CHECK(Hex((uint8_t*)s.data(), 16) == "30abbcc7c20b01609f23ee2d5f6bb7df");
    CHECK(H(Sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    Bytes msg(1000, 7);
    Bytes sealed = Seal(b, msg.data(), msg.size());
    CHECK(Open(b, sealed.data(), sealed.size()) == msg);
}

static void CloudSignIn() {
    const std::string secret = "0123456789abcdef";
    int signIns = 0, calls = 0;
    std::string seenCookies;
    Cloud cloud([&](const std::string& method, const std::string& url, const std::string& cookies, const std::string& body) {
        HttpResult r;
        r.status = 200;
        if (url.find("/pass/serviceLogin") != std::string::npos) {
            ++signIns;
            CHECK(cookies == "userId=42; passToken=V1:old");
            r.body = "&&&START&&&{\"ssecurity\":\"" + Base64(secret.data(), secret.size()) + "\",\"location\":\"https://sts.api.io.mi.com/sts\"}";
        } else if (url == "https://sts.api.io.mi.com/sts") {
            r.status = 302;
            r.headers = {{"location", "/fe/confirm?skipUrl=%2Fskip"}, {"set-cookie", "cUserId=c42; Path=/"}};
        } else if (url == "https://sts.api.io.mi.com/skip") {
            r.headers = {{"set-cookie", "serviceToken=st" + std::to_string(signIns) + "; HttpOnly"}};
        } else if (url.find("/app/") != std::string::npos) {
            if (++calls == 2) { r.status = 401; return r; }
            seenCookies = cookies;
            CHECK(method == "POST");
            auto field = [&](const std::string& n) {
                size_t at = body.find(n + "=") + n.size() + 1;
                std::string raw = body.substr(at, body.find('&', at) - at), out;
                for (size_t i = 0; i < raw.size(); ++i) if (raw[i] == '%') { out += (char)strtol(raw.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; } else out += raw[i];
                return out;
            };
            Bytes seed(secret.begin(), secret.end()), nonce = Unbase64(field("_nonce"));
            seed.insert(seed.end(), nonce.begin(), nonce.end());
            Bytes key = Sha256(seed), data = Unbase64(field("data"));
            CHECK(Rc4Drop1024(key, std::string(data.begin(), data.end())) == "{}");
            std::string out = Rc4Drop1024(key, R"({"code":0,"result":{"list":[{"did":"7","name":"Cam","model":"test.camera.v1","localip":"10.0.0.9","isOnline":true},{"did":"8","model":"roborock.vacuum.s5"}]}})");
            r.body = Base64(out.data(), out.size());
        }
        return r;
    });
    cloud.SetToken("42", "V1:old");
    auto cams = cloud.Cameras("sg");
    CHECK(cams.size() == 1 && cams[0].ip == "10.0.0.9" && cams[0].region == "sg");
    CHECK(seenCookies == "userId=42; cUserId=c42; serviceToken=st1");
    cams = cloud.Cameras("sg");  // the session has expired: signs in again by itself
    CHECK(cams.size() == 1 && signIns == 2);
    CHECK(seenCookies == "userId=42; cUserId=c42; serviceToken=st2");
}

// Speaks the camera's side of the protocol. Media packets are lost, repeated and reordered over UDP.
class MockCamera {
public:
    KeyPair keys = NewKeyPair();
    uint16_t port = 0;
    std::vector<Bytes> frames;
    std::atomic<bool> gotStart{false}, gotClose{false};

    explicit MockCamera(bool tcp) : tcp_(tcp) {
        std::mt19937 rng(1);
        for (int i = 0; i < 200; ++i) {
            Bytes f = {0, 0, 0, 1, (uint8_t)(i % 40 ? 2 : 64), 1};
            f.resize(20 + rng() % (i % 40 ? 6000 : 60000));
            for (size_t k = 6; k < f.size(); ++k) f[k] = (uint8_t)(rng() | 4);
            frames.push_back(f);
        }
        udp_ = Bind(SOCK_DGRAM, 0, port);
        if (tcp) { uint16_t same = 0; listen_ = Bind(SOCK_STREAM, port, same); listen(listen_, 1); }
        thread_ = std::thread([this] { Run(); });
    }
    ~MockCamera() { stop_ = true; thread_.join(); closesocket(udp_); if (tcp_) { closesocket(listen_); closesocket(conn_); } }

private:
    static SOCKET Bind(int type, uint16_t port, uint16_t& bound) {
        SOCKET s = socket(AF_INET, type, 0);
        sockaddr_in a{AF_INET, htons(port)};
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        CHECK(bind(s, (sockaddr*)&a, sizeof a) == 0);
        int n = sizeof a;
        getsockname(s, (sockaddr*)&a, &n);
        bound = ntohs(a.sin_port);
        return s;
    }
    void Put(const Bytes& p) {
        if (conn_ == INVALID_SOCKET) { sendto(udp_, (char*)p.data(), (int)p.size(), 0, (sockaddr*)&peer_, sizeof peer_); return; }
        Bytes f(8);
        f[0] = (uint8_t)(p.size() >> 8); f[1] = (uint8_t)p.size(); f[2] = 0x68;
        f.insert(f.end(), p.begin(), p.end());
        send(conn_, (char*)f.data(), (int)f.size(), 0);
    }
    static Bytes Data(uint8_t ch, uint16_t seq, const uint8_t* p, size_t n) {
        Bytes b = {0xF1, 0xD0, (uint8_t)((n + 4) >> 8), (uint8_t)(n + 4), 0xD1, ch, (uint8_t)(seq >> 8), (uint8_t)seq};
        b.insert(b.end(), p, p + n);
        return b;
    }
    static Bytes Sized(const Bytes& m) {
        Bytes b = {(uint8_t)(m.size() >> 24), (uint8_t)(m.size() >> 16), (uint8_t)(m.size() >> 8), (uint8_t)m.size()};
        b.insert(b.end(), m.begin(), m.end());
        return b;
    }
    bool Get(Bytes& p, int ms) {
        SOCKET s = tcp_ && conn_ != INVALID_SOCKET ? conn_ : udp_;
        fd_set set; FD_ZERO(&set); FD_SET(s, &set);
        timeval tv{0, ms * 1000};
        if (select(0, &set, 0, 0, &tv) <= 0) return false;
        p.resize(4096);
        if (s == conn_) {
            uint8_t h[8];
            if (recv(s, (char*)h, 8, MSG_WAITALL) != 8) { stop_ = true; return false; }
            p.resize(h[0] << 8 | h[1]);
            return recv(s, (char*)p.data(), (int)p.size(), MSG_WAITALL) == (int)p.size();
        }
        int len = sizeof peer_, n = recvfrom(s, (char*)p.data(), (int)p.size(), 0, (sockaddr*)&peer_, &len);
        if (n <= 0) return false;
        p.resize(n);
        return true;
    }
    void Run() {
        Bytes punch = {0xF1, 0x41, 0, 20}, p;
        punch.resize(24, 'D');
        std::mt19937 rng(2);
        std::map<uint16_t, Bytes> waiting;  // by sequence, until acknowledged
        Bytes stream;
        uint16_t seq = 0;
        size_t at = 0;
        int commandDrops = 1;
        Key shared{};
        while (!stop_) {
            while (Get(p, 1)) {
                if (p[1] == 0x30) Put(punch);
                else if (p[1] == 0x41) {
                    Bytes ready = punch;
                    ready[1] = tcp_ ? 0x43 : 0x42;
                    sendto(udp_, (char*)ready.data(), (int)ready.size(), 0, (sockaddr*)&peer_, sizeof peer_);
                    if (tcp_ && conn_ == INVALID_SOCKET) conn_ = accept(listen_, 0, 0);
                } else if (p[1] == 0xF0) gotClose = true;
                else if (p[1] == 0xD1) for (size_t i = 8; i + 1 < p.size(); i += 2) waiting.erase((uint16_t)(p[i] << 8 | p[i + 1]));
                else if (p[1] == 0xD0 && p[5] == 0) {
                    if (!tcp_ && commandDrops-- > 0) continue;  // the client has to repeat it
                    if (!tcp_) Put({0xF1, 0xD1, 0, 6, 0xD1, 0, 0, 1, p[6], p[7]});
                    uint32_t cmd = p[12] << 24 | p[13] << 16 | p[14] << 8 | p[15];
                    if (cmd == 0x100) {
                        const json::Value v = json::Parse(std::string(p.begin() + 16, p.end()));
                        CHECK(v["sign"].AsString() == "SIGN");
                        shared = SharedKey(K(v["public_key"].AsString().c_str()), keys.secret);
                        std::string text = std::string("\x01\x01\x00\x00", 4) + "{\"result\":\"success\"}";
                        Bytes m = Sized(Bytes(text.begin(), text.end()));
                        Put(Data(0, 0, m.data(), m.size()));
                    } else if (cmd == 0x1001) {
                        Bytes c = Open(shared, p.data() + 16, p.size() - 16);
                        if (c[2] == 1 && c[3] == 0x12) {
                            CHECK(std::string(c.begin() + 4, c.end()) == "{\"operation\":3}");
                            const std::string text = std::string("\0\0\x01\x13", 4) + "{\"ret\":0,\"angle\":51}";
                            Bytes sealed = Seal(shared, (const uint8_t*)text.data(), text.size()), m = {0, 0, 0x10, 1};
                            m.insert(m.end(), sealed.begin(), sealed.end());
                            m = Sized(m);
                            Put(Data(0, 1, m.data(), m.size()));
                        } else if (c[2] == 1 && c[3] == 2) {
                            CHECK(std::string(c.begin() + 4, c.end()) == "{\"videoquality\":2,\"enableaudio\":1}");
                            gotStart = true;
                            for (size_t i = 0; i < frames.size(); ++i) {
                                Bytes h(32), body = Seal(shared, frames[i].data(), frames[i].size());
                                h[4] = 5;
                                h[16] = (uint8_t)i;
                                h.insert(h.end(), body.begin(), body.end());
                                h = Sized(h);
                                stream.insert(stream.end(), h.begin(), h.end());
                            }
                        }
                    }
                }
            }
            for (int burst = 0; burst < 40 && at < stream.size() && (tcp_ || waiting.size() < 200); ++burst) {
                size_t n = std::min<size_t>(1024, stream.size() - at);
                Bytes d = Data(2, seq, &stream[at], n);
                at += n;
                if (tcp_) Put(d); else waiting[seq] = d;
                ++seq;
            }
            if (!tcp_) {
                std::vector<const Bytes*> order;
                for (auto& w : waiting) order.push_back(&w.second);
                std::shuffle(order.begin(), order.end(), rng);
                for (auto d : order) if (rng() % 10 < 7) { Put(*d); if (rng() % 10 == 0) Put(*d); }
            }
        }
    }
    bool tcp_;
    SOCKET udp_ = INVALID_SOCKET, listen_ = INVALID_SOCKET, conn_ = INVALID_SOCKET;
    sockaddr_in peer_{};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

static void Stream(bool tcp) {
    MockCamera cam(tcp);
    std::vector<Bytes> got;
    std::atomic<bool> stop{false};
    try {
        KeyPair keys = NewKeyPair();
        CameraAccess access{4, cam.keys.pub, "SIGN"};
        CameraLink link("127.0.0.1", keys, access, stop, cam.port);
        CHECK(link.IsTcp() == tcp);
        int angle = 0;
        link.onMotor = [&](const json::Value& v) { angle = v["angle"].AsInt(); };
        link.Start(2);
        link.Motor(kMotorUp);
        auto end = Cs2::Clock::now() + std::chrono::seconds(20);
        while (got.size() < cam.frames.size() && Cs2::Clock::now() < end)
            link.Receive(50, [&](Media&& m) {
                CHECK(m.codec == Media::H265 && m.key == (got.size() % 40 == 0) && m.timeMs == got.size());
                got.push_back(std::move(m.data));
            });
        CHECK(angle == 51);
    } catch (const std::exception& e) {
        printf("exception: %s\n", e.what());
        CHECK(false);
    }
    CHECK(got == cam.frames);
    Sleep(100);
    CHECK(cam.gotClose);
    printf("%s: %zu of %zu frames\n", tcp ? "tcp" : "udp", got.size(), cam.frames.size());
}

static void Snapping() {
    const RECT screen{0, 0, 2560, 1440}, work{0, 0, 2560, 1392};
    auto moved = [&](LONG x, LONG y) {
        RECT r{x, y, x + 400, y + 225};
        SnapMove(r, work, screen, 16);
        CHECK(r.right - r.left == 400 && r.bottom - r.top == 225);
        return std::pair(r.left, r.top);
    };
    CHECK(moved(1000, 500) == std::pair(1000L, 500L));
    CHECK(moved(12, -9) == std::pair(0L, 0L));
    CHECK(moved(2150, 1175) == std::pair(2160L, 1167L));   // right edge and taskbar
    CHECK(moved(1000, 1183) == std::pair(1000L, 1167L));
    CHECK(moved(1000, 1184) == std::pair(1000L, 1184L));   // out of reach
    CHECK(moved(1000, 1210) == std::pair(1000L, 1215L));   // over the taskbar: the bottom of the screen
    auto sized = [&](WPARAM edge, RECT r, RECT want) { KeepShape(edge, r, work, screen); CHECK(EqualRect(&r, &want)); };
    sized(WMSZ_LEFT, {1920, 1167, 2560, 1392}, {1920, 1032, 2560, 1392});  // docked at the bottom right: grows up
    sized(WMSZ_TOP, {2160, 1032, 2560, 1392}, {1920, 1032, 2560, 1392});
    sized(WMSZ_RIGHT, {100, 100, 740, 325}, {100, 100, 740, 460});
    sized(WMSZ_TOPLEFT, {1920, 1100, 2560, 1392}, {1920, 1032, 2560, 1392});
}

int main(int argc, char** argv) try {
    setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    const std::string part = argc > 1 ? argv[1] : "";
    if (part == "ciphers") Ciphers();
    else if (part == "cloud") CloudSignIn();
    else if (part == "snap") Snapping();
    else if (part == "udp" || part == "tcp") Stream(part == "tcp");
    else return puts("tests ciphers|cloud|snap|udp|tcp"), 2;
    printf("%s: %s\n", part.c_str(), failed ? "FAILED" : "passed");
    return failed != 0;
} catch (const std::exception& e) {
    printf("exception: %s\n", e.what());
    return 1;
}
