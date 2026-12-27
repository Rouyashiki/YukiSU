#include "../src/cli_args.hpp"
#include "../src/core/json.hpp"
#include "../src/core/ksucalls.hpp"
#include "../src/defs.hpp"
#include "../src/module/metamodule.hpp"
#include "../src/module/module.cpp"
#include "../src/module/module.hpp"
#include "../src/module/module_config.hpp"
#include "../src/utils.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
namespace {
bool fail_fork = false;
bool fail_rename = false;
bool fail_props = false;
bool yz_feature_on = false;
int forks = 0;
int renames = 0;
int prop_writes = 0;
int builtin_mounts = 0;
int builtin_uninstall_result = 0;
std::vector<std::string> builtin_uninstalls;
pid_t caller_group;

void put(const fs::path& path, const std::string& contents = "") {
    fs::create_directories(path.parent_path());
    std::ofstream output(path);
    assert(output << contents);
}

std::vector<std::string> launched() {
    std::vector<std::string> result;
    std::ifstream input("/launched");
    for (std::string line; std::getline(input, line);)
        result.push_back(line);
    return result;
}

void reset_modules() {
    fs::remove_all("/data");
    fs::create_directories(ksud::MODULE_DIR);
    fs::create_directories(ksud::MODULE_UPDATE_DIR);
    put("/launched");
    fail_fork = fail_rename = fail_props = false;
    yz_feature_on = false;
    forks = renames = prop_writes = 0;
    builtin_uninstall_result = 0;
    builtin_uninstalls.clear();
}
}  // namespace

namespace ksud {
void log_i(const char*, ...) {}
void log_w(const char*, ...) {}
void log_e(const char*, ...) {}
ModuleVersions module_script_versions() {
    return {};
}
void apply_module_version_env(const ModuleVersions&) {}
const char* runtime_mode() {
    return "LKM";
}
bool is_late_load() {
    return true;
}
std::pair<uint64_t, bool> get_feature(uint32_t) {
    return {0, true};
}
int set_init_pgrp() {
    return -1;
}
uint32_t get_flags() {
    return 0;
}
bool lsetfilecon(const std::filesystem::path&, const std::string&) {
    return true;
}
bool yz_feature_enabled() {
    return yz_feature_on;
}
bool yz_is_zygisk_module(const std::string&) {
    return false;
}
bool yz_has_native_modules(const std::string&) {
    return false;
}
bool yukizygisk_early_load_enabled() {
    return false;
}
void clear_yukizygisk_early_snapshot() {}
int refresh_yukizygisk_early_snapshot() {
    return 0;
}
bool plugin_config_key_is_valid(const std::string&) {
    std::abort();
}
namespace preinit {
std::filesystem::path storage_dir() {
    return PREINIT_DIR_DEFAULT;
}
const char* file_context(const std::filesystem::path&) {
    return "u:object_r:metadata_file:s0";
}
int sync(const std::filesystem::path&, const std::vector<std::filesystem::path>&,
         const std::map<std::string, std::filesystem::path>&, bool) {
    return 0;
}
std::map<std::string, std::string> module_states() {
    return {};
}
}  // namespace preinit
}  // namespace ksud

namespace kagami {
int embedded_command(const std::vector<std::string>& args) {
    assert(args.size() == 3 && args[0] == "module" && args[1] == "metauninstall");
    builtin_uninstalls.push_back(args[2]);
    return builtin_uninstall_result;
}
int embedded_mount() {
    ++builtin_mounts;
    return 0;
}
void embedded_mount_skipped(const std::string&) {}
bool validate_config_patch(const json::Value&, std::string&) {
    std::abort();
}
}  // namespace kagami

