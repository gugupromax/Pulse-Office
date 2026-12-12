#include "office_firewall.h"

#include <bcrypt.h>
#include <netfw.h>
#include <oleauto.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <utility>

namespace pulse::office {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::wstring_view kRuleGroup = L"Pulse Office";
constexpr std::wstring_view kRuleDescription = L"Pulse Office {CBF786CF-ED1A-41C9-AC92-95F2EFF5AE7B}";
constexpr std::wstring_view kInboundNamePrefix = L"Pulse Office Inbound ";
constexpr std::wstring_view kOutboundNamePrefix = L"Pulse Office Outbound ";
constexpr size_t kDigestBytes = 32;
constexpr auto kRuleConflict = HRESULT_FROM_WIN32(ERROR_DUP_NAME);
constexpr long kProfiles = NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;

std::mutex rule_mutex;

struct ComScope {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() { if (SUCCEEDED(result)) CoUninitialize(); }
};

struct Bstr {
    Bstr() = default;
    explicit Bstr(std::wstring_view value)
        : value(SysAllocStringLen(value.data(), static_cast<UINT>(value.size()))) {}
    ~Bstr() { SysFreeString(value); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;

    std::wstring_view View() const {
        return value ? std::wstring_view(value, SysStringLen(value)) : std::wstring_view();
    }

    BSTR value = nullptr;
};

struct VariantScope {
    VARIANT value{};
    ~VariantScope() { VariantClear(&value); }
};

int CompareOrdinalIgnoreCase(std::wstring_view first, std::wstring_view second) {
    if (first.empty()) return second.empty() ? CSTR_EQUAL : CSTR_LESS_THAN;
    if (second.empty()) return CSTR_GREATER_THAN;
    return CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
                                second.data(), static_cast<int>(second.size()), TRUE);
}

bool EqualsPath(std::wstring_view first, std::wstring_view second) {
    return CompareOrdinalIgnoreCase(first, second) == CSTR_EQUAL;
}

HRESULT NormalizeExecutable(std::wstring_view input, std::wstring& path) {
    if (input.starts_with(L"\\\\?\\")) input.remove_prefix(4);
    if (input.size() < 7 || input.size() >= 32767 ||
        !((input[0] >= L'A' && input[0] <= L'Z') || (input[0] >= L'a' && input[0] <= L'z')) ||
        input[1] != L':' || (input[2] != L'\\' && input[2] != L'/') ||
        input.find_first_of(L"<>:\"|?*", 2) != std::wstring_view::npos) return E_INVALIDARG;
    for (wchar_t ch : input) {
        if (ch < 32) return E_INVALIDARG;
    }

    const std::wstring source(input);
    const DWORD needed = GetFullPathNameW(source.c_str(), 0, nullptr, nullptr);
    if (!needed) return HRESULT_FROM_WIN32(GetLastError());
    path.resize(needed);
    const DWORD written = GetFullPathNameW(source.c_str(), needed, path.data(), nullptr);
    if (!written) return HRESULT_FROM_WIN32(GetLastError());
    if (written >= needed) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    path.resize(written);
    if (path.size() < 7 || !EqualsPath(std::wstring_view(path).substr(path.size() - 4), L".exe"))
        return E_INVALIDARG;
    return S_OK;
}

HRESULT RuleName(const std::wstring& path, NET_FW_RULE_DIRECTION direction, std::wstring& name) {
    const int path_length = static_cast<int>(path.size());
    const int size = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, path.data(), path_length,
                                   nullptr, 0, nullptr, nullptr, 0);
    if (!size) return HRESULT_FROM_WIN32(GetLastError());
    std::wstring key(size, L'\0');
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, path.data(), path_length,
                       key.data(), size, nullptr, nullptr, 0)) return HRESULT_FROM_WIN32(GetLastError());

    struct HashScope {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        ~HashScope() {
            if (hash) BCryptDestroyHash(hash);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } hash;
    NTSTATUS result = BCryptOpenAlgorithmProvider(&hash.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (BCRYPT_SUCCESS(result)) result = BCryptCreateHash(hash.algorithm, &hash.hash, nullptr, 0, nullptr, 0, 0);
    if (BCRYPT_SUCCESS(result)) result = BCryptHashData(hash.hash, reinterpret_cast<PUCHAR>(key.data()),
                                                        static_cast<ULONG>(key.size() * sizeof(wchar_t)), 0);
    std::array<UCHAR, kDigestBytes> digest{};
    if (BCRYPT_SUCCESS(result)) result = BCryptFinishHash(hash.hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    if (!BCRYPT_SUCCESS(result)) return HRESULT_FROM_NT(result);

    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    name = direction == NET_FW_RULE_DIR_IN ? kInboundNamePrefix : kOutboundNamePrefix;
    for (UCHAR byte : digest) {
        name += hex[byte >> 4];
        name += hex[byte & 0x0f];
    }
    return S_OK;
}

HRESULT ReadIdentity(INetFwRule& rule, std::wstring& path, NET_FW_RULE_DIRECTION& direction) {
    Bstr group;
    HRESULT result = rule.get_Grouping(&group.value);
    if (FAILED(result)) return result;
    if (group.View() != kRuleGroup) return kRuleConflict;

    Bstr description;
    result = rule.get_Description(&description.value);
    if (FAILED(result)) return result;
    if (description.View() != kRuleDescription) return kRuleConflict;

    result = rule.get_Direction(&direction);
    if (FAILED(result)) return result;
    if (direction != NET_FW_RULE_DIR_IN && direction != NET_FW_RULE_DIR_OUT) return kRuleConflict;

    Bstr application;
    result = rule.get_ApplicationName(&application.value);
    if (FAILED(result)) return result;
    if (FAILED(NormalizeExecutable(application.View(), path))) return kRuleConflict;
    return S_OK;
}

HRESULT VerifyRule(INetFwRule& rule, const std::wstring& expected_path, NET_FW_RULE_DIRECTION expected_direction) {
    std::wstring path;
    NET_FW_RULE_DIRECTION direction{};
    const HRESULT result = ReadIdentity(rule, path, direction);
    if (FAILED(result)) return result;
    return direction == expected_direction && EqualsPath(path, expected_path) ? S_OK : kRuleConflict;
}

template <typename Visit>
HRESULT VisitRules(INetFwRules& rules, Visit visit) {
    ComPtr<IUnknown> unknown;
    HRESULT result = rules.get__NewEnum(&unknown);
    if (FAILED(result)) return result;
    if (!unknown) return E_UNEXPECTED;
    ComPtr<IEnumVARIANT> enumerator;
    result = unknown.As(&enumerator);
    if (FAILED(result)) return result;

    for (;;) {
        VariantScope variant;
        result = enumerator->Next(1, &variant.value, nullptr);
        if (result == S_FALSE) return S_OK;
        if (FAILED(result)) return result;
        IUnknown* item = nullptr;
        if (V_VT(&variant.value) == VT_DISPATCH) item = V_DISPATCH(&variant.value);
        if (V_VT(&variant.value) == VT_UNKNOWN) item = V_UNKNOWN(&variant.value);
        if (!item) return E_UNEXPECTED;

        ComPtr<INetFwRule> rule;
        result = item->QueryInterface(IID_PPV_ARGS(&rule));
        if (FAILED(result)) return result;
        Bstr rule_name;
        result = rule->get_Name(&rule_name.value);
        if (FAILED(result)) return result;
        result = visit(rule, rule_name.View());
        if (FAILED(result)) return result;
    }
}

HRESULT FindRule(INetFwRules& rules, std::wstring_view name, const std::wstring& path,
                 NET_FW_RULE_DIRECTION direction, ComPtr<INetFwRule>& match) {
    // Remove is name-based, so a duplicate name makes a rule unsafe to edit.
    return VisitRules(rules, [&](ComPtr<INetFwRule>& rule, std::wstring_view rule_name) {
        if (!EqualsPath(rule_name, name)) return S_OK;
        if (match) return kRuleConflict;
        const HRESULT result = VerifyRule(*rule.Get(), path, direction);
        if (FAILED(result)) return result;
        match = std::move(rule);
        return S_OK;
    });
}

HRESULT ReadRuleState(INetFwRule& rule, FirewallRuleState& state) {
    VARIANT_BOOL enabled = VARIANT_FALSE;
    HRESULT result = rule.get_Enabled(&enabled);
    if (FAILED(result)) return result;
    NET_FW_ACTION action{};
    result = rule.get_Action(&action);
    if (FAILED(result)) return result;
    if (action != NET_FW_ACTION_ALLOW && action != NET_FW_ACTION_BLOCK) return E_UNEXPECTED;
    state = {true, enabled == VARIANT_TRUE, action == NET_FW_ACTION_ALLOW ? FirewallAction::Allow : FirewallAction::Block};
    return S_OK;
}

bool IsManagedRuleName(std::wstring_view name) {
    const auto matches = [&](std::wstring_view prefix) {
        if (name.size() != prefix.size() + kDigestBytes * 2 || !EqualsPath(name.substr(0, prefix.size()), prefix))
            return false;
        return std::all_of(name.begin() + prefix.size(), name.end(), [](wchar_t digit) {
            return (digit >= L'0' && digit <= L'9') || (digit >= L'A' && digit <= L'F') ||
                (digit >= L'a' && digit <= L'f');
        });
    };
    return matches(kInboundNamePrefix) || matches(kOutboundNamePrefix);
}

HRESULT ReadListEntry(INetFwRule& rule, std::wstring_view name, FirewallRuleEntry& entry) {
    NET_FW_RULE_DIRECTION direction{};
    HRESULT result = ReadIdentity(rule, entry.executable, direction);
    if (FAILED(result)) return result;
    std::wstring expected_name;
    result = RuleName(entry.executable, direction, expected_name);
    if (FAILED(result)) return result;
    if (!EqualsPath(expected_name, name)) return kRuleConflict;

    entry.direction = direction == NET_FW_RULE_DIR_IN ? FirewallDirection::Inbound : FirewallDirection::Outbound;
    entry.state.exists = true;
    entry.error = ReadRuleState(rule, entry.state);
    return S_OK;
}

HRESULT ListOwnedRules(INetFwRules& rules, std::vector<FirewallRuleEntry>& entries,
                       std::vector<FirewallRuleIssue>* issues) {
    struct Candidate {
        FirewallRuleEntry entry;
        HRESULT identity_error = S_OK;
    };
    const auto name_less = [](const std::wstring& a, const std::wstring& b) {
        return CompareOrdinalIgnoreCase(a, b) == CSTR_LESS_THAN;
    };
    std::map<std::wstring, Candidate, decltype(name_less)> candidates;
    const HRESULT result = VisitRules(rules, [&](ComPtr<INetFwRule>& rule, std::wstring_view name) {
        if (!IsManagedRuleName(name)) return S_OK;
        const auto [candidate, inserted] = candidates.try_emplace(std::wstring(name));
        candidate->second.identity_error = inserted ? ReadListEntry(*rule.Get(), name, candidate->second.entry)
                                                   : kRuleConflict;
        return S_OK;
    });
    if (FAILED(result)) return result;

    for (auto& [name, candidate] : candidates) {
        if (SUCCEEDED(candidate.identity_error)) entries.push_back(std::move(candidate.entry));
        else if (issues) issues->push_back({name, candidate.identity_error});
    }
    std::sort(entries.begin(), entries.end(), [](const FirewallRuleEntry& a, const FirewallRuleEntry& b) {
        const auto ordering = CompareOrdinalIgnoreCase(a.executable, b.executable);
        return ordering == CSTR_EQUAL ? a.direction < b.direction : ordering == CSTR_LESS_THAN;
    });
    return S_OK;
}

HRESULT OpenRules(const ComScope& com, ComPtr<INetFwPolicy2>& policy, ComPtr<INetFwRules>& rules) {
    if (FAILED(com.result)) return com.result;
    HRESULT result = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy));
    if (FAILED(result)) return result;
    result = policy->get_Rules(&rules);
    if (FAILED(result)) return result;
    return rules ? S_OK : E_UNEXPECTED;
}

