#pragma once

#include <string_view>
#include <array>

namespace visionpro::core {

constexpr bool is_byte_communication_adapter(std::string_view id) noexcept
{
    return id == "visionpro.tcp" || id == "visionpro.tcp.server" || id == "visionpro.udp" ||
        id == "visionpro.serial" || id == "visionpro.controller.simulated";
}

struct PlcAdapterDescriptor { std::string_view id, label; unsigned port; };
inline constexpr std::array plc_vendor_adapters{
    PlcAdapterDescriptor{"visionpro.melsec.3e.binary.tcp","三菱 MC 3E · 二进制 TCP",5000},
    PlcAdapterDescriptor{"visionpro.melsec.3e.ascii.tcp","三菱 MC 3E · ASCII TCP",5000},
    PlcAdapterDescriptor{"visionpro.melsec.3e.binary.udp","三菱 MC 3E · 二进制 UDP",5000},
    PlcAdapterDescriptor{"visionpro.melsec.3e.ascii.udp","三菱 MC 3E · ASCII UDP",5000},
    PlcAdapterDescriptor{"visionpro.melsec.3c.serial","三菱 MC 3C · 格式 3",0},
    PlcAdapterDescriptor{"visionpro.melsec.4c.serial","三菱 MC 4C · 格式 5",0},
    PlcAdapterDescriptor{"visionpro.melsec.fx1.serial","三菱 FX · 格式 1",0},
    PlcAdapterDescriptor{"visionpro.melsec.fx4.serial","三菱 FX · 格式 4",0},
    PlcAdapterDescriptor{"visionpro.omron.fins.tcp","欧姆龙 FINS TCP",9600},
    PlcAdapterDescriptor{"visionpro.omron.fins.udp","欧姆龙 FINS UDP",9600},
    PlcAdapterDescriptor{"visionpro.omron.hostlink.serial","欧姆龙 Host Link C 模式",0},
    PlcAdapterDescriptor{"visionpro.panasonic.mewtocol.serial","松下 MEWTOCOL-COM",0},
    PlcAdapterDescriptor{"visionpro.yokogawa.pclink.ascii.tcp","横河 PC Link · ASCII",12289},
    PlcAdapterDescriptor{"visionpro.yokogawa.pclink.binary.tcp","横河 PC Link · 二进制",12289},
    PlcAdapterDescriptor{"visionpro.logix.cip.tcp","Rockwell Logix · CIP 标签",44818}
};
constexpr bool is_plc_communication_adapter(std::string_view id) noexcept
{
    for (const auto& entry : plc_vendor_adapters) { if (entry.id == id) return true; }
    return id == "visionpro.modbus.tcp" || id == "visionpro.modbus.serial";
}

} // namespace visionpro::core
