#include "module.hpp"
#include "../archive_zip.hpp"
#include "../assets.hpp"
#include "../core/ksucalls.hpp"
#include "../core/restorecon.hpp"
#include "../defs.hpp"
#include "../log.hpp"
#include "../sepolicy/sepolicy.hpp"
#include "../utils.hpp"
#include "../yukizygisk_snapshot.hpp"
#include "../yzctl.hpp"
#include "hot_install.hpp"
#include "metamodule.hpp"
#include "module_config.hpp"
#include "preinit.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(RESETPROP_ALONE_AVAILABLE) && RESETPROP_ALONE_AVAILABLE
extern "C" int resetprop_main(int argc, char** argv);
#endif  // #if defined(RESETPROP_ALONE_AVAILABLE) ...

namespace ksud {

struct ModuleInfo {
    std::string id;
    std::string dir_id;
    std::string name;
    std::string version;
    std::string version_code;
    std::string author;
    std::string description;
    bool enabled{};
    bool update{};
    bool remove{};
    bool web{};
    bool action{};
    bool mount{};
    bool metamodule{};
    std::string actionIcon;
    std::string webuiIcon;
    std::vector<std::string> runtimes;
    bool zygisk_impl{};
    bool yz_conflict{};
    // Remaining module.prop entries, forwarded verbatim (updateJson, support, ...).
    std::map<std::string, std::string> extra_props;
};

namespace {

constexpr const char* INSTALLER_SCRIPT_NAME = "installer.sh";
constexpr const char* METADATA_FILE_CON = "u:object_r:metadata_file:s0";

// Escape special characters for JSON string
std::string escape_json(const std::string& s) {
    std::string result;
    result.reserve(s.size());
    for (const char c : s) {
        switch (c) {
        case '"':
            result += "\\\"";
            break;
        case '\\':
            result += "\\\\";
            break;
        case '\b':
            result += "\\b";
            break;
        case '\f':
            result += "\\f";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                std::array<char, 8> buf{};
                const int snp =
                    snprintf(buf.data(), buf.size(), "\\u%04x", static_cast<unsigned char>(c));
                if (snp > 0 && static_cast<size_t>(snp) < buf.size()) {
                    result += buf.data();
                }
            } else {
                result += c;
            }
        }
    }
    return result;
}

bool file_exists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

bool is_module_directory(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_regular_file(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool is_executable_file(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0;
}

bool equals_ignore_ascii_case(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    const auto to_ascii_lower = [](unsigned char ch) -> unsigned char {
        return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + ('a' - 'A')) : ch;
    };
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (to_ascii_lower(static_cast<unsigned char>(lhs[i])) !=
            to_ascii_lower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

bool has_rc_extension(const std::filesystem::path& path) {
    return path.extension() == ".rc";
}

bool write_all_fd(int fd, std::string_view data) {
    size_t written = 0;
    while (written < data.size()) {
        const ssize_t count = write(fd, data.data() + written, data.size() - written);
        if (count > 0) {
            written += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        return false;
    }
    return true;
}

bool copy_path_to_fd(const std::filesystem::path& path, int out_fd, bool* source_opened) {
    *source_opened = false;
    const int in_fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (in_fd < 0)
        return false;
    *source_opened = true;
    std::array<char, 65536> buffer{};
    bool ok = true;
    for (;;) {
        const ssize_t count = read(in_fd, buffer.data(), buffer.size());
        if (count == 0)
            break;
        if (count < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (!write_all_fd(out_fd, std::string_view(buffer.data(), static_cast<size_t>(count)))) {
            ok = false;
            break;
        }
    }
    close(in_fd);
    return ok;
}

bool collect_rc_files(const std::filesystem::path& dir, const std::string* module_id, int out_fd) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
        return true;

    std::vector<std::filesystem::directory_entry> entries;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         it != std::filesystem::directory_iterator() && !ec; it.increment(ec)) {
        entries.push_back(*it);
    }
    if (ec)
        return false;

    std::sort(entries.begin(), entries.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.path().filename().string() < rhs.path().filename().string();
    });

    for (const auto& entry : entries) {
        const std::filesystem::path path = entry.path();
        if (!std::filesystem::is_regular_file(path, ec) || !has_rc_extension(path))
            continue;
        if (module_id == nullptr && !is_executable_file(path.string()))
            continue;

        std::string header = "# === from ";
        if (module_id != nullptr) {
            header += *module_id;
            header += ':';
        }
        header += path.string();
        header += " ===\n";
        if (!write_all_fd(out_fd, header))
            return false;
        bool source_opened = false;
        if (!copy_path_to_fd(path, out_fd, &source_opened)) {
            if (!source_opened) {
                LOGW("Failed to read init rc: %s", path.c_str());
                continue;
            }
            return false;
        }
        if (!write_all_fd(out_fd, "\n"))
            return false;
    }
    return true;
}

void warn_regenerate_preinit_rc_failed(int ret) {
    if (ret != 0) {
        LOGW("regenerate preinit rc failed: %d", ret);
    }
}

void warn_refresh_yukizygisk_early_snapshot_failed() {
    if (!yukizygisk_early_load_enabled()) {
        clear_yukizygisk_early_snapshot();
        return;
    }
    const int ret = refresh_yukizygisk_early_snapshot();
    if (ret != 0) {
        LOGW("refresh YukiZygisk early snapshot failed: %d", ret);
    }
}

// Resolve module icon path with security checks
std::string resolve_module_icon_path(
    const std::string& icon_value,  // NOLINT(bugprone-easily-swappable-parameters)
    const std::string& module_id, const std::filesystem::path& module_path,
    const std::string& key_name) {
    if (icon_value.empty()) {
        return "";
    }

    const std::filesystem::path rel_path(icon_value);
    if (rel_path.is_absolute()) {
        LOGW("Module %s: %s contains absolute path, rejected", module_id.c_str(), key_name.c_str());
        return "";
    }

    if (std::any_of(rel_path.begin(), rel_path.end(),
                    [](const std::filesystem::path& part) { return part == ".."; })) {
        LOGW("Module %s: %s contains parent directory traversal, rejected", module_id.c_str(),
             key_name.c_str());
        return "";
    }

    const std::filesystem::path candidate = module_path / rel_path;
    std::error_code error;
    const std::filesystem::path root = std::filesystem::canonical(module_path, error);
    const std::filesystem::path resolved =
        error ? std::filesystem::path{} : std::filesystem::canonical(candidate, error);
    if (error || !std::filesystem::is_regular_file(resolved, error)) {
        LOGW("Module %s: %s file does not exist: %s", module_id.c_str(), key_name.c_str(),
             candidate.c_str());
        return "";
    }
    if (std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end()).first !=
        root.end()) {
        LOGW("Module %s: %s resolves outside module directory, rejected", module_id.c_str(),
             key_name.c_str());
        return "";
    }

    // Return the relative path (icon_value) as it will be accessed via su://
    return icon_value;
}

std::map<std::string, std::string> parse_module_prop_content(std::string_view content) {
    std::map<std::string, std::string> props;
    for_each_line(content, [&props](std::string_view line) {
        const std::string_view trimmed = trim_view(line);
        if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == '!') {
            return;
        }
        const size_t eq = line.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view key = trim_view(line.substr(0, eq));
            if (!key.empty()) {
                props[std::string(key)] = std::string(trim_view(line.substr(eq + 1)));
            }
        }
    });
    return props;
}

std::map<std::string, std::string> parse_module_prop(const std::string& path) {
    const auto content = read_file(path);
    return content ? parse_module_prop_content(*content) : std::map<std::string, std::string>{};
}

// Validate module ID like official ksud: ^[a-zA-Z][a-zA-Z0-9._-]+$
bool validate_module_id(std::string_view id) {
    const auto is_ascii_alpha = [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    };
    return id.size() >= 2 && is_ascii_alpha(static_cast<unsigned char>(id.front())) &&
           std::all_of(id.begin(), id.end(), [&](unsigned char ch) {
               return is_ascii_alpha(ch) || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
                      ch == '-';
           });
}

// Check if module is metamodule
bool is_metamodule(const std::map<std::string, std::string>& props) {
    const auto it = props.find("metamodule");
    if (it == props.end())
        return false;
    const std::string_view val = trim_view(it->second);
    return val == "1" || equals_ignore_ascii_case(val, "true");
}