extern "C" pid_t __real_fork();
extern "C" pid_t __wrap_fork() {
    ++forks;
    if (fail_fork) {
        errno = EAGAIN;
        return -1;
    }
    return __real_fork();
}
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* from, const char* to) {
    ++renames;
    if (fail_rename) {
        errno = EIO;
        return -1;
    }
    return __real_rename(from, to);
}
extern "C" dirent* __real_readdir(DIR*);
extern "C" dirent* __wrap_readdir(DIR* dir) {
    auto* entry = __real_readdir(dir);
    if (entry)
        entry->d_type = DT_UNKNOWN;
    return entry;
}
extern "C" int __wrap_execl(const char*, const char* argv0, ...) {
    va_list args;
    va_start(args, argv0);
    const fs::path script = va_arg(args, const char*);
    va_end(args);
    if (script.filename() == "metauninstall.sh" || script.filename() == "metamount.sh") {
        assert(getpgrp() == caller_group);
        assert(std::string(getenv("MAGISK_VER")) == "inherited");
        const auto expected_cwd =
            script.filename() == "metauninstall.sh" ? script.parent_path() : fs::path("/caller");
        assert(fs::current_path() == expected_cwd);
        if (script.filename() == "metauninstall.sh")
            assert(std::string(getenv("MODULE_ID")) == "removed-module");
    }
    if (script.string() == std::string(ksud::MODULE_DIR) + "a/service.sh") {
        assert(getenv("KSU_MODULE") == nullptr);
    } else if (script.string() == std::string(ksud::MODULE_DIR) + "zygisknextsu/service.sh") {
        assert(std::string(getenv("KSU_MODULE")) == "zygisknextsu");
    }
    std::ofstream output("/launched", std::ios::app);
    assert(output << script.string() << '\n');
    output.close();
    _exit(0);
}
extern "C" int resetprop_main(int argc, char** argv) {
    assert(argc == 5 && std::string(argv[1]) == "-n" && std::string(argv[2]) == "--");
    ++prop_writes;
    return fail_props ? 1 : 0;
}

void check_metamodule_paths() {
    using namespace ksud;
    reset_modules();
    const fs::path external = "/data/adb/custom/meta";
    for (const char* script : {"service.sh", "metamount.sh", "metauninstall.sh"})
        put(external / script);
    put(fs::path(MODULE_DIR) / "meta/service.sh");
    fs::create_directory_symlink(external, fs::path(MODULE_DIR) / "alias");
    fs::create_directory_symlink("custom/meta", "/data/adb/metamodule");
    assert(get_metamodule_path() == external && get_metamodule_id() == "meta");
    assert(metamodule_exec_stage_script("service", ScriptWait::forever()) == 0);
    assert(exec_stage_script("service", ScriptWait::forever()) == 0);
    assert((launched() == std::vector<std::string>{(external / "service.sh").string(),
                                                   std::string(MODULE_DIR) + "meta/service.sh"}));
    fs::create_directory("/caller");
    fs::current_path("/caller");
    setenv("MAGISK_VER", "inherited", 1);
    caller_group = getpgrp();
    assert(metamodule_exec_mount_script() == 0 && builtin_mounts == 0);
    assert(metamodule_exec_uninstall_script("removed-module") == 0);
    assert(builtin_uninstalls.empty());
    assert(launched().size() == 4);
    fs::current_path("/");

    fs::remove("/data/adb/metamodule");
    fs::remove_all(fs::path(MODULE_DIR) / "meta");
    put(external / "module.prop", "id=meta\nmetamodule=1\n");
    assert(get_metamodule_path() == std::string(MODULE_DIR) + "alias");
}

