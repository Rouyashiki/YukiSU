#pragma once

#include <string_view>
#include <utility>
#include <yukiplt.hpp>

namespace yukizygisk {

inline yukiplt::Error
plt_storage_error(yukiplt::detail::SmallVecStatus status) noexcept {
  using Status = yukiplt::detail::SmallVecStatus;
  if (status == Status::kOk)
    return {};
  return yukiplt::Error::Make(status == Status::kOutOfMemory
                                  ? yukiplt::ErrorCode::kOutOfMemory
                                  : yukiplt::ErrorCode::kIntegerOverflow);
}

inline yukiplt::Result<yukiplt::NamedImage>
copy_plt_image(yukiplt::ImageView image, std::string_view path) noexcept {
  yukiplt::NamedImage copy{image, {}};
  if (auto error = plt_storage_error(copy.path.try_assign(path)))
    return error;
  return copy;
}

inline yukiplt::Result<yukiplt::NamedImage>
copy_plt_image(const yukiplt::NamedImage &source) noexcept {
  return copy_plt_image(source.image, source.path);
}

using PltImports = decltype(yukiplt::FunctionImportSnapshot::imports);

inline yukiplt::Error
append_plt_import(PltImports &imports, yukiplt::FunctionImport &&row) noexcept {
  return plt_storage_error(imports.try_push_back(std::move(row)));
}

} // namespace yukizygisk