std::string get_metamodule_path_impl() {
    const std::string link_path =
        std::string(METAMODULE_DIR).substr(0, std::string(METAMODULE_DIR).length() - 1);

    struct stat st{};
    if (lstat(link_path.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        std::array<char, PATH_MAX> target{};
        const ssize_t len = readlink(link_path.c_str(), target.data(), target.size() - 1);
        if (len > 0 && static_cast<size_t>(len) < target.size()) {
            target[static_cast<size_t>(len)] = '\0';
            std::filesystem::path resolved_path(target.data());
            if (resolved_path.is_relative()) {
                resolved_path = std::filesystem::path(link_path).parent_path() / resolved_path;
            }

            std::error_code ec;
            const std::filesystem::path normalized = resolved_path.lexically_normal();
            if (std::filesystem::is_directory(normalized, ec)) {
                return normalized.string();
            }
        }
    }

    DIR* dir = opendir(MODULE_DIR);
    if (!dir) {
        return "";
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        const std::string module_path = std::string(MODULE_DIR) + entry->d_name;
        if (!is_module_directory(module_path)) {
            continue;
        }

        const auto props = parse_module_prop(module_path + "/module.prop");
        if (is_metamodule(props)) {
            closedir(dir);
            return module_path;
        }
    }

    closedir(dir);
    return "";
}

// Get current metamodule ID if exists (internal impl)
std::string get_metamodule_id_impl() {
    const std::string metamodule_path = get_metamodule_path_impl();
    if (metamodule_path.empty()) {
        return "";
    }
    return std::filesystem::path(metamodule_path).filename().string();
}

// Check if it's safe to install module
// Returns: 0 = safe, 1 = disabled metamodule, 2 = pending changes
int check_install_safety(bool installing_metamodule) {
    if (installing_metamodule)
        return 0;

    const std::string metamodule_path = get_metamodule_path_impl();
    if (metamodule_path.empty()) {
        return 0;
    }

    const std::string metamodule_id = std::filesystem::path(metamodule_path).filename().string();
    const bool has_metainstall =
        file_exists(metamodule_path + "/" + METAMODULE_METAINSTALL_SCRIPT) ||
        file_exists(std::string(MODULE_UPDATE_DIR) + metamodule_id + "/" +
                    METAMODULE_METAINSTALL_SCRIPT);
    if (!has_metainstall) {
        return 0;
    }

    // Check for marker files
    const bool has_update = file_exists(metamodule_path + "/" + UPDATE_FILE_NAME);
    const bool has_remove = file_exists(metamodule_path + "/" + REMOVE_FILE_NAME);
    const bool has_disable = file_exists(metamodule_path + "/" + DISABLE_FILE_NAME);

    // Stable state - safe to install
    if (!has_update && !has_remove && !has_disable)
        return 0;

    // Return appropriate error code
    if (has_disable && !has_update && !has_remove)
        return 1;  // disabled
    return 2;      // pending changes
}

// Create metamodule symlink
bool create_metamodule_symlink(const std::string& module_id) {
    const std::string link_path =
        std::string(METAMODULE_DIR).substr(0, std::string(METAMODULE_DIR).length() - 1);
    const std::string target_path = std::string(MODULE_DIR) + module_id;

    // Remove existing symlink/directory
    struct stat st{};
    if (lstat(link_path.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            unlink(link_path.c_str());
        } else if (S_ISDIR(st.st_mode)) {
            std::error_code remove_error;
            std::filesystem::remove_all(link_path, remove_error);
            if (remove_error) {
                LOGW("Failed to remove %s: %s", link_path.c_str(), remove_error.message().c_str());
            }
        }
    }

    // Create symlink
    if (symlink(target_path.c_str(), link_path.c_str()) != 0) {
        LOGE("Failed to create metamodule symlink: %s", strerror(errno));
        return false;
    }

    LOGI("Created metamodule symlink: %s -> %s", link_path.c_str(), target_path.c_str());
    return true;
}

// Remove metamodule symlink
void remove_metamodule_symlink() {
    const std::string link_path =
        std::string(METAMODULE_DIR).substr(0, std::string(METAMODULE_DIR).length() - 1);

    struct stat st{};
    if (lstat(link_path.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        unlink(link_path.c_str());
        LOGI("Removed metamodule symlink");
    }
}

std::string build_install_wrapper_script(bool installing_metamodule, bool& custom_installer) {
    custom_installer = false;
    const std::string installer_path = std::string(BINARY_DIR) + INSTALLER_SCRIPT_NAME;
    std::string script = "#!/system/bin/sh\n. ";
    script += installer_path;
    script += '\n';

    if (!installing_metamodule) {
        const std::string metamodule_path = get_metamodule_path_impl();
        const std::string metainstall_path = metamodule_path + "/" + METAMODULE_METAINSTALL_SCRIPT;
        if (!metamodule_path.empty() && !file_exists(metamodule_path + "/" + DISABLE_FILE_NAME) &&
            file_exists(metainstall_path)) {
            custom_installer = true;
            LOGI("Using metainstall.sh from metamodule: %s", metainstall_path.c_str());
            script += ". ";
            script += metainstall_path;
            script += "\nexit 0\n";
            return script;
        }
        if (metamodule_mount_owner().empty()) {
            LOGI("Using built-in Kagami metainstall");
            script += "install_module kagami\nexit $?\n";
            return script;
        }
    }

    script += "install_module\nexit 0\n";
    return script;
}

std::string_view strip_trailing_slashes(std::string_view dir) {
    while (dir.size() > 1 && dir.back() == '/') {
        dir.remove_suffix(1);
    }
    return dir;
}

bool ensure_module_dir(std::string_view raw_dir) {
    constexpr mode_t kMode = 0755;

    // A trailing slash would follow a directory symlink even with O_NOFOLLOW.
    const std::string dir(strip_trailing_slashes(raw_dir));
    if (!ensure_dir_exists(dir)) {
        LOGW("Failed to create %s", dir.c_str());
        return false;
    }

    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        LOGW("Failed to open %s: %s", dir.c_str(), strerror(errno));
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        const int err = errno;
        close(fd);
        LOGW("Failed to stat %s: %s", dir.c_str(), strerror(err));
        return false;
    }
    if ((st.st_mode & 07777) != kMode && fchmod(fd, kMode) != 0) {
        const int err = errno;
        close(fd);
        LOGW("Failed to chmod %s: %s", dir.c_str(), strerror(err));
        return false;
    }
    close(fd);
    return true;
}

bool prepare_metamodule_install(const std::string& zip_path, const std::string& module_id) {
    ZipReader archive(zip_path);
    if (!archive.valid() || !ensure_module_dir(MODULE_UPDATE_DIR) ||
        !setsyscon(strip_trailing_slashes(MODULE_UPDATE_DIR)))
        return false;
    const auto stage = std::filesystem::path(MODULE_UPDATE_DIR) / module_id;
    std::error_code error;
    std::filesystem::remove_all(stage, error);
    if (error || !std::filesystem::create_directory(stage, error) || error)
        return false;
    // Custom installers receive an extracted module, but only their completed script may
    // request hot installation. The ordinary installer prepares its own staging directory.
    bool ready = archive.extract_to_directory(stage, HOT_INSTALL_MARKER);
    if (!ready)
        LOGE("Failed to prepare module archive: %s", archive.error().c_str());
    const auto system = stage / "system";
    if (ready) {
        const auto status = std::filesystem::symlink_status(system, error);
        if (error && error != std::errc::no_such_file_or_directory)
            ready = false;
        else if (std::filesystem::is_directory(status))
            ready = chmod(system.c_str(), 0755) == 0 && restore_syscon(system);
    }
    if (!ready)
        std::filesystem::remove_all(stage, error);
    return ready;
}

class ModuleInstallRollback {
public:
    explicit ModuleInstallRollback(std::filesystem::path path) : path_(std::move(path)) {}
    ModuleInstallRollback(const ModuleInstallRollback&) = delete;
    ModuleInstallRollback& operator=(const ModuleInstallRollback&) = delete;
    ModuleInstallRollback(ModuleInstallRollback&&) = delete;
    ModuleInstallRollback& operator=(ModuleInstallRollback&&) = delete;
    ~ModuleInstallRollback() {
        if (path_.empty())
            return;
        std::error_code error;
        std::filesystem::remove_all(path_, error);
        if (error)
            LOGE("Failed to remove unsuccessful module installation %s: %s", path_.c_str(),
                 error.message().c_str());
    }

    void dismiss() { path_.clear(); }

private:
    std::filesystem::path path_;
};

bool exec_install_script(const std::string& zip_path, bool installing_metamodule,
                         const std::string& module_id) {
    std::array<char, PATH_MAX> realpath_buf{};
    if (realpath(zip_path.c_str(), realpath_buf.data()) == nullptr) {
        printf("! Invalid zip path: %s\n", zip_path.c_str());
        return false;
    }
    const std::string zipfile = realpath_buf.data();

    const std::string installer_path = std::string(BINARY_DIR) + INSTALLER_SCRIPT_NAME;
    if (!file_exists(installer_path)) {
        printf("! Missing installer script: %s\n", installer_path.c_str());
        return false;
    }

    std::string busybox = BUSYBOX_PATH;
    if (!file_exists(busybox)) {
        LOGW("Busybox not found at %s, falling back to /system/bin/sh", BUSYBOX_PATH);
        busybox = "/system/bin/sh";
    }

    bool custom_installer = false;
    const std::string wrapper_content =
        build_install_wrapper_script(installing_metamodule, custom_installer);
    if (custom_installer && !prepare_metamodule_install(zipfile, module_id)) {
        printf("! Failed to prepare module for custom installer\n");
        return false;
    }
    ModuleInstallRollback rollback(custom_installer
                                       ? std::filesystem::path(MODULE_UPDATE_DIR) / module_id
                                       : std::filesystem::path{});

    char wrapper_path[] = "/dev/ksud_installer_XXXXXX";
    const int wrapper_fd = mkstemp(wrapper_path);
    if (wrapper_fd < 0) {
        printf("! Failed to create installer wrapper\n");
        return false;
    }

    FILE* wrapper_file = fdopen(wrapper_fd, "w");
    if (wrapper_file == nullptr) {
        close(wrapper_fd);
        unlink(wrapper_path);
        printf("! Failed to open installer wrapper\n");
        return false;
    }
    const bool written = fputs(wrapper_content.c_str(), wrapper_file) != EOF;
    const bool closed = fclose(wrapper_file) == 0;
    if (!written || !closed) {
        unlink(wrapper_path);
        printf("! Failed to write installer wrapper\n");
        return false;
    }
    chmod(wrapper_path, 0755);

    const CommonScriptEnv common_env = build_common_script_env();
    const pid_t pid = fork();
    if (pid < 0) {
        unlink(wrapper_path);
        return false;
    }

    if (pid == 0) {
        apply_common_script_env(common_env, module_id.c_str());
        setenv("OUTFD", "1", 1);
        setenv("ZIPFILE", zipfile.c_str(), 1);

        execl(busybox.c_str(), "sh", wrapper_path, nullptr);
        _exit(127);
    }

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    unlink(wrapper_path);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return false;
    rollback.dismiss();
    return true;
}

}  // namespace