void check_install_wrappers() {
    using namespace ksud;
    reset_modules();
    bool custom = true;
    const std::string builtin = "install_module kagami\nexit $?\n";
    assert(build_install_wrapper_script(false, custom).find(builtin) != std::string::npos);
    assert(!custom);
    assert(build_install_wrapper_script(true, custom).find(builtin) == std::string::npos);
    assert(!custom);

    const auto meta = fs::path(MODULE_DIR) / "meta";
    put(meta / "module.prop", "id=meta\nmetamodule=1\n");
    put(meta / "metamount.sh");
    assert(build_install_wrapper_script(false, custom).find(builtin) == std::string::npos);
    assert(!custom);

    put(meta / "metainstall.sh");
    const auto external = ". " + (meta / "metainstall.sh").string() + "\n";
    const auto script = build_install_wrapper_script(false, custom);
    assert(custom && script.find(external) != std::string::npos);
    assert(script.find(builtin) == std::string::npos);
    assert(build_install_wrapper_script(true, custom).find(external) == std::string::npos);
    assert(!custom);

    put(meta / "disable");
    assert(build_install_wrapper_script(false, custom).find(builtin) != std::string::npos);
    assert(!custom);
    fs::remove(meta / "disable");
    fs::remove(meta / "metainstall.sh");
    fs::remove(meta / "metamount.sh");
    assert(build_install_wrapper_script(false, custom).find(builtin) != std::string::npos);
    assert(!custom);
}

void check_uninstall_hooks() {
    using namespace ksud;
    reset_modules();
    assert(metamodule_exec_uninstall_script("removed-module") == 0);
    assert((builtin_uninstalls == std::vector<std::string>{"removed-module"}));
    builtin_uninstall_result = 7;
    assert(metamodule_exec_uninstall_script("removed-module") == 7);
    builtin_uninstall_result = 0;
    builtin_uninstalls.clear();

    const auto meta = fs::path(MODULE_DIR) / "meta";
    put(meta / "module.prop", "id=meta\nmetamodule=1\n");
    put(meta / "metamount.sh");
    assert(metamodule_exec_uninstall_script("removed-module") == 0);
    assert(builtin_uninstalls.empty());
    put(meta / "metauninstall.sh");
    assert(metamodule_exec_uninstall_script("removed-module") == 0);
    assert(builtin_uninstalls.empty());
    put(meta / "disable");
    assert(metamodule_exec_uninstall_script("removed-module") == 0);
    assert(builtin_uninstalls.size() == 1);

    reset_modules();
    put(fs::path(MODULE_DIR) / "removed-module/remove");
    assert(prune_modules() == 0);
    assert((builtin_uninstalls == std::vector<std::string>{"removed-module"}));
    assert(!fs::exists(fs::path(MODULE_DIR) / "removed-module"));
}

void check_batch_errors() {
    using namespace ksud;
    reset_modules();
    for (const char* name : {"alpha", "beta"}) {
        put(fs::path(MODULE_DIR) / name / "service.sh");
        put(fs::path(MODULE_DIR) / name / "system.prop", "example=1\n");
        put(fs::path(MODULE_UPDATE_DIR) / name / "updated");
        const auto common = fs::path("/data/adb/service.d") / name;
        put(common);
        assert(chmod(common.c_str(), 0755) == 0);
    }
    fail_fork = true;
    std::string error;
    assert(exec_stage_script("service", ScriptWait::forever(), &error) != 0);
    assert(forks == 1 && !error.empty());
    forks = 0;
    error.clear();
    assert(exec_common_scripts("service.d", ScriptWait::forever(), &error) != 0);
    assert(forks == 1 && !error.empty());
    fail_fork = false;
    put("/outside-props/system.prop", "linked=1\n");
    fs::create_directory_symlink("/outside-props", fs::path(MODULE_DIR) / "linked");
    assert(load_system_prop() == 0 && prop_writes == 3);
    prop_writes = 0;
    fail_props = true;
    assert(load_system_prop() != 0 && prop_writes == 1);
    fail_rename = true;
    assert(handle_updated_modules() != 0 && renames == 1);
    assert(fs::exists(fs::path(MODULE_UPDATE_DIR) / "alpha/updated"));
    assert(fs::exists(fs::path(MODULE_UPDATE_DIR) / "beta/updated"));
    fail_rename = false;
    assert(handle_updated_modules() == 0);

    reset_modules();
    put("/outside-updated/updated");
    fs::create_directory_symlink("/outside-updated", fs::path(MODULE_UPDATE_DIR) / "linked");
    assert(handle_updated_modules() == 0);
    assert(fs::is_symlink(fs::path(MODULE_DIR) / "linked"));
    assert(fs::exists(fs::path(MODULE_DIR) / "linked/updated"));
}

