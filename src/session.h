// One camera being watched: connects, receives, reconnects, on its own thread.
#pragma once
#include <condition_variable>
#include <memory>
#include <thread>

#include "cloud.h"
#include "cs2.h"

struct Media {
    enum Kind { H264 = 4, H265 = 5, Pcmu = 1026, Pcma = 1027 };
    int codec = 0;
    bool key = false;  // video that decoding can start from
    int sampleRate = 0;
    uint64_t timeMs = 0;
    Bytes data;
};

// The first four turn the camera by one step.
enum MotorOperation { kMotorLeft = 1, kMotorRight = 2, kMotorUp = 3, kMotorDown = 4, kMotorPosition = 6 };

// The encrypted conversation with the camera on top of the transport.
class CameraLink {
public:
    CameraLink(const std::string& ip, const KeyPair& keys, const CameraAccess& access, const std::atomic<bool>& stop, uint16_t port = 32108);
    void Start(int quality);
    void Stop();
    void Motor(int operation);  // MotorOperation
    void Receive(int timeoutMs, const std::function<void(Media&&)>& sink);
    bool IsTcp() const { return net_.IsTcp(); }
    std::function<void(const json::Value&)> onMotor;  // the camera's answer to Motor

private:
    void Command(uint32_t command, const std::string& json);
    void HandleReply(const Bytes& message);
    Cs2 net_;
    Key key_;
};

class Session {
public:
    struct Events {
        std::function<void(const std::string& state, const std::string& detail)> status;
        std::function<void(Media&&)> media;
    };
    Session(std::shared_ptr<Cloud> cloud, Camera cam, int quality, Events events);
    ~Session();

    void SetQuality(int quality);  // 1 SD, 2 HD, 0 auto
    void SetPower(bool on);
    void Move(int operation);
    void Retry();
    const Camera& Cam() const { return cam_; }

private:
    void Run();
    void Watch();
    void Sleep(int ms);
    void Wake();

    std::shared_ptr<Cloud> cloud_;
    Camera cam_;
    Events events_;
    std::atomic<bool> stop_{false}, restart_{false};
    std::atomic<int> quality_, power_{-1}, move_{0};
    bool live_ = false;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool woken_ = false;
    std::thread thread_;
};

bool IsKeyFrame(int codec, const Bytes& annexB);