CommonScriptEnv build_common_script_env() {
    CommonScriptEnv env;
    env.versions = module_script_versions();
    env.runtime_mode = runtime_mode();
    env.late_load = is_late_load();
    const auto [zygisk_value, zygisk_supported] = get_feature(KSU_FEATURE_YUKIZYGISK);
    env.zygisk_enabled = zygisk_supported && zygisk_value != 0;

    std::string binary_dir = std::string(BINARY_DIR);
    if (!binary_dir.empty() && binary_dir.back() == '/') {
        binary_dir.pop_back();
    }

    const char* old_path = getenv("PATH");
    if (old_path && old_path[0] != '\0') {
        env.path = std::string(old_path) + ":" + binary_dir;
    } else {
        env.path = binary_dir;
    }

    return env;
}

void apply_common_script_env(const CommonScriptEnv& env, const char* module_id,
                             bool set_magisk_compat) {
    setenv("ASH_STANDALONE", "1", 1);
    setenv("KSU", "true", 1);
    setenv("YUKISU", "1", 1);
    apply_module_version_env(env.versions);
    setenv("KSU_RUNTIME_MODE", env.runtime_mode.c_str(), 1);
    setenv("PATH", env.path.c_str(), 1);

    if (env.zygisk_enabled) {
        setenv("ZYGISK_ENABLED", "1", 1);
    } else {
        unsetenv("ZYGISK_ENABLED");
    }

    if (env.late_load) {
        setenv("KSU_LATE_LOAD", "1", 1);
    } else {
        unsetenv("KSU_LATE_LOAD");
    }

    if (set_magisk_compat) {
        setenv("MAGISK_VER", "25.2", 1);
        setenv("MAGISK_VER_CODE", "25200", 1);
    }

    if (module_id != nullptr && validate_module_id(module_id)) {
        setenv("KSU_MODULE", module_id, 1);
    } else {
        unsetenv("KSU_MODULE");
    }
}

std::string get_metamodule_id() {
    return get_metamodule_id_impl();
}

std::string get_metamodule_path() {
    return get_metamodule_path_impl();
}

namespace {
int regenerate_preinit_rc(const std::filesystem::path& preinit_dir,
                          const std::map<std::string, std::filesystem::path>& modules) {
    std::error_code ec;
    std::filesystem::create_directories(preinit_dir, ec);
    if (ec) {
        LOGW("Failed to create %s: %s", preinit_dir.c_str(), ec.message().c_str());
        return 1;
    }
    const int preinit_fd =
        open(preinit_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (preinit_fd >= 0) {
        struct stat preinit_st{};
        if (fstat(preinit_fd, &preinit_st) == 0 && preinit_st.st_uid == geteuid() &&
            (preinit_st.st_mode & 0022) != 0) {
            (void)fchmod(preinit_fd, (preinit_st.st_mode & 07777) & ~static_cast<mode_t>(0022));
        }
        close(preinit_fd);
    }

    const std::filesystem::path tmp_path = preinit_dir / MODULES_RC_TMP_FILE;
    const std::filesystem::path out_path = preinit_dir / MODULES_RC_FILE;

    const int out_fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        LOGW("Failed to create %s", tmp_path.c_str());
        return 1;
    }

    bool write_ok = collect_rc_files(std::filesystem::path(ADB_DIR) / "initrc.d", nullptr, out_fd);
    for (const auto& [id, path] : modules) {
        if (!collect_rc_files(path / MODULE_INIT_RC_DIR, &id, out_fd)) {
            write_ok = false;
            break;
        }
    }

    if (fsync(out_fd) != 0)
        write_ok = false;
    if (close(out_fd) != 0)
        write_ok = false;
    if (!write_ok) {
        LOGW("Failed to write %s", tmp_path.c_str());
        unlink(tmp_path.c_str());
        return 1;
    }

    std::filesystem::rename(tmp_path, out_path, ec);
    if (ec) {
        LOGW("Failed to rename %s -> %s: %s", tmp_path.c_str(), out_path.c_str(),
             ec.message().c_str());
        std::filesystem::remove(tmp_path, ec);
        return 1;
    }

    (void)lsetfilecon(out_path, preinit::file_context(preinit_dir));
    const int dir_fd = open(preinit_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        LOGW("Failed to open %s for sync: %s", preinit_dir.c_str(), strerror(errno));
        return 1;
    }
    const bool synced = fsync(dir_fd) == 0;
    const bool closed = close(dir_fd) == 0;
    if (!synced || !closed) {
        LOGW("Failed to sync %s", preinit_dir.c_str());
        return 1;
    }
    return 0;
}

}  // namespace

int regenerate_preinit_rc() {
    std::error_code ec;
    std::map<std::string, std::filesystem::path> modules;
    std::map<std::string, bool> skipped_modules;

    for (const char* root : {MODULE_UPDATE_DIR, MODULE_DIR}) {
        if (!std::filesystem::is_directory(root, ec))
            continue;
        for (auto it = std::filesystem::directory_iterator(root, ec);
             it != std::filesystem::directory_iterator() && !ec; it.increment(ec)) {
            const auto& entry = *it;
            if (!entry.is_directory(ec))
                continue;
            const std::string id = entry.path().filename().string();
            if (id.empty())
                continue;
            if (file_exists((entry.path() / DISABLE_FILE_NAME).string()) ||
                file_exists((entry.path() / REMOVE_FILE_NAME).string())) {
                modules.erase(id);
                skipped_modules[id] = true;
                continue;
            }
            if (skipped_modules.count(id) == 0 && modules.count(id) == 0)
                modules.emplace(id, entry.path());
        }
    }

    const auto dir = preinit::storage_dir();
    std::vector<std::filesystem::path> stale;
    for (const char* candidate : {PREINIT_DIR_VOLD, PREINIT_DIR_WATCHDOG, PREINIT_DIR_DEFAULT}) {
        if (dir != candidate)
            stale.emplace_back(candidate);
    }
    const int rc_result = regenerate_preinit_rc(dir, modules);
    if (rc_result == 0) {
        for (const auto& path : stale)
            std::filesystem::remove(path / MODULES_RC_FILE, ec);
    }
    const int sync_result =
        preinit::sync(dir, stale, modules, (get_flags() & KSU_GET_INFO_FLAG_PREINIT) != 0);
    return rc_result != 0 ? rc_result : sync_result;
}

