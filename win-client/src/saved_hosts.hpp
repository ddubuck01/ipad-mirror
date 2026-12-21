#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mirror {

struct SavedHost {
    std::wstring name;
    std::wstring ip;
    uint16_t port = 9876;
};

class SavedHostsStore {
public:
    void Load();
    void Save() const;

    const std::vector<SavedHost>& Hosts() const { return hosts_; }
    const std::wstring& LastIp() const { return lastIp_; }
    uint16_t LastPort() const { return lastPort_; }

    void SetLastConnection(const std::wstring& ip, uint16_t port);
    void AddOrUpdate(const std::wstring& name, const std::wstring& ip, uint16_t port);
    void RemoveAt(size_t index);

private:
    static std::wstring GetConfigPath();

    std::vector<SavedHost> hosts_;
    std::wstring lastIp_ = L"100.115.130.100";
    uint16_t lastPort_ = 9876;
};

} // namespace mirror
