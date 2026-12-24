#include "saved_hosts.hpp"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "protocol.hpp"

namespace mirror {

namespace {

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::wstring Trim(std::wstring s) {
    auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!s.empty() && isSpace(s.front())) s.erase(s.begin());
    while (!s.empty() && isSpace(s.back())) s.pop_back();
    return s;
}

std::wstring SanitizeField(std::wstring s) {
    s = Trim(std::move(s));
    std::replace(s.begin(), s.end(), L'\t', L' ');
    std::replace(s.begin(), s.end(), L'\r', L' ');
    std::replace(s.begin(), s.end(), L'\n', L' ');
    return s;
}

} // namespace

std::wstring SavedHostsStore::GetConfigPath() {
    PWSTR appData = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::wstring(appData) + L"\\iPadMirrorClient";
        CoTaskMemFree(appData);
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\hosts.tsv";
    }
    return L"win_mirror_hosts.tsv";
}

void SavedHostsStore::Load() {
    hosts_.clear();
    lastIp_ = L"100.115.130.100";
    lastPort_ = kDefaultStreamPort;

    std::wstring path = GetConfigPath();
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) {
        // Pre-populate default Home PC entry on first launch (matches iPad app).
        hosts_.push_back(SavedHost{L"집 PC", L"100.115.130.100", kDefaultStreamPort});
        Save();
        return;
    }

    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::wstring wline = Utf8ToWide(line);
        std::wstringstream ss(wline);
        std::wstring tag;
        if (!std::getline(ss, tag, L'\t')) {
            continue;
        }
        if (tag == L"LAST") {
            std::wstring ip, portStr;
            if (std::getline(ss, ip, L'\t')) {
                ip = SanitizeField(ip);
                if (!ip.empty()) lastIp_ = ip;
            }
            if (std::getline(ss, portStr, L'\t')) {
                unsigned long p = std::wcstoul(portStr.c_str(), nullptr, 10);
                if (p > 0 && p <= 65535) lastPort_ = static_cast<uint16_t>(p);
            }
        } else if (tag == L"HOST") {
            std::wstring name, ip, portStr;
            if (!std::getline(ss, name, L'\t')) continue;
            if (!std::getline(ss, ip, L'\t')) continue;
            std::getline(ss, portStr, L'\t');

            name = SanitizeField(name);
            ip = SanitizeField(ip);
            uint16_t port = kDefaultStreamPort;
            unsigned long p = std::wcstoul(portStr.c_str(), nullptr, 10);
            if (p > 0 && p <= 65535) port = static_cast<uint16_t>(p);

            if (!name.empty() && !ip.empty()) {
                hosts_.push_back(SavedHost{name, ip, port});
            }
        }
    }

    if (hosts_.empty()) {
        hosts_.push_back(SavedHost{L"집 PC", lastIp_, lastPort_});
    }
}

void SavedHostsStore::Save() const {
    std::wstring path = GetConfigPath();
    std::ofstream ofs(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return;
    }
    ofs << "# WinMirrorClient saved hosts (UTF-8 TSV)\n";
    ofs << "LAST\t" << WideToUtf8(lastIp_) << "\t" << lastPort_ << "\n";
    for (const auto& h : hosts_) {
        ofs << "HOST\t" << WideToUtf8(SanitizeField(h.name)) << "\t"
            << WideToUtf8(SanitizeField(h.ip)) << "\t" << h.port << "\n";
    }
}

void SavedHostsStore::SetLastConnection(const std::wstring& ip, uint16_t port) {
    std::wstring cleanIp = SanitizeField(ip);
    if (!cleanIp.empty()) {
        lastIp_ = cleanIp;
    }
    if (port > 0) {
        lastPort_ = port;
    }
    Save();
}

void SavedHostsStore::AddOrUpdate(const std::wstring& name, const std::wstring& ip, uint16_t port) {
    std::wstring cleanName = SanitizeField(name);
    std::wstring cleanIp = SanitizeField(ip);
    if (cleanName.empty() || cleanIp.empty() || port == 0) {
        return;
    }
    for (auto& h : hosts_) {
        if (h.ip == cleanIp && h.port == port) {
            h.name = cleanName;
            Save();
            return;
        }
    }
    hosts_.push_back(SavedHost{cleanName, cleanIp, port});
    Save();
}

void SavedHostsStore::RemoveAt(size_t index) {
    if (index < hosts_.size()) {
        hosts_.erase(hosts_.begin() + static_cast<std::ptrdiff_t>(index));
        Save();
    }
}

} // namespace mirror