void init_module_dirs() {
    for (const char* dir : {MODULE_DIR, MODULE_UPDATE_DIR}) {
        (void)ensure_module_dir(dir);
    }
}

int module_install(const std::string& zip_path) {
    // Ensure stdout is unbuffered for real-time output
    if (setvbuf(stdout, nullptr, _IONBF, 0) != 0) {
        (void)0;  // best-effort
    }

    std::string uapi_error;
    if (!ensure_uapi_version_matched(&uapi_error)) {
        printf("! %s\n", uapi_error.c_str());
        return 1;
    }
    if (is_safe_mode()) {
        printf("! Module installation is disabled in safe mode\n");
        return 1;
    }

    const auto boot_completed = getprop("sys.boot_completed");
    if (!boot_completed || *boot_completed != "1") {
        printf("! Android is Booting!\n");
        return 1;
    }

    printf("\n");
    printf("__   __ _   _  _  __ ___  ____   _   _ \n");
    printf("\\ \\ / /| | | || |/ /|_ _|/ ___| | | | |\n");
    printf(" \\ V / | | | || ' /  | | \\___ \\ | | | |\n");
    printf("  | |  | |_| || . \\  | |  ___) || |_| |\n");
    printf("  |_|   \\___/ |_|\\_\\|___||____/  \\___/ \n");
    printf("\n");
    if (fflush(stdout) != 0) {
        (void)0;  // best-effort
    }
    // Ensure banner is output before script execution

    // Refresh embedded installer assets before installing modules.
    if (ensure_binaries(false) != 0) {
        printf("! Failed to extract binary assets\n");
        return 1;
    }

    LOGI("Installing module from %s", zip_path.c_str());

    // Check if zip file exists
    if (!file_exists(zip_path)) {
        printf("! Module file not found: %s\n", zip_path.c_str());
        return 1;
    }

    const auto prop_text = read_zip_entry(zip_path, "module.prop");
    if (!prop_text) {
        printf("! Unable to read module.prop from zip file\n");
        return 1;
    }
    const auto props = parse_module_prop_content(*prop_text);

    const std::string mod_id = props.count("id") ? trim(props.at("id")) : "";
    if (mod_id.empty()) {
        printf("! Module ID not found in module.prop\n");
        return 1;
    }
    if (!validate_module_id(mod_id)) {
        printf("! Invalid module ID: %s\n", mod_id.c_str());
        return 1;
    }

    const bool installing_metamodule = is_metamodule(props);

    if (!installing_metamodule) {
        const int safety = check_install_safety(false);
        if (safety != 0) {
            printf("\n❌ Installation Blocked\n");
            printf("┌────────────────────────────────\n");
            printf("│ A metamodule with custom installer is active\n");
            printf("│\n");
            if (safety == 1) {
                printf("│ Current state: Disabled\n");
                printf("│ Action required: Re-enable or uninstall it, then reboot\n");
            } else {
                printf("│ Current state: Pending changes\n");
                printf("│ Action required: Reboot to apply changes first\n");
            }
            printf("└─────────────────────────────────\n\n");
            return 1;
        }
    }

    if (installing_metamodule) {
        const std::string existing_id = get_metamodule_id_impl();
        if (!existing_id.empty() && existing_id != mod_id) {
            printf("\n❌ Installation Failed\n");
            printf("┌────────────────────────────────\n");
            printf("│ A metamodule is already installed\n");
            printf("│   Current metamodule: %s\n", existing_id.c_str());
            printf("│\n");
            printf("│ Only one metamodule can be active at a time.\n");
            printf("│\n");
            printf("│ To install this metamodule:\n");
            printf("│   1. Uninstall the current metamodule\n");
            printf("│   2. Reboot your device\n");
            printf("│   3. Install the new metamodule\n");
            printf("└─────────────────────────────────\n\n");
            return 1;
        }
    }

    if (!ensure_module_dir(MODULE_DIR) || !ensure_module_dir(MODULE_UPDATE_DIR)) {
        printf("! Failed to prepare module directories\n");
        return 1;
    }
    if (!setsyscon(strip_trailing_slashes(MODULE_UPDATE_DIR))) {
        printf("! Failed to set SELinux context for module update directory\n");
        return 1;
    }

    // Use the embedded installer script (same as the official Rust ksud flow)
    if (!exec_install_script(zip_path, installing_metamodule, mod_id)) {
        printf("! Module installation failed\n");
        return 1;
    }

    const auto request =
        take_hot_install_request(std::filesystem::path(MODULE_UPDATE_DIR) / mod_id);
    if (request && apply_hot_install(mod_id, installing_metamodule, *request)) {
        printf("- Module installed successfully, no reboot required!\n");
        warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
        preinit::warn_status(mod_id);
        warn_refresh_yukizygisk_early_snapshot_failed();
        return 0;
    }

    const std::string final_module = std::string(MODULE_DIR) + mod_id;
    (void)unlink((final_module + "/" + HOT_INSTALL_MARKER).c_str());
    if (!ensure_module_dir(MODULE_DIR) || !ensure_dir_exists(final_module)) {
        printf("! Failed to create module directory\n");
        return 1;
    }
    if (!copy_file_data(std::string(MODULE_UPDATE_DIR) + mod_id + "/module.prop",
                        final_module + "/module.prop")) {
        printf("! Failed to stage module.prop\n");
        return 1;
    }
    if (!touch_file(final_module + "/" + std::string(UPDATE_FILE_NAME))) {
        printf("! Failed to mark module as updated\n");
        return 1;
    }

    if (installing_metamodule && !create_metamodule_symlink(mod_id)) {
        printf("! Failed to create metamodule symlink\n");
        return 1;
    }

    printf("- Module installed successfully!\n");
    LOGI("Module installed successfully");
    warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
    preinit::warn_status(mod_id);
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

int module_uninstall(const std::string& id) {
    if (!validate_module_id(id)) {
        printf("Invalid module ID: %s\n", id.c_str());
        return 1;
    }

    const std::string module_dir = std::string(MODULE_DIR) + id;

    if (!file_exists(module_dir)) {
        printf("Module %s not found\n", id.c_str());
        return 1;
    }

    // Create remove flag
    const std::string remove_flag = module_dir + "/" + REMOVE_FILE_NAME;
    if (!ensure_file_exists(remove_flag)) {
        LOGE("Failed to create remove flag for %s", id.c_str());
        return 1;
    }

    printf("Module %s marked for removal\n", id.c_str());
    warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

int module_undo_uninstall(const std::string& id) {
    if (!validate_module_id(id)) {
        printf("Invalid module ID: %s\n", id.c_str());
        return 1;
    }

    const std::string module_dir = std::string(MODULE_DIR) + id;
    if (!file_exists(module_dir)) {
        printf("Module %s not found\n", id.c_str());
        return 1;
    }

    const std::string remove_flag = module_dir + "/" + REMOVE_FILE_NAME;
    if (file_exists(remove_flag)) {
        if (unlink(remove_flag.c_str()) != 0) {
            LOGE("Failed to remove flag for %s", id.c_str());
            return 1;
        }
    }

    printf("Undid uninstall for module %s\n", id.c_str());
    warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

int module_enable(const std::string& id) {
    if (!validate_module_id(id)) {
        printf("Invalid module ID: %s\n", id.c_str());
        return 1;
    }

    const std::string module_dir = std::string(MODULE_DIR) + id;
    const std::string disable_flag = module_dir + "/" + DISABLE_FILE_NAME;

    if (!file_exists(module_dir)) {
        printf("Module %s not found\n", id.c_str());
        return 1;
    }

    if (file_exists(disable_flag)) {
        if (unlink(disable_flag.c_str()) != 0) {
            LOGE("Failed to enable module %s", id.c_str());
            return 1;
        }
    }

    printf("Module %s enabled\n", id.c_str());
    warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

int module_disable(const std::string& id) {
    if (!validate_module_id(id)) {
        printf("Invalid module ID: %s\n", id.c_str());
        return 1;
    }

    const std::string module_dir = std::string(MODULE_DIR) + id;

    if (!file_exists(module_dir)) {
        printf("Module %s not found\n", id.c_str());
        return 1;
    }

    const std::string disable_flag = module_dir + "/" + DISABLE_FILE_NAME;
    if (!ensure_file_exists(disable_flag)) {
        LOGE("Failed to create disable flag for %s", id.c_str());
        return 1;
    }

    printf("Module %s disabled\n", id.c_str());
    warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

int module_run_action(const std::string& id) {
    if (!validate_module_id(id)) {
        printf("Invalid module ID: %s\n", id.c_str());
        return 1;
    }

    std::string uapi_error;
    if (!ensure_uapi_version_matched(&uapi_error)) {
        printf("! %s\n", uapi_error.c_str());
        return 1;
    }

    const std::string module_dir = std::string(MODULE_DIR) + id;
    const std::string action_script = module_dir + "/" + MODULE_ACTION_SH;

    if (!file_exists(action_script)) {
        printf("Module %s has no action script\n", id.c_str());
        return 1;
    }

    // Run action script with module_id for KSU_MODULE env var
    return run_script(action_script, ScriptWait::forever(), id);
}

namespace {

bool is_dedicated_prop_key(const std::string& key) {
    static constexpr std::array<std::string_view, 21> kDedicatedKeys = {
        "id",          "dir_id",     "name",       "version",   "versionCode", "author",
        "description", "enabled",    "update",     "remove",    "web",         "action",
        "mount",       "metamodule", "actionIcon", "webuiIcon", "runtime",     "runtimes",
        "zygiskImpl",  "yzConflict", "preinit"};
    return std::find(kDedicatedKeys.begin(), kDedicatedKeys.end(), key) != kDedicatedKeys.end();
}

// Marker binaries shipped by standalone Zygisk implementations (Zygisk Next,
// ReZygisk, NeoZygisk, standalone YukiZygisk, and forks on both 32/64-bit).
constexpr std::array<std::string_view, 5> kZygiskImplMarkers = {
    "bin/zygiskd", "bin/zygiskd64", "bin/zygiskd32", "bin/zygisk-ptrace64", "bin/zygisk-ptrace32",
};

bool is_zygisk_impl_module(const std::string& module_path) {
    return std::any_of(kZygiskImplMarkers.begin(), kZygiskImplMarkers.end(),
                       [&module_path](const std::string_view marker) {
                           return is_regular_file(module_path + "/" + std::string(marker));
                       });
}

// Create the disable flag when it is missing. Returns whether anything changed.
bool ensure_module_disabled(const std::string& module_path) {
    const std::string disable_flag = module_path + "/" + DISABLE_FILE_NAME;
    if (file_exists(disable_flag)) {
        return false;
    }
    if (!ensure_file_exists(disable_flag)) {
        LOGW("Failed to force-disable %s", module_path.c_str());
        return false;
    }
    LOGI("Force-disabled %s: conflicts with built-in YukiZygisk", module_path.c_str());
    return true;
}

// Disable the third-party Zygisk implementations before the modules are collected,
// so the listing already reports them off and nothing races the manager.
bool disable_zygisk_impl_modules() {
    bool changed = false;
    for (const char* root : {MODULE_DIR, MODULE_UPDATE_DIR}) {
        DIR* dir = opendir(root);
        if (!dir) {
            continue;
        }
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (entry->d_name[0] == '.') {
                continue;
            }
            const std::string module_path = std::string(root) + entry->d_name;
            if (!is_module_directory(module_path) || !is_zygisk_impl_module(module_path)) {
                continue;
            }
            changed = ensure_module_disabled(module_path) || changed;
        }
        closedir(dir);
    }
    return changed;
}

int load_module_info(const std::string& module_path, const std::string& dir_id, bool pending_update,
                     ModuleInfo& info) {
    const std::string prop_path = module_path + "/module.prop";
    const auto content = read_file(prop_path);
    if (!content) {
        return errno;
    }

    auto props = parse_module_prop_content(*content);

    // The directory name is the real identity: ksud and the manager address a
    // module by it, while module.prop's id is only a display/update key.
    info.dir_id = dir_id;
    info.id = props.count("id") && !props["id"].empty() ? props["id"] : dir_id;
    info.name = props.count("name") ? props["name"] : info.id;
    info.version = props.count("version") ? props["version"] : "";
    info.version_code = props.count("versionCode") ? props["versionCode"] : "";
    info.author = props.count("author") ? props["author"] : "";
    info.description = props.count("description") ? props["description"] : "";
    info.enabled = !file_exists(module_path + "/" + DISABLE_FILE_NAME);
    info.update = pending_update || file_exists(module_path + "/" + UPDATE_FILE_NAME);
    info.remove = file_exists(module_path + "/" + REMOVE_FILE_NAME);
    info.web = file_exists(module_path + "/" + MODULE_WEB_DIR);
    info.action = file_exists(module_path + "/" + MODULE_ACTION_SH);
    info.mount = file_exists(module_path + "/system") && !file_exists(module_path + "/skip_mount");

    info.metamodule = is_metamodule(props);
    info.zygisk_impl = is_zygisk_impl_module(module_path);

    if (props.count("actionIcon")) {
        info.actionIcon =
            resolve_module_icon_path(props["actionIcon"], info.id, module_path, "actionIcon");
    }
    if (props.count("webuiIcon")) {
        info.webuiIcon =
            resolve_module_icon_path(props["webuiIcon"], info.id, module_path, "webuiIcon");
    }

    if (yz_is_zygisk_module(module_path)) {
        info.runtimes.emplace_back("zygisk");
    }
    if (yz_has_native_modules(module_path)) {
        info.runtimes.emplace_back("native");
    }

    for (auto& [key, value] : props) {
        if (key.empty() || is_dedicated_prop_key(key)) {
            continue;
        }
        info.extra_props.emplace(key, value);
    }

    return 0;
}

bool collect_module_infos(const std::string& root_dir, bool pending_update,
                          std::vector<ModuleInfo>& modules,
                          std::map<std::string, size_t>& module_index) {
    std::error_code error;
    std::filesystem::directory_iterator entry(root_dir, error);
    const std::filesystem::directory_iterator end;
    if (error == std::errc::no_such_file_or_directory)
        return true;
    for (; !error && entry != end; entry.increment(error)) {
        const std::string dir_id = entry->path().filename().string();
        if (dir_id.front() == '.') {
            continue;
        }

        ModuleInfo info;
        const int status = load_module_info(entry->path().string(), dir_id, pending_update, info);
        if (status == ENOENT || status == ENOTDIR) {
            continue;
        }
        if (status != 0) {
            (void)fprintf(stderr, "Cannot read %s/module.prop: %s\n", entry->path().c_str(),
                          strerror(status));
            return false;
        }

        // Index by directory name: the pending copy under MODULE_UPDATE_DIR shares
        // it with the installed module even when the update changes module.prop's
        // id, and two distinct directories declaring the same id stay separate.
        const auto [it, inserted] = module_index.emplace(info.dir_id, modules.size());
        if (inserted) {
            modules.push_back(std::move(info));
            continue;
        }

        modules[it->second].update = modules[it->second].update || info.update;
        modules[it->second].zygisk_impl = modules[it->second].zygisk_impl || info.zygisk_impl;
    }

    if (error) {
        (void)fprintf(stderr, "Cannot list %s: %s\n", root_dir.c_str(), error.message().c_str());
        return false;
    }
    return true;
}

bool parse_bool_config(std::string_view value) {
    const std::string_view trimmed = trim_view(value);
    return trimmed == "1" || equals_ignore_ascii_case(trimmed, "true");
}

std::vector<std::string> extract_managed_features(const module_config::Config& config) {
    constexpr std::string_view kManagePrefix = "manage.";
    std::vector<std::string> features;
    for (const auto& [key, value] : config) {
        if (key.size() > kManagePrefix.size() && starts_with(key, kManagePrefix) &&
            parse_bool_config(value)) {
            features.push_back(key.substr(kManagePrefix.size()));
        }
    }
    return features;
}

void apply_module_config_overrides(ModuleInfo& module, const module_config::Config& config) {
    const auto desc = config.find("override.description");
    if (desc != config.end()) {
        module.description = desc->second;
    }

    const std::vector<std::string> managed_features = extract_managed_features(config);
    if (!managed_features.empty()) {
        std::string joined;
        for (size_t i = 0; i < managed_features.size(); ++i) {
            if (i > 0)
                joined += ',';
            joined += managed_features[i];
        }
        module.extra_props["managedFeatures"] = std::move(joined);
    }
}

}  // namespace

int module_list() {
    const bool yukizygisk_on = yz_feature_enabled();
    if (yukizygisk_on && disable_zygisk_impl_modules()) {
        warn_regenerate_preinit_rc_failed(regenerate_preinit_rc());
        warn_refresh_yukizygisk_early_snapshot_failed();
    }

    std::vector<ModuleInfo> modules;
    std::map<std::string, size_t> module_index;
    if (!collect_module_infos(MODULE_DIR, false, modules, module_index) ||
        !collect_module_infos(MODULE_UPDATE_DIR, true, modules, module_index)) {
        return 1;
    }

    const auto all_configs = module_config::load_all();
    for (ModuleInfo& module : modules) {
        if (yukizygisk_on) {
            module.yz_conflict = module.zygisk_impl;
        }
        const auto config_it = all_configs.find(module.dir_id);
        if (config_it != all_configs.end()) {
            apply_module_config_overrides(module, config_it->second);
        }
    }

    const auto preinit_states = preinit::module_states();

    // Output JSON array
    printf("[\n");
    for (size_t i = 0; i < modules.size(); i++) {
        const auto& m = modules[i];
        printf("  {\n");
        printf("    \"id\": \"%s\",\n", escape_json(m.id).c_str());
        printf("    \"dir_id\": \"%s\",\n", escape_json(m.dir_id).c_str());
        printf("    \"name\": \"%s\",\n", escape_json(m.name).c_str());
        printf("    \"version\": \"%s\",\n", escape_json(m.version).c_str());
        printf("    \"versionCode\": \"%s\",\n", escape_json(m.version_code).c_str());
        printf("    \"author\": \"%s\",\n", escape_json(m.author).c_str());
        printf("    \"description\": \"%s\",\n", escape_json(m.description).c_str());
        printf("    \"enabled\": \"%s\",\n", m.enabled ? "true" : "false");
        printf("    \"update\": \"%s\",\n", m.update ? "true" : "false");
        printf("    \"remove\": \"%s\",\n", m.remove ? "true" : "false");
        printf("    \"web\": \"%s\",\n", m.web ? "true" : "false");
        printf("    \"action\": \"%s\",\n", m.action ? "true" : "false");
        printf("    \"mount\": \"%s\",\n", m.mount ? "true" : "false");
        printf("    \"metamodule\": \"%s\"", m.metamodule ? "true" : "false");
        const auto preinit_state = preinit_states.find(m.dir_id);
        if (preinit_state != preinit_states.end())
            printf(",\n    \"preinit\": \"%s\"", escape_json(preinit_state->second).c_str());
        if (!m.runtimes.empty()) {
            // Preserve the native-first single value for older managers.
            printf(",\n    \"runtime\": \"%s\"", m.runtimes.back().c_str());
        }
        printf(",\n    \"runtimes\": [");
        for (size_t index = 0; index < m.runtimes.size(); ++index) {
            printf("%s\"%s\"", index == 0 ? "" : ", ", m.runtimes[index].c_str());
        }
        printf("]");
        printf(",\n    \"zygiskImpl\": \"%s\"", m.zygisk_impl ? "true" : "false");
        printf(",\n    \"yzConflict\": \"%s\"", m.yz_conflict ? "true" : "false");
        if (!m.actionIcon.empty()) {
            printf(",\n    \"actionIcon\": \"%s\"", escape_json(m.actionIcon).c_str());
        }
        if (!m.webuiIcon.empty()) {
            printf(",\n    \"webuiIcon\": \"%s\"", escape_json(m.webuiIcon).c_str());
        }
        for (const auto& [key, value] : m.extra_props) {
            printf(",\n    \"%s\": \"%s\"", escape_json(key).c_str(), escape_json(value).c_str());
        }
        printf("\n  }%s\n", i < modules.size() - 1 ? "," : "");
    }
    printf("]\n");

    return 0;
}

namespace {

std::optional<std::vector<std::filesystem::path>> module_directories() {
    std::error_code error;
    std::filesystem::directory_iterator entry(MODULE_DIR, error);
    if (error == std::errc::no_such_file_or_directory)
        return std::vector<std::filesystem::path>{};
    std::vector<std::filesystem::path> modules;
    for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
        if (entry->path().filename().string().front() == '.')
            continue;
        std::error_code status_error;
        if (entry->is_directory(status_error))
            modules.push_back(entry->path());
    }
    if (error) {
        LOGE("Failed to enumerate modules: %s", error.message().c_str());
        return std::nullopt;
    }
    return modules;
}

int mark_all_modules(const char* flag_name) {
    const auto modules = module_directories();
    if (!modules)
        return 1;
    for (const auto& module : *modules) {
        const std::string flag_path = (module / flag_name).string();
        if (!ensure_file_exists(flag_path)) {
            LOGW("Failed to mark module %s with %s", module.c_str(), flag_name);
        }
    }
    warn_regenerate_preinit_rc_failed(ksud::regenerate_preinit_rc());
    warn_refresh_yukizygisk_early_snapshot_failed();
    return 0;
}

}  // namespace

int uninstall_all_modules() {
    return mark_all_modules(REMOVE_FILE_NAME);
}

int prune_modules() {
    const auto modules = module_directories();
    if (!modules)
        return 1;
    std::vector<std::pair<bool, std::filesystem::path>> removed;
    for (const auto& module : *modules) {
        std::error_code error;
        const bool marked = std::filesystem::exists(module / REMOVE_FILE_NAME, error);
        if (error) {
            LOGW("Failed to inspect module removal flag: %s", error.message().c_str());
            continue;
        }
        if (marked)
            removed.emplace_back(
                is_metamodule(parse_module_prop((module / "module.prop").string())), module);
    }
    // Keep the metamodule available until every regular module has run its cleanup hook.
    std::stable_sort(removed.begin(), removed.end(),
                     [](const auto& left, const auto& right) { return left.first < right.first; });
    for (const auto& [removing_metamodule, module] : removed) {
        const std::string module_id = module.filename().string();
        if (removing_metamodule) {
            remove_metamodule_symlink();
        } else {
            const int metauninstall_rc = metamodule_exec_uninstall_script(module_id);
            if (metauninstall_rc != 0)
                LOGW("metauninstall.sh failed for %s with code %d", module_id.c_str(),
                     metauninstall_rc);
        }
        const std::string uninstall_script = (module / "uninstall.sh").string();
        if (file_exists(uninstall_script)) {
            const int uninstall_rc = run_script(uninstall_script, ScriptWait::forever(), module_id);
            if (uninstall_rc != 0)
                LOGW("uninstall.sh failed for %s with code %d", module_id.c_str(), uninstall_rc);
        }
        std::error_code error;
        std::filesystem::remove_all(std::string(MODULE_CONFIG_DIR) + module_id, error);
        if (error) {
            LOGW("Failed to remove config for %s: %s", module_id.c_str(), error.message().c_str());
        }
        std::filesystem::remove_all(module, error);
        if (error) {
            LOGW("Failed to remove module %s: %s", module_id.c_str(), error.message().c_str());
            continue;
        }
        LOGI("Removed module %s", module_id.c_str());
    }
    return 0;
}

int disable_all_modules() {
    return mark_all_modules(DISABLE_FILE_NAME);
}

int handle_updated_modules() {
    // Check modules_update directory and move updated modules
    const std::string update_dir = std::string(ADB_DIR) + "modules_update/";
    DIR* dir = opendir(update_dir.c_str());
    if (!dir)
        return errno == ENOENT ? 0 : 1;
    int result = 0;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.')
            continue;
        const std::string src = update_dir + entry->d_name;
        if (!is_module_directory(src))
            continue;

        const std::string dst = std::string(MODULE_DIR) + entry->d_name;
        const bool disabled = file_exists(dst + "/" + DISABLE_FILE_NAME);
        const bool removed = file_exists(dst + "/" + REMOVE_FILE_NAME);

        // Remove old module if exists
        if (file_exists(dst)) {
            std::error_code remove_error;
            std::filesystem::remove_all(dst, remove_error);
            if (remove_error) {
                LOGW("Failed to remove old module %s: %s", dst.c_str(),
                     remove_error.message().c_str());
                result = 1;
                break;
            }
        }

        // Move updated module
        if (rename(src.c_str(), dst.c_str()) == 0) {
            if (removed) {
                if (!ensure_file_exists(dst + "/" + REMOVE_FILE_NAME))
                    LOGW("Failed to preserve removal flag for %s", dst.c_str());
            } else if (disabled) {
                if (!ensure_file_exists(dst + "/" + DISABLE_FILE_NAME))
                    LOGW("Failed to preserve disabled flag for %s", dst.c_str());
            }
            LOGI("Updated module: %s", entry->d_name);
        } else {
            LOGE("Failed to update module: %s", entry->d_name);
            result = 1;
            break;
        }
    }

    closedir(dir);
    return result;
}

namespace {

class SigchldBlock {
public:
    SigchldBlock() = default;
    SigchldBlock(const SigchldBlock&) = delete;
    SigchldBlock& operator=(const SigchldBlock&) = delete;
    SigchldBlock(SigchldBlock&&) = delete;
    SigchldBlock& operator=(SigchldBlock&&) = delete;

    ~SigchldBlock() {
        if (blocked_ && !restore())
            LOGW("Failed to restore signal mask: %s", strerror(errno));
    }

    bool block() {
        sigemptyset(&set_);
        sigaddset(&set_, SIGCHLD);
        blocked_ = sigprocmask(SIG_BLOCK, &set_, &previous_) == 0;
        return blocked_;
    }

    [[nodiscard]] bool restore() const {
        return sigprocmask(SIG_SETMASK, &previous_, nullptr) == 0;
    }

    int wait_until(pid_t pid, std::chrono::steady_clock::time_point deadline, int& status) const {
        for (;;) {
            const pid_t result = waitpid(pid, &status, WNOHANG);
            if (result == pid)
                return 1;
            if (result < 0) {
                if (errno == EINTR)
                    continue;
                return -1;
            }

            const auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining <= std::chrono::steady_clock::duration::zero())
                return 0;
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(remaining);
            const auto nanoseconds =
                std::chrono::duration_cast<std::chrono::nanoseconds>(remaining - seconds);
            const timespec timeout{static_cast<time_t>(seconds.count()),
                                   static_cast<long>(nanoseconds.count())};
            // Keep SIGCHLD blocked between waitpid and sigtimedwait to avoid lost wakeups.
            if (sigtimedwait(&set_, nullptr, &timeout) < 0) {
                if (errno == EAGAIN)
                    return 0;
                if (errno != EINTR)
                    return -1;
            }
        }
    }

private:
    sigset_t set_{};
    sigset_t previous_{};
    bool blocked_{};
};

}  // namespace

int run_script(const std::string& script, ScriptWait wait, const std::string& module_id,
               const char* extra_env_name, const char* extra_env_value, bool hot_install,
               ScriptExitPolicy exit_policy, std::string* error, ScriptContext context) {
    if (!file_exists(script))
        return 0;

    const auto fail = [&](const char* action, int code) {
        const std::string message = std::string(action) + " " + script + ": " + strerror(code);
        LOGE("%s", message.c_str());
        if (error && error->empty())
            *error = message;
        return -1;
    };
    const auto completed = [&](int status) {
        const int result = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (result != 0) {
            const std::string message =
                script + (WIFEXITED(status) ? " exited with status " : " terminated by signal ") +
                std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
            LOGW("%s", message.c_str());
            if (exit_policy == ScriptExitPolicy::RequireSuccess && error && error->empty())
                *error = message;
        }
        // KernelSU boot stages wait for completion without requiring a zero exit status.
        return exit_policy == ScriptExitPolicy::ObserveExit ? 0 : result;
    };

    LOGI("Running script: %s", script.c_str());

    // Use busybox for script execution (like Rust version)
    std::string busybox = BUSYBOX_PATH;
    if (!file_exists(busybox)) {
        LOGW("Busybox not found at %s, falling back to /system/bin/sh", BUSYBOX_PATH);
        busybox = "/system/bin/sh";
    }

    // Get the script's directory for current_dir
    std::string script_dir = script.substr(0, script.find_last_of('/'));
    if (script_dir.empty())
        script_dir = "/";

    // Prepare all environment variable values BEFORE fork
    // to avoid calling C++ library functions in child process
    const CommonScriptEnv common_env = build_common_script_env();

    if (!module_id.empty() && !validate_module_id(module_id)) {
        LOGW("Invalid module ID '%s' for script '%s'; running without KSU_MODULE",
             module_id.c_str(), script.c_str());
    }

    // Make copies of string data that child process will use
    const char* busybox_path = busybox.c_str();
    const char* script_path = script.c_str();
    const char* script_dir_path = script_dir.c_str();
    const char* module_id_cstr = validate_module_id(module_id) ? module_id.c_str() : "";
    const char* extra_env_name_cstr = extra_env_name;
    const char* extra_env_value_cstr = extra_env_value;

    SigchldBlock sigchld;
    if (!sigchld.block())
        return fail("Cannot block SIGCHLD for", errno);

    // Rust's Command::spawn waits for pre_exec and exec through an internal
    // CLOEXEC error pipe. Mirror that behavior: the parent must not return to
    // init until the child has detached, switched cgroups, and entered exec.
    int exec_status_pipe[2] = {-1, -1};
    if (pipe2(exec_status_pipe, O_CLOEXEC) != 0)
        return fail("Cannot create exec status pipe for", errno);

    const pid_t pid = fork();
    if (pid == 0) {
        close(exec_status_pipe[0]);

        if (!sigchld.restore()) {
            const int child_errno = errno;
            ssize_t ignored;
            do {
                ignored = write(exec_status_pipe[1], &child_errno, sizeof(child_errno));
            } while (ignored < 0 && errno == EINTR);
            _exit(127);
        }

        if (hot_install) {
            const int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            int setup_error = null_fd < 0 ? errno : 0;
            if (null_fd >= 0) {
                if (dup2(null_fd, STDIN_FILENO) < 0)
                    setup_error = errno;
                if (null_fd != STDIN_FILENO)
                    close(null_fd);
                else if (fcntl(STDIN_FILENO, F_SETFD, 0) < 0)
                    setup_error = errno;
            }
            struct sigaction action{};
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
            action.sa_handler = SIG_IGN;
            sigemptyset(&action.sa_mask);
            if (setup_error == 0 && sigaction(SIGPIPE, &action, nullptr) != 0)
                setup_error = errno;
            if (setup_error == 0 && !switch_mnt_ns(1))
                setup_error = errno != 0 ? errno : EIO;
            if (setup_error != 0) {
                ssize_t ignored;
                do {
                    ignored = write(exec_status_pipe[1], &setup_error, sizeof(setup_error));
                } while (ignored < 0 && errno == EINTR);
                _exit(127);
            }
        }

        if (context == ScriptContext::Module) {
            detach_process_group(true);
            switch_cgroups();
        }
        if (context != ScriptContext::Inherit) {
            if (chdir(script_dir_path) != 0) {
                const int child_errno = errno;
                ssize_t ignored;
                do {
                    ignored = write(exec_status_pipe[1], &child_errno, sizeof(child_errno));
                } while (ignored < 0 && errno == EINTR);
                _exit(127);
            }
        }

        apply_common_script_env(common_env, module_id_cstr, context == ScriptContext::Module);
        if (extra_env_name_cstr != nullptr && extra_env_value_cstr != nullptr) {
            setenv(extra_env_name_cstr, extra_env_value_cstr, 1);
        }

        // Execute with busybox sh
        execl(busybox_path, "sh", script_path, nullptr);

        const int child_errno = errno;
        ssize_t ignored;
        do {
            ignored = write(exec_status_pipe[1], &child_errno, sizeof(child_errno));
        } while (ignored < 0 && errno == EINTR);
        _exit(127);
    }

    const int fork_error = errno;
    close(exec_status_pipe[1]);

    if (pid < 0) {
        close(exec_status_pipe[0]);
        return fail("Cannot fork for", fork_error);
    }

    int child_errno = 0;
    ssize_t received;
    do {
        received = read(exec_status_pipe[0], &child_errno, sizeof(child_errno));
    } while (received < 0 && errno == EINTR);
    const int receive_error = errno;
    close(exec_status_pipe[0]);

    if (received > 0) {
        int ignored_status;
        while (waitpid(pid, &ignored_status, 0) < 0 && errno == EINTR) {
        }
        return fail("Cannot exec", child_errno);
    }
    if (received < 0)
        return fail("Cannot receive exec status for", receive_error);

    if (wait.mode == ScriptWait::Mode::Until) {
        if (wait.deadline <= std::chrono::steady_clock::now())
            return 0;
        int status = 0;
        const int result = sigchld.wait_until(pid, wait.deadline, status);
        if (result < 0)
            return fail("Cannot wait for", errno);
        if (result == 0) {
            LOGW("Timed out waiting for script: %s", script.c_str());
            return hot_install ? ETIMEDOUT : 0;
        }
        return completed(status);
    }

    if (wait.mode == ScriptWait::Mode::Forever) {
        int status;
        pid_t waited;
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0)
            return fail("Cannot wait for", errno);
        return completed(status);
    }

    return 0;
}

