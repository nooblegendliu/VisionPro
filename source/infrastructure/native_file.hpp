#pragma once

#include <windows.h>

#include <utility>

namespace visionpro::infrastructure::detail {

class NativeFile final {
public:
    explicit NativeFile(HANDLE handle) noexcept : handle_(handle) {}
    NativeFile(const NativeFile&) = delete;
    NativeFile& operator=(const NativeFile&) = delete;
    ~NativeFile() { if (valid()) { CloseHandle(handle_); } }

    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(handle_, INVALID_HANDLE_VALUE); }

private:
    HANDLE handle_;
};

} // namespace visionpro::infrastructure::detail
