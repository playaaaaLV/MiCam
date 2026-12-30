#include "cloud.h"

#include <winhttp.h>

#include <algorithm>
#include <ctime>
#include <memory>

namespace {

struct CloseHandleInet { void operator()(void* h) const { WinHttpCloseHandle(h); } };
using Inet = std::unique_ptr<void, CloseHandleInet>;

std::string HeaderValue(const HttpResult& r, const std::string& name) {
    for (auto& [k, v] : r.headers) if (k == name) return v;
    return {};
}

std::string UrlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else out += s[i] == '+' ? ' ' : s[i];
    }
    return out;
}

std::string QueryValue(const std::string& url, const std::string& name) {
    size_t q = url.find('?');
    while (q != std::string::npos) {
        size_t end = url.find('&', q + 1);
        std::string part = url.substr(q + 1, end == std::string::npos ? end : end - q - 1);
        if (part.compare(0, name.size() + 1, name + "=") == 0) return UrlDecode(part.substr(name.size() + 1));
        q = end;
    }
    return {};
}

std::string Resolve(const std::string& base, const std::string& target) {
    if (target.rfind("https://", 0) == 0) return target;
    if (target.empty() || target[0] != '/' || target.rfind("//", 0) == 0) throw Error("Unexpected redirect from Xiaomi");
    return base.substr(0, base.find('/', 8)) + target;
}

// Sign-in answers are JSON behind a fixed prefix.
json::Value LoginJson(const HttpResult& r) {
    static const std::string prefix = "&&&START&&&";
    bool ok = r.status == 200 && r.body.rfind(prefix, 0) == 0;
    json::Value v;
    if (ok) v = json::Parse(r.body.substr(prefix.size()), &ok);
    if (!ok) throw Error("Xiaomi sign-in server answered " + std::to_string(r.status));
    return v;
}

const char* const kRegions[] = {"cn", "de", "i2", "ru", "sg", "tw", "us"};

std::string BaseUrl(const std::string& region) {
    return "https://" + (region == "cn" ? "" : region + ".") + "api.io.mi.com/app";
}

}  // namespace

std::string UrlEncode(const std::string& s) {
    std::string out;
    char buf[4];
    for (unsigned char c : s) {
        if (isalnum(c) || strchr("-_.~", c)) out += (char)c;
        else { snprintf(buf, sizeof buf, "%%%02X", c); out += buf; }
    }
    return out;
}

HttpResult Http(const std::string& method, const std::string& url, const std::string& cookies, const std::string& body) {
    static const Inet session = [] {
        Inet s(WinHttpOpen(L"MiCam/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
        if (s) WinHttpSetTimeouts(s.get(), 8000, 8000, 10000, 10000);
        return s;
    }();
    std::wstring wurl = Widen(url), host(256, 0);
    URL_COMPONENTS u{sizeof u};
    u.lpszHostName = host.data();
    u.dwHostNameLength = (DWORD)host.size();
    u.dwUrlPathLength = u.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) throw Error("Bad address from Xiaomi");

    auto fail = [] { throw Error("No connection to Xiaomi's cloud (" + std::to_string(GetLastError()) + ")"); };
    Inet conn(WinHttpConnect(session.get(), host.c_str(), u.nPort, 0));
    if (!conn) fail();
    std::wstring path = u.lpszUrlPath ? std::wstring(u.lpszUrlPath) : L"/";  // runs to the end of the URL
    if (size_t hash = path.find(L'#'); hash != std::wstring::npos) path.resize(hash);
    Inet req(WinHttpOpenRequest(conn.get(), Widen(method).c_str(), path.c_str(), nullptr, nullptr, nullptr,
                                WINHTTP_FLAG_SECURE | WINHTTP_FLAG_ESCAPE_DISABLE | WINHTTP_FLAG_ESCAPE_DISABLE_QUERY));
    if (!req) fail();
    DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(req.get(), WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);

    std::wstring headers;
    if (!cookies.empty()) headers += L"Cookie: " + Widen(cookies) + L"\r\n";
    if (method == "POST") headers += L"Content-Type: application/x-www-form-urlencoded\r\n";
    if (!WinHttpSendRequest(req.get(), headers.empty() ? nullptr : headers.c_str(), (DWORD)headers.size(), (void*)body.data(),
                            (DWORD)body.size(), (DWORD)body.size(), 0) ||
        !WinHttpReceiveResponse(req.get(), nullptr)) fail();

    HttpResult r;
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
    r.status = (int)status;
    size = 0;
    WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, nullptr, nullptr, &size, nullptr);
    std::wstring raw(size / sizeof(wchar_t), 0);
    WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, nullptr, raw.data(), &size, nullptr);
    std::string text = Narrow(raw);
    for (size_t at = 0; at < text.size();) {
        size_t end = std::min(text.find("\r\n", at), text.size());
        std::string line = text.substr(at, end - at);
        at = end + 2;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        for (char& c : name) c = (char)tolower((unsigned char)c);
        size_t v = line.find_first_not_of(' ', colon + 1);
        r.headers.emplace_back(name, v == std::string::npos ? "" : line.substr(v));
    }
    for (;;) {
        char buf[16384];
        DWORD got = 0;
        if (!WinHttpReadData(req.get(), buf, sizeof buf, &got)) fail();
        if (!got) break;
        r.body.append(buf, got);
        if (r.body.size() > 16 << 20) throw Error("Answer from Xiaomi is too large");
    }
    return r;
}

