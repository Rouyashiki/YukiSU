#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/types.h>
#include <yukiconnector.hpp>

namespace yukizygisk::connector {

void configure_host_services() noexcept;
bool ensure_initialized() noexcept;

#if YUKICONNECTOR_HAS_LINKER
bool attach_linker(yukilinker_c_runtime *linker,
                   const yukilinker_c_image_observer_services *host_observer =
                       nullptr) noexcept;
bool detach_linker() noexcept;
bool has_linker() noexcept;
#if YUKICONNECTOR_HAS_PLT
bool plt_image_from_id(yukilinker_c_image_id id,
                       yukiplt_c_image *out_image) noexcept;
#endif
#else
inline bool has_linker() noexcept { return false; }
#endif

bool enable_atfork(const yukiconnector_c_fork_dispatcher *dispatcher,
                   int *out_errno = nullptr) noexcept;
bool disable_atfork() noexcept;
bool fork_ready() noexcept;
bool shutdown() noexcept;
bool trim_idle_storage() noexcept;

#if YUKICONNECTOR_HAS_PLT
bool shutdown_stealth() noexcept;
pid_t fork_process(
    pid_t (*original)(),
    void (*after_child_before_maps)(void *user) noexcept = nullptr,
    void *user = nullptr) noexcept;
#endif

#if YUKICONNECTOR_HAS_IHOOK
void *install_direct(void *target, void *replacement,
                     yukiihook_c_hook **out_hook,
                     bool prefer_relative = false) noexcept;
bool uninstall_direct(yukiihook_c_hook **hook_slot,
                      uint32_t unhook_mode) noexcept;

bool chain_hook(void *target, void *handler, void **out_original,
                bool prefer_relative, const char **out_reason) noexcept;
bool chain_unhook(
    void *target, void *handler,
    uint32_t unhook_mode = YUKIIHOOK_C_UNHOOK_RESTORE_BYTES) noexcept;

bool single_threaded_process() noexcept;
bool drain_and_check_idle(bool single_threaded) noexcept;
#endif

#if YUKICONNECTOR_HAS_IHOOK
int32_t enumerate_image_symbols(const yukiihook_c_image_view &view,
                                uint32_t resolve_flags,
                                yukiihook_c_symbol_visit_fn visitor,
                                void *user_data,
                                yukiconnector_c_error_info &error) noexcept;
#endif

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
void *resolve_image_dynsym(const yukiplt_c_image &image, const char *path,
                           const char *sym_name) noexcept;
#endif

} // namespace yukizygisk::connector
