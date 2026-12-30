#include "session.h"

#include <algorithm>

namespace {
constexpr uint32_t kAuthRequest = 0x100, kAuthResponse = 0x101, kVideoStart = 0x102, kVideoStop = 0x103, kMotorRequest = 0x112,
                   kMotorResponse = 0x113, kEncoded = 0x1001;
constexpr size_t kMediaHeader = 32;

uint32_t Le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
// The camera's own command numbers come in either byte order.
bool IsCommand(const uint8_t* p, uint32_t command) { return Le32(p) == command || Be32(p) == command; }

struct PoweredOff {};
}  // namespace

bool IsKeyFrame(int codec, const Bytes& b) {
    // A frame that decoding can start from carries its parameter sets in front.
    for (size_t i = 0; i + 3 < b.size() && i < 512; ++i) {
        if (b[i] || b[i + 1] || b[i + 2] != 1) continue;
        const uint8_t h = b[i + 3];
        if (codec == Media::H265 ? ((h >> 1) & 63) == 32 : (h & 31) == 7) return true;
    }
    return false;
}

CameraLink::CameraLink(const std::string& ip, const KeyPair& keys, const CameraAccess& access, const std::atomic<bool>& stop, uint16_t port)
    : key_(SharedKey(access.devicePublic, keys.secret)) {
    net_.Connect(ip, stop, port);
    json::Value auth;
    auth["public_key"] = Hex(keys.pub.data(), keys.pub.size());
    auth["sign"] = access.sign;
    auth["uuid"] = "";
    auth["support_encrypt"] = 0;
    const std::string text = json::Dump(auth);
    net_.Send(kAuthRequest, Bytes(text.begin(), text.end()));

    const auto deadline = Cs2::Clock::now() + std::chrono::seconds(6);
    while (Cs2::Clock::now() < deadline) {
        if (stop) throw Error("Stopped");
        net_.Poll(100);
        while (!net_.inbox.empty()) {
            Cs2::Message m = std::move(net_.inbox.front());
            net_.inbox.pop_front();
            if (m.channel != Cs2::kCommands || m.data.size() < 4) continue;
            const json::Value v = json::Parse(std::string(m.data.begin() + 4, m.data.end()).c_str());
            if (v["result"].AsString() == "success") return;
            Log("camera: authorization answer: %.200s", json::Dump(v).c_str());
            throw Error("The camera refused the authorization");
        }
    }
    throw Error("The camera did not answer the authorization");
}

void CameraLink::Command(uint32_t command, const std::string& json) {
    Bytes b;
    for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(command >> (24 - 8 * i)));
    b.insert(b.end(), json.begin(), json.end());
    net_.Send(kEncoded, Seal(key_, b.data(), b.size()));
}

void CameraLink::Start(int quality) {
    Command(kVideoStart, "{\"videoquality\":" + std::to_string(quality) + ",\"enableaudio\":1}");
}

void CameraLink::Motor(int operation) { Command(kMotorRequest, "{\"operation\":" + std::to_string(operation) + "}"); }

void CameraLink::HandleReply(const Bytes& m) {
    if (m.size() < 4 + 8 + 4 || !IsCommand(m.data(), kEncoded)) return;
    const Bytes b = Open(key_, m.data() + 4, m.size() - 4);
    if (!onMotor || !IsCommand(b.data(), kMotorResponse)) return;
    onMotor(json::Parse(std::string(b.begin() + 4, b.end()).c_str()));
}

void CameraLink::Stop() { Command(kVideoStop, ""); }

void CameraLink::Receive(int timeoutMs, const std::function<void(Media&&)>& sink) {
    net_.Poll(timeoutMs);
    while (!net_.inbox.empty()) {
        Cs2::Message m = std::move(net_.inbox.front());
        net_.inbox.pop_front();
        if (m.channel == Cs2::kCommands) HandleReply(m.data);
        if (m.channel != Cs2::kMedia && m.channel != Cs2::kAudio) continue;
        if (m.data.size() < kMediaHeader + 8) continue;
        const uint8_t* h = m.data.data();
        Media out;
        out.codec = (int)Le32(h + 4);
        out.sampleRate = (Le32(h + 12) >> 3) & 15 ? 16000 : 8000;
        out.timeMs = Le32(h + 16) | (uint64_t)Le32(h + 20) << 32;
        out.data = Open(key_, h + kMediaHeader, m.data.size() - kMediaHeader);
        if (out.codec == Media::H264 || out.codec == Media::H265) out.key = IsKeyFrame(out.codec, out.data);
        sink(std::move(out));
    }
}