void check_prune_errors() {
    using namespace ksud;
    reset_modules();
    for (const char* name : {"alpha", "beta", "gamma"}) {
        put(fs::path(MODULE_DIR) / name / REMOVE_FILE_NAME);
        assert(chmod((fs::path(MODULE_DIR) / name).c_str(), 0777) == 0);
    }
    std::vector<fs::path> order;
    for (const auto& entry : fs::directory_iterator(MODULE_DIR))
        order.push_back(entry.path());
    const auto config = fs::path(MODULE_CONFIG_DIR) / order[0].filename();
    put(config / "blocked");
    assert(chmod(config.c_str(), 0555) == 0);
    assert(chmod(MODULE_CONFIG_DIR, 0777) == 0);
    assert(chmod(MODULE_DIR, 0777) == 0);
    assert(chmod(order[1].c_str(), 0555) == 0);
    assert(seteuid(1000) == 0);
    assert(prune_modules() == 0);
    assert(seteuid(0) == 0);
    assert(fs::exists(config) && !fs::exists(order[0]));
    assert(fs::exists(order[1]) && !fs::exists(order[2]));

    reset_modules();
    put("/outside-pruned/remove");
    put("/outside-pruned/keep");
    fs::create_directory_symlink("/outside-pruned", fs::path(MODULE_DIR) / "linked");
    assert(prune_modules() == 0);
    assert(!fs::is_symlink(fs::path(MODULE_DIR) / "linked"));
    assert(fs::exists("/outside-pruned/keep"));
}

void check_temp_configs() {
    reset_modules();
    const auto regular = fs::path(ksud::MODULE_CONFIG_DIR) / "regular";
    const fs::path linked = "/outside-config";
    for (const auto& dir : {regular, linked}) {
        put(dir / ksud::TEMP_CONFIG_NAME);
        put(dir / "keep");
    }
    fs::create_directory_symlink(linked, fs::path(ksud::MODULE_CONFIG_DIR) / "linked");
    ksud::clear_all_temp_configs();
    for (const auto& dir : {regular, linked}) {
        assert(!fs::exists(dir / ksud::TEMP_CONFIG_NAME));
        assert(fs::exists(dir / "keep"));
    }
}