struct FirewallRule {
    ComScope com;
    ComPtr<INetFwPolicy2> policy;
    ComPtr<INetFwRules> rules;
    ComPtr<INetFwRule> found;
    std::wstring path;
    std::wstring name;
    NET_FW_RULE_DIRECTION direction{};

    HRESULT Load(std::wstring_view executable, FirewallDirection requested) {
        if (requested != FirewallDirection::Inbound && requested != FirewallDirection::Outbound) return E_INVALIDARG;
        direction = requested == FirewallDirection::Inbound ? NET_FW_RULE_DIR_IN : NET_FW_RULE_DIR_OUT;
        HRESULT result = NormalizeExecutable(executable, path);
        if (FAILED(result)) return result;
        result = RuleName(path, direction, name);
        if (FAILED(result)) return result;
        result = OpenRules(com, policy, rules);
        if (FAILED(result)) return result;
        return FindRule(*rules.Get(), name, path, direction, found);
    }

    HRESULT Create(NET_FW_ACTION action) const {
        const std::wstring long_path = L"\\\\?\\" + path;
        const DWORD attributes = GetFileAttributesW(long_path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);

        const Bstr application(path);
        const Bstr rule_name(name);
        const Bstr group(kRuleGroup);
        const Bstr description(kRuleDescription);
        if (!application.value || !rule_name.value || !group.value || !description.value) return E_OUTOFMEMORY;

        ComPtr<INetFwRule> rule;
        HRESULT result = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
        if (FAILED(result)) return result;
        result = rule->put_Name(rule_name.value);
        if (SUCCEEDED(result)) result = rule->put_Description(description.value);
        if (SUCCEEDED(result)) result = rule->put_Grouping(group.value);
        if (SUCCEEDED(result)) result = rule->put_ApplicationName(application.value);
        if (SUCCEEDED(result)) result = rule->put_Protocol(NET_FW_IP_PROTOCOL_ANY);
        if (SUCCEEDED(result)) result = rule->put_Direction(direction);
        if (SUCCEEDED(result)) result = rule->put_Profiles(kProfiles);
        if (SUCCEEDED(result)) result = rule->put_Action(action);
        if (SUCCEEDED(result)) result = rule->put_Enabled(VARIANT_TRUE);
        if (FAILED(result)) return result;
        return rules->Add(rule.Get());
    }
};

} // namespace

