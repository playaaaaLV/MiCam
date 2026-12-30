// Xiaomi's cloud: the sign-in by token, the list of cameras, the keys for a camera connection.
#pragma once
#include <functional>
#include <map>
#include <mutex>

#include "crypto.h"
#include "json.h"

struct HttpResult {
    int status = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;  // names in lower case
};
// One request, no redirects followed, no cookies kept.
HttpResult Http(const std::string& method, const std::string& url, const std::string& cookies, const std::string& body = {});

struct Camera {
    std::string did, name, model, ip, region;
    bool online = false;
};

struct CameraAccess {
    int vendor = 0;  // 4: CS2
    Key devicePublic{};
    std::string sign;
};

class Cloud {
public:
    using HttpFn = std::function<HttpResult(const std::string&, const std::string&, const std::string&, const std::string&)>;
    explicit Cloud(HttpFn http = Http) : http_(std::move(http)) {}

    void SetToken(const std::string& userId, const std::string& passToken);
    bool HasToken();
    std::string PassToken();  // Xiaomi may replace it at a sign-in

    std::vector<Camera> Cameras(const std::string& firstRegion);
    CameraAccess Access(const Camera& cam, const Key& clientPublic);
    bool PowerOn(const Camera& cam);
    void SetPower(const Camera& cam, bool on);

    json::Value Request(const std::string& region, const std::string& path, const json::Value& params);

private:
    void SignIn();
    void FollowLocation(std::string url);

    HttpFn http_;
    std::mutex mutex_;
    std::string userId_, passToken_, cookies_;
    Bytes ssecurity_;
};

std::string UrlEncode(const std::string& s);