int exec_stage_script(const std::string& stage, ScriptWait wait, std::string* error) {
    DIR* dir = opendir(MODULE_DIR);
    if (!dir) {
        if (errno != ENOENT && error && error->empty())
            *error = std::string("Cannot enumerate modules for ") + stage + ": " + strerror(errno);
        return errno == ENOENT ? 0 : 1;
    }
    int result = 0;

    std::error_code path_error;
    const auto metamodule_path = std::filesystem::canonical(get_metamodule_path_impl(), path_error);
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.')
            continue;
        const std::string module_id = entry->d_name;
        const std::string module_path = std::string(MODULE_DIR) + module_id;
        if (!is_module_directory(module_path))
            continue;

        std::error_code module_error;
        if (!metamodule_path.empty() &&
            std::filesystem::canonical(module_path, module_error) == metamodule_path &&
            !module_error)
            continue;

        // Skip disabled modules
        if (file_exists(module_path + "/" + DISABLE_FILE_NAME))
            continue;

        // Skip modules marked for removal
        if (file_exists(module_path + "/" + REMOVE_FILE_NAME))
            continue;

        // Run stage script with module_id for KSU_MODULE env var
        std::string script;
        script.reserve(module_path.size() + 1U + stage.size() + 3U);
        script += module_path;
        script += "/";
        script += stage;
        script += ".sh";
        if (run_script(script, wait, module_id, nullptr, nullptr, false,
                       ScriptExitPolicy::ObserveExit, error) != 0) {
            result = 1;
            break;
        }
    }

    closedir(dir);
    return result;
}