namespace {
int run_module_config_cli(const char* module_id, const std::vector<std::string>& subargs) {
    setenv("KSU_MODULE", module_id, 1);
    std::vector<std::string> argv = {"module", "config"};
    argv.insert(argv.end(), subargs.begin(), subargs.end());
    ksud::CliArguments cli;
    assert(ksud::parse_cli(argv, cli) == -1);
    const int rc = ksud::module_config_handle(cli);
    unsetenv("KSU_MODULE");
    return rc;
}

std::pair<std::string, std::string> capture_module_list(int expected_status = 0) {
    fflush(stdout);
    fflush(stderr);
    const fs::path out_file = "/tmp_stdout";
    const fs::path err_file = "/tmp_stderr";
    const int out_fd = open(out_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const int err_fd = open(err_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(out_fd >= 0 && err_fd >= 0);

    const int saved_out = dup(STDOUT_FILENO);
    const int saved_err = dup(STDERR_FILENO);
    assert(saved_out >= 0 && saved_err >= 0);
    assert(dup2(out_fd, STDOUT_FILENO) == STDOUT_FILENO);
    assert(dup2(err_fd, STDERR_FILENO) == STDERR_FILENO);
    close(out_fd);
    close(err_fd);

    const int rc = ksud::module_list();
    fflush(stdout);
    fflush(stderr);

    assert(dup2(saved_out, STDOUT_FILENO) == STDOUT_FILENO);
    assert(dup2(saved_err, STDERR_FILENO) == STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    assert(rc == expected_status);

    const auto out = ksud::read_file(out_file.string());
    const auto err = ksud::read_file(err_file.string());
    fs::remove(out_file);
    fs::remove(err_file);
    assert(out && err);
    return {*out, *err};
}
}  // namespace

void check_module_list_errors() {
    using namespace ksud;
    reset_modules();
    fs::remove_all(MODULE_UPDATE_DIR);
    assert(capture_module_list().first == "[\n]\n");
    put(fs::path(MODULE_DIR) / "installed/module.prop", "id=installed\n");
    put(fs::path(MODULE_UPDATE_DIR).parent_path());
    assert(capture_module_list(1).first.empty());
    fs::remove(fs::path(MODULE_UPDATE_DIR).parent_path());
    fs::create_directories(fs::path(MODULE_DIR) / "unreadable/module.prop");
    assert(capture_module_list(1).first.empty());
}

void check_module_list_configs() {
    using namespace ksud;
    reset_modules();

    const fs::path mod_dir = fs::path(MODULE_DIR) / "zygisknextsu";
    const std::string static_prop = "id=zygisknextsu\n"
                                    "name=ZNNext\n"
                                    "version=v2.22.2.2\n"
                                    "versionCode=502\n"
                                    "author=VeryBaaad\n"
                                    "description=Standalone Zygisk Next module loader.\n";
    put(mod_dir / "module.prop", static_prop);

    // 1. Without config overrides, static description from module.prop is returned.
    auto [json, err] = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"Standalone Zygisk Next module loader.\"") !=
           std::string::npos);

    // 2. Persist override replaces description in module list without mutating module.prop.
    assert(run_module_config_cli("zygisknextsu",
                                 {"set", "override.description", "[PERSIST] Custom desc"}) == 0);
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"[PERSIST] Custom desc\"") != std::string::npos);
    assert(read_file((mod_dir / "module.prop").string()) == static_prop);

    // 3. Temp override takes priority over persist override (including emojis & quotes).
    assert(run_module_config_cli("zygisknextsu",
                                 {"set", "override.description",
                                  "[✅init, \"5\" modules] Dynamic\nline2", "--temp"}) == 0);
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"[✅init, \\\"5\\\" modules] Dynamic\\nline2\"") !=
           std::string::npos);
    assert(read_file((mod_dir / "module.prop").string()) == static_prop);

    // 4. Deleting temp override falls back to persist override.
    assert(run_module_config_cli("zygisknextsu", {"delete", "override.description", "--temp"}) ==
           0);
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"[PERSIST] Custom desc\"") != std::string::npos);

    // 5. Deleting persist override restores module.prop static description.
    assert(run_module_config_cli("zygisknextsu", {"delete", "override.description"}) == 0);
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"Standalone Zygisk Next module loader.\"") !=
           std::string::npos);

    // 6. Post-fs-data clear_all_temp_configs clears temp overrides while keeping persist configs.
    assert(run_module_config_cli("zygisknextsu", {"set", "override.description",
                                                  "[TEMP] Boot state", "--temp"}) == 0);
    assert(run_module_config_cli("zygisknextsu", {"set", "manage.su_compat", "true"}) == 0);
    assert(run_module_config_cli("zygisknextsu", {"set", "manage.kernel_umount", "false"}) == 0);
    assert(run_module_config_cli("zygisknextsu", {"set", "manage.non_bool", "yes"}) == 0);
    assert(run_module_config_cli("zygisknextsu", {"set", "manage.extra", "1", "--temp"}) == 0);
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"[TEMP] Boot state\"") != std::string::npos);
    assert(json.find("\"managedFeatures\": \"extra,su_compat\"") != std::string::npos);

    clear_all_temp_configs();
    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("\"description\": \"Standalone Zygisk Next module loader.\"") !=
           std::string::npos);
    assert(json.find("\"managedFeatures\": \"su_compat\"") != std::string::npos);
    assert((get_managed_features() ==
            std::map<std::string, std::vector<std::string>>{{"zygisknextsu", {"su_compat"}}}));

    // 7. Directory identity, module.prop comments/metamodule/icons, KSU_MODULE, and mark_all.
    put("/outside-secret.png", "png");
    put(fs::path(MODULE_DIR) / "installed.dir/module.prop", "# commented_key=leaked\n"
                                                            "! bang_comment=leaked\n"
                                                            "id=declared.id\n"
                                                            "name=Aliased\n"
                                                            "description=Original\n"
                                                            "metamodule=True\n"
                                                            "actionIcon=linked_icon.png\n"
                                                            "webuiIcon=escape_icon.png\n");
    put(fs::path(MODULE_DIR) / "installed.dir/icon..png", "png");
    fs::create_symlink("icon..png", fs::path(MODULE_DIR) / "installed.dir/linked_icon.png");
    fs::create_symlink("/outside-secret.png",
                       fs::path(MODULE_DIR) / "installed.dir/escape_icon.png");
    fs::create_directories(fs::path(MODULE_DIR) / "installed.dir/webroot");
    assert(run_module_config_cli("installed.dir",
                                 {"set", "override.description", "DirId Override", "--temp"}) == 0);
    put(fs::path(MODULE_CONFIG_DIR) / "bad!" / PERSIST_CONFIG_NAME, std::string("\x00\x01\x02", 3));
    put(fs::path(MODULE_CONFIG_DIR) / "corrupt_mod" / TEMP_CONFIG_NAME,
        std::string("\x00\x01\x02", 3));
    put(fs::path(MODULE_CONFIG_DIR) / "legacy_bad" / PERSIST_CONFIG_NAME, "=empty_key\n");
    assert(module_config::load("legacy_bad", module_config::Type::Persist) == std::nullopt);
    put(fs::path(MODULE_CONFIG_DIR) / "trailing_bad" / PERSIST_CONFIG_NAME,
        std::string("MUSK\x01\x00\x00\x00\x00\x00\x00\x00!", 13));
    assert(module_config::load("trailing_bad", module_config::Type::Persist) == std::nullopt);
    put(fs::path(MODULE_DIR) / "a/module.prop", "id=a\ndescription=ShortDir\n");
    put(fs::path(MODULE_DIR) / "a/service.sh");
    put(mod_dir / "service.sh");

    std::tie(json, err) = capture_module_list();
    assert(err.empty());
    assert(json.find("commented_key") == std::string::npos);
    assert(json.find("bang_comment") == std::string::npos);
    assert(json.find("\"id\": \"declared.id\"") != std::string::npos);
    assert(json.find("\"dir_id\": \"installed.dir\"") != std::string::npos);
    assert(json.find("\"description\": \"DirId Override\"") != std::string::npos);
    assert(json.find("\"metamodule\": \"true\"") != std::string::npos);
    assert(json.find("\"actionIcon\": \"linked_icon.png\"") != std::string::npos);
    assert(json.find("\"webuiIcon\"") == std::string::npos);
    assert(json.find("\"description\": \"ShortDir\"") != std::string::npos);
    (void)get_managed_features();

    assert(exec_stage_script("service", ScriptWait::forever()) == 0);
    // Common scripts must skip subdirectories and non-executable files while
    // executing regular executable scripts, including dot-prefixed hooks.
    put("/launched");
    fs::create_directories(fs::path(ADB_DIR) / "service.d/subdir");
    assert(chmod((fs::path(ADB_DIR) / "service.d/subdir").c_str(), 0755) == 0);
    fs::create_directories(fs::path(ADB_DIR) / "service.d/.hidden_dir");
    assert(chmod((fs::path(ADB_DIR) / "service.d/.hidden_dir").c_str(), 0755) == 0);
    put(fs::path(ADB_DIR) / "service.d/nonexec.sh");
    assert(chmod((fs::path(ADB_DIR) / "service.d/nonexec.sh").c_str(), 0644) == 0);
    put(fs::path(ADB_DIR) / "service.d/.nonexec.sh");
    assert(chmod((fs::path(ADB_DIR) / "service.d/.nonexec.sh").c_str(), 0600) == 0);
    put(fs::path(ADB_DIR) / "service.d/.cleanup.sh");
    assert(chmod((fs::path(ADB_DIR) / "service.d/.cleanup.sh").c_str(), 0700) == 0);
    put(fs::path(ADB_DIR) / "service.d/run.sh");
    assert(chmod((fs::path(ADB_DIR) / "service.d/run.sh").c_str(), 0755) == 0);
    assert(exec_common_scripts("service.d", ScriptWait::forever()) == 0);
    auto common_ran = launched();
    std::sort(common_ran.begin(), common_ran.end());
    assert((common_ran == std::vector<std::string>{"/data/adb/service.d/.cleanup.sh",
                                                   "/data/adb/service.d/run.sh"}));

    // Undo-uninstall is idempotent on existing modules and fails for missing modules.
    assert(module_undo_uninstall("zygisknextsu") == 0);
    assert(module_undo_uninstall("nonexistent_mod") != 0);

    assert(disable_all_modules() == 0);
    assert(fs::exists(fs::path(MODULE_DIR) / "a/disable"));
    assert(fs::exists(mod_dir / "disable"));
    assert(uninstall_all_modules() == 0);
    assert(fs::exists(fs::path(MODULE_DIR) / "a/remove"));
    assert(fs::exists(mod_dir / "remove"));
    assert(module_undo_uninstall("zygisknextsu") == 0);
    assert(!fs::exists(mod_dir / "remove"));
    assert(module_undo_uninstall("zygisknextsu") == 0);
}