void Cloud::SetToken(const std::string& userId, const std::string& passToken) {
    std::lock_guard lock(mutex_);
    userId_ = userId;
    passToken_ = passToken;
    cookies_.clear();
    ssecurity_.clear();
}

bool Cloud::HasToken() {
    std::lock_guard lock(mutex_);
    return !userId_.empty() && !passToken_.empty();
}

std::string Cloud::PassToken() {
    std::lock_guard lock(mutex_);
    return passToken_;
}

void Cloud::SignIn() {
    if (userId_.empty() || passToken_.empty()) throw SignInNeeded("Not signed in");
    const json::Value v = LoginJson(http_("GET", "https://account.xiaomi.com/pass/serviceLogin?_json=true&sid=xiaomiio",
                                    "userId=" + userId_ + "; passToken=" + passToken_, ""));
    const std::string& location = v["location"].AsString();
    if (location.empty()) {
        Log("cloud: sign-in refused, code %d", v["code"].AsInt());
        throw SignInNeeded("Xiaomi asks to sign in again");
    }
    ssecurity_ = Unbase64(v["ssecurity"].AsString());
    if (v["passToken"].IsString() && !v["passToken"].AsString().empty()) passToken_ = v["passToken"].AsString();
    FollowLocation(location);
    Log("cloud: signed in");
}

// Collects the service cookies along the redirects.
void Cloud::FollowLocation(std::string url) {
    std::map<std::string, std::string> cookies;
    bool skipped = false;
    for (int hop = 0; hop < 12; ++hop) {
        HttpResult r = http_("GET", url, "", "");
        for (auto& [name, value] : r.headers) {
            if (name == "set-cookie") {
                size_t eq = value.find('='), end = value.find(';');
                if (eq != std::string::npos && eq < end) {
                    std::string v = value.substr(eq + 1, end == std::string::npos ? end : end - eq - 1);
                    if (!v.empty() && v != "EXPIRED") cookies[value.substr(0, eq)] = v;
                }
            } else if (name == "extension-pragma") {
                const json::Value extension = json::Parse(value);
                if (extension["ssecurity"].IsString()) ssecurity_ = Unbase64(extension["ssecurity"].AsString());
            }
        }
        std::string next;
        if (r.status >= 300 && r.status < 400) next = HeaderValue(r, "location");
        else if (r.status != 200) throw Error("Xiaomi sign-in answered " + std::to_string(r.status));
        else if (!skipped) {
            // A page that suggests confirming the phone number names the way past it.
            next = QueryValue(url, "skipUrl");
            skipped = true;
        }
        if (next.empty()) break;
        url = Resolve(url, next);
    }
    if (cookies["serviceToken"].empty() || ssecurity_.empty()) throw SignInNeeded("Xiaomi did not open a session");
    if (!cookies["passToken"].empty()) passToken_ = cookies["passToken"];
    cookies_ = "userId=" + userId_ + "; cUserId=" + cookies["cUserId"] + "; serviceToken=" + cookies["serviceToken"];
}

