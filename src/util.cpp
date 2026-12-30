#include "util.h"

#include <dpapi.h>
#include <shlobj.h>
#include <wincrypt.h>

#include <cstdarg>
#include <fstream>
#include <mutex>

std::wstring Widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

fs::path ExeDir() {
    std::wstring buf(32768, 0);
    buf.resize(GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size()));
    return fs::path(buf).parent_path();
}

fs::path DataDir() {
    static const fs::path dir = [] {
        PWSTR p = nullptr;
        SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p);
        fs::path d = fs::path(p ? p : L".") / L"MiCam";
        CoTaskMemFree(p);
        std::error_code ec;
        fs::create_directories(d, ec);
        return d;
    }();
    return dir;
}

bool ReadFileBytes(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

bool WriteFileBytes(const fs::path& p, const std::string& data) {
    fs::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f.write(data.data(), data.size())) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

std::string Hex(const uint8_t* p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

Bytes Unhex(const std::string& s) {
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        throw Error("Bad hex data");
    };
    if (s.size() % 2) throw Error("Bad hex data");
    Bytes out;
    for (size_t i = 0; i < s.size(); i += 2) out.push_back((uint8_t)(digit(s[i]) << 4 | digit(s[i + 1])));
    return out;
}

std::string Base64(const void* p, size_t n) {
    if (!n) return {};
    DWORD len = 0;
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    CryptBinaryToStringA((const BYTE*)p, (DWORD)n, flags, nullptr, &len);
    std::string s(len, 0);
    CryptBinaryToStringA((const BYTE*)p, (DWORD)n, flags, s.data(), &len);
    s.resize(len);
    return s;
}

Bytes Unbase64(const std::string& s) {
    DWORD len = 0;
    if (s.empty()) return {};
    if (!CryptStringToBinaryA(s.data(), (DWORD)s.size(), CRYPT_STRING_BASE64, nullptr, &len, nullptr, nullptr))
        throw Error("Bad base64 data");
    Bytes out(len);
    CryptStringToBinaryA(s.data(), (DWORD)s.size(), CRYPT_STRING_BASE64, out.data(), &len, nullptr, nullptr);
    out.resize(len);
    return out;
}

std::string Protect(const std::string& plain) {
    DATA_BLOB in{(DWORD)plain.size(), (BYTE*)plain.data()}, out{};
    if (!CryptProtectData(&in, L"MiCam", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string s = Base64(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return s;
}

std::string Unprotect(const std::string& stored) try {
    Bytes b = Unbase64(stored);
    DATA_BLOB in{(DWORD)b.size(), b.data()}, out{};
    if (b.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string s((char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return s;
} catch (const Error&) {
    return {};
}

static std::mutex logMutex;
static FILE* logFile;

void LogInit(const fs::path& file) { logFile = _wfsopen(file.c_str(), L"w", _SH_DENYWR); }

void Log(const char* fmt, ...) {
    std::lock_guard lock(logMutex);
    if (!logFile) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(logFile, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(logFile, fmt, a);
    va_end(a);
    fputc('\n', logFile);
    fflush(logFile);
}