void check_zygisk_impl_detection() {
    using namespace ksud;
    reset_modules();

    put(fs::path(MODULE_DIR) / "nyazygisk/module.prop", "id=nyazygisk\nname=NyaZygisk\n");
    put(fs::path(MODULE_DIR) / "nyazygisk/bin/zygiskd64", "elf");

    put(fs::path(MODULE_DIR) / "custom32/module.prop", "id=custom32\nname=Custom32\n");
    put(fs::path(MODULE_DIR) / "custom32/bin/zygisk-ptrace32", "elf");

    put(fs::path(MODULE_DIR) / "regular_mod/module.prop", "id=regular_mod\nname=Regular\n");
    put(fs::path(MODULE_DIR) / "regular_mod/zygisk/arm64-v8a.so", "elf");
    // A directory matching a marker name must not be treated as a binary.
    fs::create_directories(fs::path(MODULE_DIR) / "regular_mod/bin/zygiskd");

    put(fs::path(MODULE_UPDATE_DIR) / "pending_zygisk/module.prop",
        "id=pending_zygisk\nname=PendingZygisk\n");
    put(fs::path(MODULE_UPDATE_DIR) / "pending_zygisk/bin/zygiskd32", "elf");

    auto [json_text, err] = capture_module_list();
    assert(err.empty());
    const auto parsed = json::parse(json_text);
    assert(parsed.is_array());

    auto find_mod = [&](const json::Value& list, const std::string& dir_id) -> const json::Value& {
        for (const auto& item : list.as_array()) {
            const auto* d = item.find("dir_id");
            if (d && d->is_string() && d->as_string() == dir_id)
                return item;
        }
        assert(false && "expected module missing from module_list");
        return list.as_array().front();
    };

    assert(find_mod(parsed, "nyazygisk").find("zygiskImpl")->as_string() == "true");
    assert(find_mod(parsed, "nyazygisk").find("yzConflict")->as_string() == "false");
    assert(find_mod(parsed, "custom32").find("zygiskImpl")->as_string() == "true");
    assert(find_mod(parsed, "pending_zygisk").find("zygiskImpl")->as_string() == "true");
    assert(find_mod(parsed, "regular_mod").find("zygiskImpl")->as_string() == "false");

    // Enabling built-in YukiZygisk force-disables any marker-matched Zygisk
    // implementation regardless of module id, leaving ordinary modules alone.
    yz_feature_on = true;
    std::tie(json_text, err) = capture_module_list();
    assert(err.empty());
    const auto parsed_on = json::parse(json_text);
    assert(parsed_on.is_array());

    assert(fs::exists(fs::path(MODULE_DIR) / "nyazygisk/disable"));
    assert(fs::exists(fs::path(MODULE_DIR) / "custom32/disable"));
    assert(fs::exists(fs::path(MODULE_UPDATE_DIR) / "pending_zygisk/disable"));
    assert(!fs::exists(fs::path(MODULE_DIR) / "regular_mod/disable"));
    assert(find_mod(parsed_on, "nyazygisk").find("yzConflict")->as_string() == "true");
    assert(find_mod(parsed_on, "nyazygisk").find("enabled")->as_string() == "false");
    assert(find_mod(parsed_on, "custom32").find("yzConflict")->as_string() == "true");
    assert(find_mod(parsed_on, "regular_mod").find("yzConflict")->as_string() == "false");
    assert(find_mod(parsed_on, "regular_mod").find("enabled")->as_string() == "true");
    yz_feature_on = false;
}

