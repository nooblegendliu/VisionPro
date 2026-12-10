#pragma once
#include <visionpro/infrastructure/communication.hpp>
namespace visionpro::infrastructure::detail
{
using PlcBytes = std::vector<std::uint8_t>;
struct VendorSession
{
    std::uint64_t epoch{};
    std::uint32_t cip_session{};
    std::uint8_t fins_client{}, fins_server{};
};
struct VendorIo
{
    std::function<core::Result<std::monostate>(std::span<const std::uint8_t>)> send;
    std::function<core::Result<std::monostate>(std::span<std::uint8_t>)> read;
    std::function<core::Result<PlcBytes>()> datagram;
    bool &valid_response;
    bool establishing_session{};
    std::function<void(std::span<const std::uint8_t>)> before_read_ack{};
};
[[nodiscard]] core::Result<PlcBytes> vendor_plc_transaction(VendorIo &, VendorSession &, std::string_view adapter,
                                                            std::uint16_t sequence, std::uint8_t station,
                                                            const PlcAddressItem &, std::span<const std::uint8_t> write,
                                                            std::uint8_t client_node);
} // namespace visionpro::infrastructure::detail