HRESULT ListFirewallRules(std::vector<FirewallRuleEntry>& entries, std::vector<FirewallRuleIssue>* issues) {
    const std::lock_guard lock(rule_mutex);
    entries.clear();
    if (issues) issues->clear();
    const ComScope com;
    ComPtr<INetFwPolicy2> policy;
    ComPtr<INetFwRules> rules;
    const HRESULT result = OpenRules(com, policy, rules);
    if (FAILED(result)) return result;
    return ListOwnedRules(*rules.Get(), entries, issues);
}

HRESULT ReadFirewallRule(std::wstring_view executable, FirewallDirection direction, FirewallRuleState& state) {
    const std::lock_guard lock(rule_mutex);
    state = {};
    FirewallRule rule;
    const HRESULT result = rule.Load(executable, direction);
    if (FAILED(result) || !rule.found) return result;
    return ReadRuleState(*rule.found.Get(), state);
}

HRESULT SetFirewallRule(std::wstring_view executable, FirewallDirection direction, FirewallAction action) {
    if (action != FirewallAction::Allow && action != FirewallAction::Block) return E_INVALIDARG;
    const std::lock_guard lock(rule_mutex);
    FirewallRule rule;
    const HRESULT result = rule.Load(executable, direction);
    if (FAILED(result)) return result;
    const auto native_action = action == FirewallAction::Allow ? NET_FW_ACTION_ALLOW : NET_FW_ACTION_BLOCK;
    return rule.found ? rule.found->put_Action(native_action) : rule.Create(native_action);
}