int exec_common_scripts(const std::string& stage_dir, ScriptWait wait, std::string* error) {
    const std::string dir_path = std::string(ADB_DIR) + stage_dir + "/";
    DIR* dir = opendir(dir_path.c_str());
    if (!dir) {
        if (errno != ENOENT && error && error->empty())
            *error = "Cannot enumerate " + dir_path + ": " + strerror(errno);
        return errno == ENOENT ? 0 : 1;
    }
    int result = 0;

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
            continue;
        const std::string script = dir_path + entry->d_name;
        if (!is_executable_file(script))
            continue;

        if (run_script(script, wait, "", nullptr, nullptr, false, ScriptExitPolicy::ObserveExit,
                       error) != 0) {
            result = 1;
            break;
        }
    }

    closedir(dir);
    return result;
}

int load_sepolicy_rule() {
    DIR* dir = opendir(MODULE_DIR);
    if (!dir)
        return 0;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.')
            continue;
        const std::string module_path = std::string(MODULE_DIR) + entry->d_name;
        if (!is_module_directory(module_path))
            continue;

        if (file_exists(module_path + "/" + DISABLE_FILE_NAME) ||
            file_exists(module_path + "/" + REMOVE_FILE_NAME))
            continue;

        const std::string rule_file = module_path + "/sepolicy.rule";
        if (!file_exists(rule_file))
            continue;

        // Read and apply rules
        const auto content = read_file(rule_file);
        if (!content)
            continue;
        std::string all_rules;
        for_each_line(*content, [&all_rules](std::string_view line) {
            line = trim_view(line);
            if (line.empty() || line[0] == '#')
                return;
            all_rules.append(line);
            all_rules += '\n';
        });

        if (!all_rules.empty()) {
            LOGI("Applying sepolicy rules from %s", entry->d_name);
            const int ret = sepolicy_live_patch(all_rules);
            if (ret != 0) {
                LOGW("Failed to apply some sepolicy rules from %s", entry->d_name);
            }
        }
    }

    closedir(dir);
    return 0;
}

