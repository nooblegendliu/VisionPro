#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace visionpro::infrastructure::detail
{
class SerialChunkInput
{
  public:
    using Clock = std::chrono::steady_clock;
    using Bytes = std::vector<std::uint8_t>;
    explicit SerialChunkInput(std::chrono::milliseconds gap) : gap_(gap)
    {
    }
    bool append(std::span<const std::uint8_t> data, Clock::time_point now, std::size_t capacity)
    {
        if (data.size() > capacity - bytes_.size())
            return false;
        bytes_.insert(bytes_.end(), data.begin(), data.end());
        last_ = now;
        return true;
    }
    std::optional<Bytes> take(Clock::time_point now)
    {
        if (bytes_.empty() || now - last_ < gap_)
            return {};
        return std::exchange(bytes_, {});
    }
    void clear()
    {
        bytes_.clear();
    }

  private:
    std::chrono::milliseconds gap_;
    Clock::time_point last_{};
    Bytes bytes_;
};
} // namespace visionpro::infrastructure::detail