HRESULT SetFirewallRuleEnabled(std::wstring_view executable, FirewallDirection direction, bool enabled) {
    const std::lock_guard lock(rule_mutex);
    FirewallRule rule;
    const HRESULT result = rule.Load(executable, direction);
    if (FAILED(result)) return result;
    if (!rule.found) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    return rule.found->put_Enabled(enabled ? VARIANT_TRUE : VARIANT_FALSE);
}

HRESULT RemoveFirewallRule(std::wstring_view executable, FirewallDirection direction) {
    const std::lock_guard lock(rule_mutex);
    FirewallRule rule;
    const HRESULT result = rule.Load(executable, direction);
    if (FAILED(result)) return result;
    if (!rule.found) return S_FALSE;
    const Bstr name(rule.name);
    if (!name.value) return E_OUTOFMEMORY;
    return rule.rules->Remove(name.value);
}

std::wstring FirewallErrorMessage(HRESULT status) {
    if (SUCCEEDED(status)) return {};
    const DWORD code = HRESULT_FACILITY(status) == FACILITY_WIN32 ? HRESULT_CODE(status) : static_cast<DWORD>(status);
    wchar_t buffer[1024]{};
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                       code, 0, buffer, ARRAYSIZE(buffer), nullptr);
    if (!length) {
        swprintf_s(buffer, L"HRESULT 0x%08lX", static_cast<unsigned long>(status));
        return buffer;
    }
    std::wstring message(buffer, length);
    const size_t last = message.find_last_not_of(L"\r\n \t");
    if (last != std::wstring::npos) message.resize(last + 1);
    return message;
}

} // namespace pulse::office
