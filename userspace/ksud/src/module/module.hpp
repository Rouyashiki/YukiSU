#pragma once

#include "module_compat.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ksud {

struct CommonScriptEnv {
    ModuleVersions versions;
    std::string runtime_mode;
    std::string path;
    bool late_load{};
    bool zygisk_enabled{};
};

// Module management
int module_install(const std::string& zip_path);
int module_uninstall(const std::string& id);
int module_undo_uninstall(const std::string& id);
int module_enable(const std::string& id);
int module_disable(const std::string& id);
int module_run_action(const std::string& id);
// Reports each module's runtime kind and load state. When the built-in YukiZygisk
// feature is on, it also force-disables the conflicting Zygisk implementations
// before the scan, so the listing can never hand out a stale enabled state.
int module_list();

// Internal functions
void init_module_dirs();
int uninstall_all_modules();
int prune_modules();
int disable_all_modules();
int handle_updated_modules();
int regenerate_preinit_rc();

// Script execution
struct ScriptWait {
    enum class Mode { NoWait, Forever, Until };

    Mode mode;
    std::chrono::steady_clock::time_point deadline{};

    static ScriptWait no_wait() { return {Mode::NoWait}; }
    static ScriptWait forever() { return {Mode::Forever}; }
    static ScriptWait until(std::chrono::steady_clock::time_point deadline) {
        return {Mode::Until, deadline};
    }
};

enum class ScriptExitPolicy { RequireSuccess, ObserveExit };
enum class ScriptContext : std::uint8_t { Module, Inherit, InheritAtScriptDir };

int run_script(const std::string& script, ScriptWait wait, const std::string& module_id = "",
               const char* extra_env_name = nullptr, const char* extra_env_value = nullptr,
               bool hot_install = false,
               ScriptExitPolicy exit_policy = ScriptExitPolicy::RequireSuccess,
               std::string* error = nullptr, ScriptContext context = ScriptContext::Module);
int exec_stage_script(const std::string& stage, ScriptWait wait, std::string* error = nullptr);
int exec_common_scripts(const std::string& stage_dir, ScriptWait wait,
                        std::string* error = nullptr);
int load_sepolicy_rule();
int load_system_prop();

// Get all managed features from active modules
// Modules declare managed features via config system (manage.<feature>=true)
// Returns: map<ModuleId, vector<ManagedFeature>>
std::map<std::string, std::vector<std::string>> get_managed_features();

// Metamodule
std::string get_metamodule_id();

// Shared script environment
CommonScriptEnv build_common_script_env();
void apply_common_script_env(const CommonScriptEnv& env, const char* module_id = nullptr,
                             bool set_magisk_compat = false);

}  // namespace ksud
