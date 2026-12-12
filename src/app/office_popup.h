#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulse::office {

enum class PopupAction { Allow, Hide, Close };

struct PopupWindow {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring executable;
    std::wstring title;
    std::wstring class_name;
    DWORD thread_id = 0;
    uint64_t process_creation = 0;
};

struct PopupRule {
    uint32_t id = 0;
    PopupAction action = PopupAction::Allow;
    bool enabled = true;
    std::wstring executable;
    std::wstring title;
    std::wstring class_name;
};

// Queries the current user's interactive desktop. Call from a worker thread.
HRESULT ListPopupWindows(std::vector<PopupWindow>& windows);

class PopupMonitor {
public:
    // Use one monitor per profile. A monitor with automatic_actions disabled
    // can read and edit its isolated rule file without changing any windows.
    explicit PopupMonitor(std::wstring rules_path, bool automatic_actions = true);
    ~PopupMonitor();

    // Start and rule edits access the profile directory. Call them off the UI thread.
    HRESULT Start();
    void Stop();
    std::vector<PopupRule> Rules() const;
    HRESULT AddRule(const PopupWindow& window, PopupAction action, uint32_t& id);
    HRESULT SetRuleEnabled(uint32_t id, bool enabled);
    HRESULT RemoveRule(uint32_t id);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace pulse::office
