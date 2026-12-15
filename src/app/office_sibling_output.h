#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pulse::extensions::transfer_plan { struct ObjectIdentity; }

namespace pulse::office {
struct SiblingOutputResult {
    std::wstring output_path;
    unsigned long error = 0;
    unsigned long cleanup_error = 0;
};
// Writes through an exclusive temporary sibling and publishes without replacing.
SiblingOutputResult PublishSiblingOutput(std::wstring_view source_path, std::wstring_view output_name,
                                         std::span<const uint8_t> contents, const std::atomic_bool* cancel,
                                         const extensions::transfer_plan::ObjectIdentity* expected_parent = nullptr);
}