json::Value Cloud::Request(const std::string& region, const std::string& path, const json::Value& params) {
    std::lock_guard lock(mutex_);
    for (bool fresh = false;; fresh = true) {
        if (cookies_.empty()) { SignIn(); fresh = true; }

        uint8_t nonce[12];
        RandomBytes(nonce, 8);
        uint32_t minutes = (uint32_t)(time(nullptr) / 60);
        for (int i = 0; i < 4; ++i) nonce[8 + i] = (uint8_t)(minutes >> (24 - 8 * i));
        Bytes seed = ssecurity_;
        seed.insert(seed.end(), nonce, nonce + 12);
        const Bytes key = Sha256(seed);
        const std::string key64 = Base64(key.data(), key.size());
        auto sign = [&](const std::string& fields) {
            Bytes h = Sha1("POST&" + path + "&" + fields + "&" + key64);
            return Base64(h.data(), h.size());
        };
        auto encrypt = [&](const std::string& s) {
            std::string c = Rc4Drop1024(key, s);
            return Base64(c.data(), c.size());
        };
        const std::string plain = json::Dump(params);
        const std::string data = encrypt(plain), hash = encrypt(sign("data=" + plain));
        const std::string signature = sign("data=" + data + "&rc4_hash__=" + hash);

        HttpResult r = http_("POST", BaseUrl(region) + path, cookies_,
                             "_nonce=" + UrlEncode(Base64(nonce, 12)) + "&data=" + UrlEncode(data) + "&rc4_hash__=" +
                                 UrlEncode(hash) + "&signature=" + UrlEncode(signature));
        if (r.status == 401 && !fresh) { cookies_.clear(); continue; }
        if (r.status == 401) throw SignInNeeded("Xiaomi asks to sign in again");
        if (r.status != 200) throw Error("Xiaomi's cloud answered " + std::to_string(r.status));

        Bytes sealed = Unbase64(r.body);
        bool ok = false;
        json::Value v = json::Parse(Rc4Drop1024(key, std::string(sealed.begin(), sealed.end())), &ok);
        if (!ok) throw Error("Unreadable answer from Xiaomi's cloud");
        if (v["code"].AsInt() != 0) throw Error("Xiaomi: " + v["message"].AsString());
        return v["result"];
    }
}

std::vector<Camera> Cloud::Cameras(const std::string& firstRegion) {
    std::vector<std::string> order;
    if (!firstRegion.empty()) order.push_back(firstRegion);
    for (auto r : kRegions) if (r != firstRegion) order.push_back(r);

    std::vector<Camera> out;
    std::string failure;
    for (auto& region : order) {
        json::Value res;
        try {
            res = Request(region, "/v2/home/device_list_page", json::Value::MakeObject());
        } catch (const SignInNeeded&) {
            throw;
        } catch (const Error& e) {
            Log("cloud: region %s: %s", region.c_str(), e.what());
            failure = e.what();
            continue;
        }
        const json::Value& list = std::as_const(res)["list"];
        for (const json::Value& d : list.AsArray()) {
            const std::string& model = d["model"].AsString();
            if (model.find(".camera.") == std::string::npos && model.find(".cateye.") == std::string::npos) continue;
            Camera c{d["did"].AsString(), d["name"].AsString(), model, d["localip"].AsString(), region, d["isOnline"].AsBool()};
            Log("cloud: region %s has %s", region.c_str(), model.c_str());
            out.push_back(std::move(c));
        }
        if (!out.empty()) break;  // an account keeps its home in one region
    }
    if (out.empty() && !failure.empty()) throw Error(failure);
    return out;
}

CameraAccess Cloud::Access(const Camera& cam, const Key& clientPublic) {
    json::Value p;
    p["app_pubkey"] = Hex(clientPublic.data(), clientPublic.size());
    p["did"] = cam.did;
    p["support_vendors"] = "TUTK_CS2_MTP";
    const json::Value v = Request(cam.region, "/v2/device/miss_get_vendor", p);
    CameraAccess a;
    a.vendor = v["vendor"]["vendor"].AsInt();
    a.sign = v["sign"].AsString();
    Bytes pub = Unhex(v["public_key"].AsString());
    if (pub.size() != a.devicePublic.size()) throw Error("The camera gave no key");
    std::copy(pub.begin(), pub.end(), a.devicePublic.begin());
    return a;
}

static json::Value PowerProperty(const Camera& cam) {  // camera-control: on
    json::Value p;
    p["did"] = cam.did;
    p["siid"] = 2;
    p["piid"] = 1;
    return p;
}

static json::Value PropertyRequest(json::Value property) {
    json::Value p;
    p["params"].Push(std::move(property));
    return p;
}

bool Cloud::PowerOn(const Camera& cam) {
    const json::Value v = Request(cam.region, "/miotspec/prop/get", PropertyRequest(PowerProperty(cam)));
    if (v.AsArray().empty()) return true;
    return v.AsArray()[0]["value"].AsBool(true);
}

void Cloud::SetPower(const Camera& cam, bool on) {
    json::Value property = PowerProperty(cam);
    property["value"] = on;
    const json::Value v = Request(cam.region, "/miotspec/prop/set", PropertyRequest(std::move(property)));
    if (v.AsArray().empty() || v.AsArray()[0]["code"].AsInt() < 0) throw Error("The camera did not accept the command");
}