void check_module_dir_permissions() {
    using namespace ksud;
    fs::remove_all("/data");

    const mode_t old_mask = ::umask(0077);
    init_module_dirs();
    ::umask(old_mask);

    auto mode_of = [](const char* path) {
        struct stat st{};
        assert(lstat(path, &st) == 0);
        return st.st_mode & 07777;
    };
    const std::string mod_dir = std::string(MODULE_DIR).substr(0, std::strlen(MODULE_DIR) - 1);
    const std::string upd_dir =
        std::string(MODULE_UPDATE_DIR).substr(0, std::strlen(MODULE_UPDATE_DIR) - 1);
    assert(mode_of(mod_dir.c_str()) == 0755);
    assert(mode_of(upd_dir.c_str()) == 0755);

    assert(chmod(mod_dir.c_str(), 0700) == 0);
    assert(chmod(upd_dir.c_str(), 02777) == 0);
    init_module_dirs();
    assert(mode_of(mod_dir.c_str()) == 0755);
    assert(mode_of(upd_dir.c_str()) == 0755);

    fs::remove_all(upd_dir);
    const fs::path target = "/data/adb/symlink_target";
    fs::create_directories(target);
    assert(chmod(target.c_str(), 0700) == 0);
    fs::create_directory_symlink(target, upd_dir);
    assert(!ensure_module_dir(MODULE_UPDATE_DIR));
    assert(mode_of(target.c_str()) == 0700);
}

int main() {
    // Privileged filesystem cases are confined to a disposable child chroot.
    if (geteuid() != 0)
        return 77;
    char directory[] = "/tmp/yukisu-module-lifecycle-XXXXXX";
    assert(mkdtemp(directory));
    const pid_t pid = __real_fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(chroot(directory) == 0 && chdir("/") == 0 && chmod("/", 0755) == 0);
        check_metamodule_paths();
        check_install_wrappers();
        check_uninstall_hooks();
        check_batch_errors();
        check_prune_errors();
        check_temp_configs();
        check_module_list_errors();
        check_module_list_configs();
        check_zygisk_impl_detection();
        check_module_dir_permissions();
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    fs::remove_all(directory);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
