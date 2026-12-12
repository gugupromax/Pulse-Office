#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace pulse::office {

enum class FirewallDirection { Inbound, Outbound };
enum class FirewallAction { Allow, Block };

struct FirewallRuleState {
    bool exists = false;
    bool enabled = false;
    FirewallAction action = FirewallAction::Allow;
};

struct FirewallRuleEntry {
    std::wstring executable;
    FirewallDirection direction = FirewallDirection::Inbound;
    FirewallRuleState state;
    HRESULT error = S_OK;
};

struct FirewallRuleIssue {
    std::wstring rule_name;
    HRESULT error = S_OK;
};

// Synchronous, read-only enumeration for a worker thread. Only rules whose
// ownership and identity are verified are returned. Entry errors describe
// unreadable states. Issues describe name collisions or invalid identities.
HRESULT ListFirewallRules(std::vector<FirewallRuleEntry>& entries, std::vector<FirewallRuleIssue>* issues = nullptr);

// Synchronous calls for a worker thread. The path must be an absolute path to
// a local .exe. A missing rule is reported as S_OK with state.exists == false.
HRESULT ReadFirewallRule(std::wstring_view executable, FirewallDirection direction, FirewallRuleState& state);

// Creates an enabled rule or changes the action of an existing rule, preserving
// its enabled state. A file must still exist to create a new rule.
HRESULT SetFirewallRule(std::wstring_view executable, FirewallDirection direction, FirewallAction action);

// An existing rule can be disabled or removed after its executable is deleted.
// Enabling a missing rule returns ERROR_NOT_FOUND. Removing one returns S_FALSE.
HRESULT SetFirewallRuleEnabled(std::wstring_view executable, FirewallDirection direction, bool enabled);
HRESULT RemoveFirewallRule(std::wstring_view executable, FirewallDirection direction);

std::wstring FirewallErrorMessage(HRESULT status);

} // namespace pulse::office