Session::Session(std::shared_ptr<Cloud> cloud, Camera cam, int quality, Events events)
    : cloud_(std::move(cloud)), cam_(std::move(cam)), events_(std::move(events)), quality_(quality) {
    thread_ = std::thread([this] { Run(); });
}

Session::~Session() {
    stop_ = true;
    Wake();
    thread_.join();
}

void Session::Wake() {
    { std::lock_guard lock(mutex_); woken_ = true; }
    wake_.notify_all();
}

void Session::Sleep(int ms) {
    std::unique_lock lock(mutex_);
    wake_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return woken_; });
    woken_ = false;
}

void Session::SetQuality(int quality) { quality_ = quality; restart_ = true; Wake(); }
void Session::SetPower(bool on) { power_ = on; restart_ = true; Wake(); }
void Session::Move(int operation) { move_ = operation; }
void Session::Retry() { Wake(); }

void Session::Run() {
    int failures = 0;
    events_.status("connecting", "");
    while (!stop_) {
        live_ = false;
        std::string problem;
        try {
            restart_ = false;
            Watch();
            if (!stop_) events_.status("connecting", "");
            failures = 0;
            continue;
        } catch (const PoweredOff&) {
            events_.status("off", "");
            Sleep(10000);
            continue;
        } catch (const SignInNeeded& e) {
            Log("session: %s", e.what());
            events_.status("signedout", e.what());
            return;
        } catch (const std::exception& e) {
            problem = e.what();
        }
        if (stop_) break;
        if (live_) failures = 0;
        Log("session: %s", problem.c_str());
        events_.status("reconnecting", problem);
        Sleep(std::min(1000 << std::min(failures++, 4), 15000));
        // The router may have given the camera another address meanwhile.
        if (failures == 3 && !stop_) try {
            for (auto& c : cloud_->Cameras(cam_.region)) if (c.did == cam_.did) cam_.ip = c.ip;
        } catch (const Error&) {}
    }
}

// Returns when the settings changed, throws when the connection ended.
void Session::Watch() {
    const int power = power_.exchange(-1);
    if (power >= 0) cloud_->SetPower(cam_, power != 0);
    if (power == 0) throw PoweredOff{};
    if (power < 0) {
        bool on = true;
        try { on = cloud_->PowerOn(cam_); } catch (const SignInNeeded&) { throw; } catch (const Error& e) { Log("session: power state: %s", e.what()); }
        if (!on) throw PoweredOff{};
    }
    const KeyPair keys = NewKeyPair();
    const CameraAccess access = cloud_->Access(cam_, keys.pub);
    if (access.vendor != 4) throw Error("This camera uses a connection type that is not supported (" + std::to_string(access.vendor) + ")");
    if (stop_) return;

    CameraLink link(cam_.ip, keys, access, stop_);
    int answers = 0;
    link.onMotor = [&](const json::Value& v) { if (++answers <= 40) Log("motor: %.200s", json::Dump(v).c_str()); };
    link.Start(quality_);
    link.Motor(kMotorPosition);
    move_ = 0;
    auto last = Cs2::Clock::now();
    bool gotKey = false;
    while (!stop_ && !restart_) {
        link.Receive(100, [&](Media&& m) {
            const bool video = m.codec == Media::H264 || m.codec == Media::H265;
            if (video) {
                last = Cs2::Clock::now();
                if (!gotKey && m.key) {
                    gotKey = live_ = true;
                    Log("session: video codec %d", m.codec);
                    events_.status("live", link.IsTcp() ? "TCP" : "UDP");
                }
                if (!gotKey) return;
            }
            events_.media(std::move(m));
        });
        if (const int operation = move_.exchange(0)) {
            if (answers < 40) Log("motor: operation %d", operation);
            link.Motor(operation);
        }
        if (Cs2::Clock::now() - last > std::chrono::seconds(8)) throw Error("No video from the camera");
    }
    link.Stop();
}