int load_system_prop() {
    DIR* dir = opendir(MODULE_DIR);
    if (!dir)
        return errno == ENOENT ? 0 : 1;

#if !defined(RESETPROP_ALONE_AVAILABLE) || !RESETPROP_ALONE_AVAILABLE
    // Only relevant without the built-in: the fallback path below execs this binary.
    if (!file_exists(RESETPROP_PATH)) {
        LOGW("resetprop not found at %s, skipping system.prop loading", RESETPROP_PATH);
        closedir(dir);
        return 1;
    }
#endif  // #if !defined(RESETPROP_ALONE_AVAILABLE) ...

    int result = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.')
            continue;
        const std::string module_path = std::string(MODULE_DIR) + entry->d_name;
        if (!is_module_directory(module_path))
            continue;

        if (file_exists(module_path + "/" + DISABLE_FILE_NAME) ||
            file_exists(module_path + "/" + REMOVE_FILE_NAME))
            continue;

        const std::string prop_file = module_path + "/system.prop";
        if (!file_exists(prop_file))
            continue;

        LOGI("Loading system.prop from %s", entry->d_name);

        const bool read_ok =
            for_each_file_line(prop_file.c_str(), [&result](std::string_view line) {
                line = trim_view(line);
                if (line.empty() || line.front() == '#')
                    return true;
                const auto equal = line.find('=');
                if (equal == std::string_view::npos)
                    return true;
                const std::string key(trim_view(line.substr(0, equal)));
                const std::string value(trim_view(line.substr(equal + 1)));
                if (key.empty())
                    return true;

#if defined(RESETPROP_ALONE_AVAILABLE) && RESETPROP_ALONE_AVAILABLE
                std::array<char*, 6> argv_c = {
                    const_cast<char*>("resetprop"),   const_cast<char*>("-n"),
                    const_cast<char*>("--"),          const_cast<char*>(key.c_str()),
                    const_cast<char*>(value.c_str()), nullptr,
                };
                result = resetprop_main(5, argv_c.data());
#else
            result = exec_command({RESETPROP_PATH, "-n", "--", key, value}).exit_code;
#endif  // #if defined(RESETPROP_ALONE_AVAILABLE) ...
                return result == 0;
            });
        if (!read_ok || result != 0) {
            LOGW("Failed to load properties from %s", prop_file.c_str());
            result = 1;
            break;
        }
    }

    closedir(dir);
    return result;
}

std::map<std::string, std::vector<std::string>> get_managed_features() {
    std::map<std::string, std::vector<std::string>> managed_features_map;
    const auto all_configs = module_config::load_all();
    if (all_configs.empty()) {
        return managed_features_map;
    }

    const std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(MODULE_DIR), closedir);
    if (!dir) {
        return managed_features_map;
    }

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir.get())) != nullptr) {
        if (entry->d_name[0] == '.')
            continue;
        const std::string module_id = entry->d_name;
        const auto config_it = all_configs.find(module_id);
        if (config_it == all_configs.end())
            continue;
        const std::string module_path = std::string(MODULE_DIR) + module_id;
        if (!is_module_directory(module_path))
            continue;

        // Check if module is active (not disabled/removed)
        if (file_exists(module_path + "/disable"))
            continue;
        if (file_exists(module_path + "/remove"))
            continue;

        std::vector<std::string> feature_list = extract_managed_features(config_it->second);
        if (!feature_list.empty()) {
            managed_features_map.emplace(module_id, std::move(feature_list));
        }
    }

    return managed_features_map;
}

}  // namespace ksud
