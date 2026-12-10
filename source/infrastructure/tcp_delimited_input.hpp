#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace visionpro::infrastructure::detail {

// Owned by one connection, used under its I/O lock. Reading at most one block
// ahead preserves the next receiver's bytes without an unbounded message queue.
class TcpFrameInput {
public:
    explicit TcpFrameInput(const std::vector<std::uint8_t>& delimiter)
        : delimiter_(delimiter), prefix_(delimiter.size())
    {
        // Prefix lengths preserve overlapping delimiter matches across reads.
        for (std::size_t i = 1, matched = 0; i < delimiter_.size(); ++i) {
            while (matched && delimiter_[i] != delimiter_[matched]) { matched = prefix_[matched - 1]; }
            if (delimiter_[i] == delimiter_[matched]) { ++matched; }
            prefix_[i] = matched;
        }
    }
    struct Frame {
        std::vector<std::uint8_t> bytes;
        std::size_t matched{};
        bool partial() const { return !bytes.empty(); }
    };
    enum class Result { NeedBytes, Complete, TooLong };
    [[nodiscard]] Result consume(Frame& frame, std::size_t max_payload, std::size_t& consumed)
    {
        if (delimiter_.empty()) {
            if (begin_ == end_) { return Result::NeedBytes; }
            frame.bytes.assign(buffer_.begin() + begin_, buffer_.begin() + end_);
            consumed += end_ - begin_;
            begin_ = end_;
            return Result::Complete;
        }
        while (begin_ < end_) {
            const auto byte = buffer_[begin_++];
            ++consumed;
            frame.bytes.push_back(byte);
            auto& matched = frame.matched;
            while (matched && delimiter_[matched] != byte) { matched = prefix_[matched - 1]; }
            if (delimiter_[matched] == byte) { ++matched; }
            if (frame.bytes.size() - matched > max_payload) { return Result::TooLong; }
            if (matched == delimiter_.size()) {
                frame.bytes.resize(frame.bytes.size() - matched);
                return Result::Complete;
            }
        }
        return Result::NeedBytes;
    }
    [[nodiscard]] std::span<std::uint8_t> buffer() noexcept { return buffer_; }
    void filled(std::size_t count) noexcept { begin_ = 0; end_ = count; }
    void clear() noexcept { filled(0); }
    bool buffered() const noexcept { return begin_ < end_; }
private:
    std::vector<std::uint8_t> delimiter_;
    std::vector<std::size_t> prefix_;
    std::array<std::uint8_t, 4096> buffer_;
    std::size_t begin_{}, end_{};
};
}
