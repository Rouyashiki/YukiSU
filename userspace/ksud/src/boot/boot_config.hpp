#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ksud {

struct KsuConfigArgs {
    bool allow_shell = false;
    bool no_custom_rc = false;
    bool no_preinit = false;
    std::vector<std::string> forced_features;
    std::string blocked_modules;

    bool add_forced_feature(std::string_view input) {
        // Keep legacy feature ID 5 out of the boot override list.
        struct ForcedFeatureEntry {
            std::uint32_t id;
            std::string_view name;
        };
        constexpr std::array<ForcedFeatureEntry, 7> entries = {{
            {0, "su_compat"},
            {1, "kernel_umount"},
            {2, "sulog"},
            {3, "adb_root"},
            {4, "selinux_hide"},
            {6, "shell_su_adb_only"},
            {108, "avc_spoof"},
        }};
        const auto separator = input.find('=');
        if (separator == std::string_view::npos)
            return false;
        const auto name = input.substr(0, separator);
        auto number = input.substr(separator + 1);
        std::string_view canonical_name;
        for (const auto& entry : entries) {
            if (name == entry.name || name == std::to_string(entry.id)) {
                canonical_name = entry.name;
                break;
            }
        }
        if (canonical_name.empty() || number.empty())
            return false;
        int base = 10;
        if (number.size() > 2 && number[0] == '0' && (number[1] == 'x' || number[1] == 'X')) {
            number.remove_prefix(2);
            base = 16;
        }
        std::uint64_t value = 0;
        const auto parsed =
            std::from_chars(number.data(), number.data() + number.size(), value, base);
        if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size())
            return false;
        forced_features.push_back(std::string(canonical_name) + ":" + std::to_string(value));
        return true;
    }

    bool add_block_modules(std::string_view input) {
        const std::size_t separator_size = blocked_modules.empty() ? 0 : 1;
        if (input.empty() || input.size() > 255 ||
            blocked_modules.size() + separator_size > 255 - input.size())
            return false;
        auto remaining = input;
        while (true) {
            const auto comma = remaining.find(',');
            const auto name = remaining.substr(0, comma);
            if (name.empty() || name.size() > 64)
                return false;
            for (const char ch : name) {
                if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '_'))
                    return false;
            }
            if (comma == std::string_view::npos)
                break;
            remaining.remove_prefix(comma + 1);
        }
        if (!blocked_modules.empty())
            blocked_modules += ',';
        blocked_modules += input;
        return true;
    }

    std::string module_params() const {
        std::string result;
        if (allow_shell)
            result = "allow_shell=1";
        if (no_custom_rc)
            result += (result.empty() ? "" : " ") + std::string("norc=1");
        if (no_preinit)
            result += (result.empty() ? "" : " ") + std::string("preinit=0");
        if (!forced_features.empty()) {
            if (!result.empty())
                result += ' ';
            result += "force_feature=";
            for (const auto& entry : forced_features) {
                if (result.back() != '=')
                    result += ',';
                result += entry;
            }
        }
        if (!blocked_modules.empty()) {
            if (!result.empty())
                result += ' ';
            result += "block_modules=" + blocked_modules;
        }
        return result;
    }
};

}  // namespace ksud
