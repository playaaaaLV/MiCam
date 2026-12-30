#pragma once
#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };
// The Xiaomi session is no longer accepted: only a new sign-in helps.
struct SignInNeeded : Error { using Error::Error; };

std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& s);

fs::path ExeDir();
fs::path DataDir();  // %LOCALAPPDATA%\MiCam
bool ReadFileBytes(const fs::path& p, std::string& out);
bool WriteFileBytes(const fs::path& p, const std::string& data);

std::string Hex(const uint8_t* p, size_t n);
Bytes Unhex(const std::string& s);
std::string Base64(const void* p, size_t n);
Bytes Unbase64(const std::string& s);

// Encrypted for the current Windows user (DPAPI), as base64.
std::string Protect(const std::string& plain);
std::string Unprotect(const std::string& stored);

void LogInit(const fs::path& file);
void Log(const char* fmt, ...);
