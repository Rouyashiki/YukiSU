// Linux YukiPLT unit tests isolate the dispatcher from Android loader
// operations. The Native integration runner separately links the production SDK
// adapter.
#include "linker_runtime.hpp"
#include <unistd.h>

namespace yukizygisk::linker {
void prepare_fork_local() noexcept {}
void after_fork_parent_local() noexcept {}
void after_fork_child_local() noexcept {}
Library::~Library() = default;
Library::Library(Library &&other) noexcept : state_(other.state_) {
  other.state_ = nullptr;
}
Library &Library::operator=(Library &&other) noexcept {
  if (this != &other) {
    state_ = other.state_;
    other.state_ = nullptr;
  }
  return *this;
}
PremapOutcome Library::premap(int, const char *, int, bool, bool, int,
                              int (*)(int)) noexcept {
  return PremapOutcome::Failed;
}
bool Library::activate() noexcept { return false; }
bool Library::is_premapped() const noexcept { return false; }
bool Library::owns_image(const PrivateImage *,
                         const yukiplt::ImageView &) const noexcept {
  return false;
}
Execution::Execution(const Library &, bool admitted) noexcept
    : active_(admitted) {}
Execution::~Execution() = default;
PrivateImage::~PrivateImage() = default;
yukiplt::Result<PrivateImagePtr> private_image(const void *, bool) {
  return PrivateImagePtr{};
}
yukiplt::Result<PrivateImagePtr> private_image(dev_t, uint64_t,
                                               bool *ambiguous) {
  if (ambiguous)
    *ambiguous = false;
  return PrivateImagePtr{};
}
yukiplt::Result<PrivateImages> private_images() { return PrivateImages{}; }
#include "plt_batch.inc"
} // namespace yukizygisk::linker
extern "C" pid_t __real_fork() { return fork(); }
extern "C" int __real_dl_iterate_phdr(int (*callback)(dl_phdr_info *, size_t,
                                                      void *),
                                      void *data) {
  return dl_iterate_phdr(callback, data);
}
#if defined(__arm__)
#include <unwind.h>
#if defined(__ANDROID__)
extern "C" _Unwind_Ptr dl_unwind_find_exidx(_Unwind_Ptr, int *);
extern "C" _Unwind_Ptr __real_dl_unwind_find_exidx(_Unwind_Ptr pc, int *count) {
  return dl_unwind_find_exidx(pc, count);
}
#else
extern "C"
    __attribute__((weak)) _Unwind_Ptr __gnu_Unwind_Find_exidx(_Unwind_Ptr,
                                                              int *);
extern "C" _Unwind_Ptr __real_dl_unwind_find_exidx(_Unwind_Ptr pc, int *count) {
  return __gnu_Unwind_Find_exidx != nullptr ? __gnu_Unwind_Find_exidx(pc, count)
                                            : 0;
}
#endif
#endif
extern "C" void yukilinker_c_exception_after_fork_child(pid_t) {}
extern "C" bool yukilinker_c_exception_boundary_active(void) { return false; }
extern "C" bool yukilinker_c_handoff_release_dependencies(void) { return true; }
extern "C" bool yukilinker_c_handoff_adopt_anonymous_loader(uintptr_t, size_t,
                                                            void *) {
  return false;
}
