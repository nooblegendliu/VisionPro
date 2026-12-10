#include "communication_loopback.hpp"
#include "../../source/infrastructure/vendor_plc.hpp"
#include "../../source/infrastructure/modbus_serial.hpp"
#include <array>
#include <charconv>
#include <future>
#include <iostream>
#include <utility>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Bytes=std::vector<std::uint8_t>;
Bytes unhex(std::string_view s)
{
    Bytes b;
    for(std::size_t i=0;i<s.size();i+=2){unsigned n{};std::from_chars(s.data()+i,s.data()+i+2,n,16);b.push_back(static_cast<std::uint8_t>(n));}
    return b;
}
// Fixed request and response bytes for read 0x1234, write 0xab12 and a device rejection.
// Handshakes and serial confirmations are separate exchanges of the same operation.
struct Exchange {std::string_view request,reply;};
struct Fixture {std::string_view id,area;std::vector<std::vector<Exchange>> commands;};
const Fixture fixtures[]{
    {"visionpro.melsec.3e.binary.tcp","D", {{{"500000ffff03000c001000010400000a0000a80100","d00000ffff0300040000003412"}},{{"500000ffff03000e001000011400000a0000a8010012ab","d00000ffff030002000000"}},{{"500000ffff03000c001000010400000a0000a80100","d00000ffff0300020051c0"}}}},
    {"visionpro.melsec.3e.binary.udp","D", {{{"500000ffff03000c001000010400000a0000a80100","d00000ffff0300040000003412"}},{{"500000ffff03000e001000011400000a0000a8010012ab","d00000ffff030002000000"}},{{"500000ffff03000c001000010400000a0000a80100","d00000ffff0300020051c0"}}}},
    {"visionpro.melsec.3e.ascii.tcp","D", {{{"353030303030464630334646303030303138303031303034303130303030442a30303030313030303031","4430303030304646303346463030303030383030303031323334"}},{{"353030303030464630334646303030303143303031303134303130303030442a3030303031303030303141423132","44303030303046463033464630303030303430303030"}},{{"353030303030464630334646303030303138303031303034303130303030442a30303030313030303031","44303030303046463033464630303030303443303531"}}}},
    {"visionpro.melsec.3e.ascii.udp","D", {{{"353030303030464630334646303030303138303031303034303130303030442a30303030313030303031","4430303030304646303346463030303030383030303031323334"}},{{"353030303030464630334646303030303143303031303134303130303030442a3030303031303030303141423132","44303030303046463033464630303030303430303030"}},{{"353030303030464630334646303030303138303031303034303130303030442a30303030313030303031","44303030303046463033464630303030303443303531"}}}},
    {"visionpro.melsec.fx1.serial","D", {{{"0530314646575230443030313030313243","023031464631323334034241"},{"0630314646",""}},{{"053031464657573044303031303031414231323137","0630314646"}},{{"0530314646575230443030313030313243","15303146463036"}}}},
    {"visionpro.melsec.fx4.serial","D", {{{"05303146465752304430303130303132430d0a","0230314646313233340342410d0a"},{"06303146460d0a",""}},{{"0530314646575730443030313030314142313231370d0a","06303146460d0a"}},{{"05303146465752304430303130303132430d0a","153031464630360d0a"}}}},
    {"visionpro.omron.hostlink.serial","DM", {{{"4030315244303031303030303135372a0d","403031524430303132333435332a0d"}},{{"4030315744303031304142313235332a0d","4030315744303035322a0d"}},{{"4030315244303031303030303135372a0d","4030315244313535332a0d"}}}},
    {"visionpro.panasonic.mewtocol.serial","DT", {{{"253031235244443030303130303030313035350d","2530312452443334313231320d"}},{{"25303123574444303030313030303031303132414235300d","25303124574431330d"}},{{"253031235244443030303130303030313035350d","25303121343030310d"}}}},
    {"visionpro.yokogawa.pclink.ascii.tcp","D", {{{"30315752444430303031302c30310d0a","31314f4b313233340d0a"}},{{"30315757524430303031302c30312c414231320d0a","31314f4b0d0a"}},{{"30315752444430303031302c30310d0a","3131455230310d0a"}}}},
    {"visionpro.yokogawa.pclink.binary.tcp","D", {{{"1101000800040000000a0001","910000021234"}},{{"1201000a00040000000a0001ab12","92000000"}},{{"1101000800040000000a0001","91010000"}}}},
    {"visionpro.melsec.3c.serial","D", {{{"02463930313030464630303034303130303030442a30303030313030303031033034","02463930313030464630305141434b31323334033139"}},{{"02463930313030464630303134303130303030442a3030303031303030303141423132034542","02463930313030464630305141434b03"}},{{"02463930313030464630303034303130303030442a30303030313030303031033034","0246393031303046463030514e414b4330353103"}}}},
    {"visionpro.melsec.4c.serial","D", {{{"10021200f80100ffff030000010400000a0000a8010010034334","10020e00f80100ffff030000ffff0000341210033443"}},{{"10021400f80100ffff030000011400000a0000a8010012ab10033933","10020c00f80100ffff030000ffff000010033034"}},{{"10021200f80100ffff030000010400000a0000a8010010034334","10020c00f80100ffff030000ffff51c010033135"}}}},
    {"visionpro.omron.fins.udp","DM", {{{"80000200010000010001010182000a000001","c0000200010000010001010100001234"}},{{"80000200010000010002010282000a000001ab12","c000020001000001000201020000"}},{{"80000200010000010003010182000a000001","c000020001000001000301010001"}}}},
    {"visionpro.omron.fins.tcp","DM", {{{"46494e530000000c000000000000000000000000","46494e530000001000000001000000000000000100000002"},{"46494e530000001a000000020000000080000200020000010001010182000a000001","46494e53000000180000000200000000c0000200010000020001010100001234"}},{{"46494e530000001c000000020000000080000200020000010002010282000a000001ab12","46494e53000000160000000200000000c000020001000002000201020000"}},{{"46494e530000001a000000020000000080000200020000010003010182000a000001","46494e53000000160000000200000000c000020001000002000301010001"}}}},
    {"visionpro.logix.cip.tcp","AB", {{{"65000400000000000000000001000000000000000000000001000000","65000400214365870000000001000000000000000000000001000000"},{"6f001c002143658700000000010000000000000000000000000000000000020000000000b2000c004c049102414229000a000100","6f0018002143658700000000010000000000000000000000000000000000020000000000b2000800cc000000c7003412"}},{{"6f0020002143658700000000020000000000000000000000000000000000020000000000b20010004d049102414229000a00c700010012ab","6f0014002143658700000000020000000000000000000000000000000000020000000000b2000400cd000000"}},{{"6f001c002143658700000000030000000000000000000000000000000000020000000000b2000c004c049102414229000a000100","6f0014002143658700000000030000000000000000000000000000000000020000000000b2000400cc000500"}}}}
};
void check_codec(const Fixture& f)
{
    using namespace visionpro::infrastructure::detail;
    VendorSession session;
    auto addr=PlcAddressItem{take(IdFactory::generate<PlcAddressId>()),"Fixture",PlcFunction::ReadHolding,10};
    addr.area=f.area;
    for(unsigned i=0;i<3;++i){
        Bytes reply;std::size_t step{};
        bool handled{};
        VendorIo io{
            [&](std::span<const std::uint8_t> req)->Result<std::monostate>{
                check(step<f.commands[i].size(),"Unexpected additional request");
                const auto& [request,response]=f.commands[i][step++];
                check(std::ranges::equal(req,unhex(request)),"Request differed from fixed protocol sample");
                check(reply.empty(),"PLC had unread reply bytes");
                reply=unhex(response);return std::monostate{};
            },
            [&](std::span<std::uint8_t> target)->Result<std::monostate>{
                check(target.size()<=reply.size(),"Decoder read beyond fixture");
                std::copy_n(reply.begin(),target.size(),target.begin());reply.erase(reply.begin(),reply.begin()+target.size());
                return std::monostate{};
            },
            [&]()->Result<Bytes>{return std::exchange(reply,{});},handled};
        auto payload=i==1?Bytes{0xab,0x12}:Bytes{};
        auto result=vendor_plc_transaction(io,session,f.id,static_cast<std::uint16_t>(i+1),1,addr,payload,1);
        if(i==2)check(std::holds_alternative<Diagnostic>(result)&&handled,"Expected protocol rejection");
        else check(take(result)==(i==1?Bytes{}:Bytes{0x12,0x34}),"Wrong returned data");
        check(step==f.commands[i].size()&&reply.empty(),"Incomplete protocol exchange");
    }
}
void network(const Fixture& f)
{
    Listener server;
    auto device=server.resource(f.id);
    PlcAddressItem read{take(IdFactory::generate<PlcAddressId>()),"read",PlcFunction::ReadHolding,10};
    read.area=f.area;
    auto write=read;write.id=take(IdFactory::generate<PlcAddressId>());write.function=PlcFunction::WriteSingle;
    std::get<DeviceResource>(device.location).configuration=take(communication_config(
        "127.0.0.1",ntohs(server.address.sin_port),1,CommunicationSettings{},std::vector{read,write}));
    auto lease=take(open_communication(device));take(lease->connect());
    auto monitor=lease->monitor();
    auto task=std::async(std::launch::async,[&]{
        auto client=server.accept_client();
        for(const auto& op:f.commands)for(const auto& exchange:op){
            auto expected=unhex(exchange.request);Bytes actual(expected.size());receive(client,actual);
            check(actual==expected,"Wire request mismatch");
            auto answer=unhex(exchange.reply);
            if(!answer.empty())check(::send(client.value,reinterpret_cast<char*>(answer.data()),static_cast<int>(answer.size()),0)==answer.size(),"Test response failed");
        }
    });
    auto borrowed=lease->borrow("second node",std::vector{read,write});
    check(take(lease->read_register(read,1s))==0x1234,"TCP read mismatch");
    take(borrowed->write_plc(write,std::int64_t{0xab12},1s));
    check(std::holds_alternative<Diagnostic>(lease->read_register(read,1s)),"TCP device error ignored");
    task.get();check(!server.has_client(),"Extra PLC client created");
    bool traced=false;
    for(const auto& record:monitor->take().records){
        if(record->plc_data)traced=record->bytes==unhex(f.commands.front().back().reply) &&
            std::ranges::equal(record->plc_data->slice(read,1),std::array{0x12,0x34});
    }
    check(traced,"Vendor trace lost original reply or decoded register payload");
}
void udp_network(const Fixture& f)
{
    auto bound=[](const Socket& peer){
        sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        check(::bind(peer.value,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0,"UDP bind");
        int size=sizeof(addr);check(getsockname(peer.value,reinterpret_cast<sockaddr*>(&addr),&size)==0,"UDP local port");
        return ntohs(addr.sin_port);
    };
    Socket peer(::socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP));
    const auto peer_port=bound(peer);
    const DWORD timeout=2000;setsockopt(peer.value,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&timeout),sizeof(timeout));
    unsigned short local_port{};
    {Socket reserved(::socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP));local_port=bound(reserved);}
    PlcAddressItem read{take(IdFactory::generate<PlcAddressId>()),"read",PlcFunction::ReadHolding,10};
    read.area=f.area;
    auto write=read;write.id=take(IdFactory::generate<PlcAddressId>());write.function=PlcFunction::WriteSingle;
    CommunicationEndpoint endpoint{"127.0.0.1",peer_port,1,CommunicationSettings{}};
    endpoint.addresses=std::vector{read,write};
    endpoint.transport.kind=CommunicationTransportKind::Udp;endpoint.transport.local_port=local_port;
    ResourceDefinition device{take(IdFactory::generate<ResourceId>()),"UDP PLC",ResourceKind::Device,
        DeviceResource{take(SchemaIdFactory::parse<SchemaId>(f.id)),take(communication_config(endpoint))}};
    auto lease=take(open_communication(device));take(lease->connect());
    auto task=std::async(std::launch::async,[&]{
        for(const auto& op:f.commands)for(const auto& exchange:op){
            std::array<std::uint8_t,1024> packet{};sockaddr_in from{};int size=sizeof(from);
            int n=recvfrom(peer.value,reinterpret_cast<char*>(packet.data()),static_cast<int>(packet.size()),0,reinterpret_cast<sockaddr*>(&from),&size);
            check(n>0 && ntohs(from.sin_port)==local_port && std::ranges::equal(std::span{packet}.first(n),unhex(exchange.request)),"UDP request or source endpoint mismatch");
            auto answer=unhex(exchange.reply);
            check(sendto(peer.value,reinterpret_cast<const char*>(answer.data()),static_cast<int>(answer.size()),0,
                reinterpret_cast<sockaddr*>(&from),sizeof(from))==answer.size(),"UDP response failed");
        }
    });
    auto borrowed=lease->borrow("second node",endpoint.addresses);
    check(take(lease->read_register(read,1s))==0x1234,"UDP read mismatch");
    take(borrowed->write_plc(write,std::int64_t{0xab12},1s));
    check(std::holds_alternative<Diagnostic>(lease->read_register(read,1s)),"UDP device error ignored");
    task.get();
}
void serial_vectors()
{
    using namespace visionpro::infrastructure::detail;
    SerialPortSettings port;port.baud=115200;
    const auto timing=rtu_timing(port);
    check(timing.character_gap==750us && timing.frame_gap==1750us,"High-speed RTU timing");
    port.baud=9600;port.parity='E';check(rtu_timing(port).frame_gap==4011us,"Low-speed RTU timing");
    RtuReceiver packet(timing);RtuReceiver::Time begin{};
    check(packet.append(unhex("010304"),begin)&&packet.append(unhex("005c41440a42"),begin+700us),"In-frame serial fragments rejected");
    check(!packet.complete(begin+2400us)&&packet.complete(begin+2450us),"RTU silence boundary changed");
    check(take(decode_serial_modbus(packet.take(),PlcSerialMode::Rtu))==unhex("010304005c4144"),"RTU split frame did not decode");
    RtuReceiver broken(timing);
    check(broken.append(unhex("0103"),begin)&&!broken.append(unhex("04"),begin+751us),"Illegal intra-frame gap accepted");
    const Bytes data{1,3,0,0,0,2};
    check(encode_serial_modbus(data,PlcSerialMode::Rtu)==unhex("010300000002c40b"),"RTU CRC order");
    check(encode_serial_modbus(data,PlcSerialMode::Ascii)==unhex("3a30313033303030303030303246410d0a"),"ASCII LRC");
    check(take(decode_serial_modbus(unhex("010304005c41440a42"),PlcSerialMode::Rtu))==unhex("010304005c4144"),"RTU fixed response");
    check(std::holds_alternative<Diagnostic>(decode_serial_modbus(unhex("010304005c41440000"),PlcSerialMode::Rtu)),"Invalid CRC accepted");
    check(take(decode_serial_modbus(unhex("3a30313033303030303030303246410d0a"),PlcSerialMode::Ascii))==data,"ASCII input frame failed");
    check(std::holds_alternative<Diagnostic>(decode_serial_modbus(unhex("3a30313033303030303030303246420d0a"),PlcSerialMode::Ascii)),"Invalid ASCII LRC accepted");
}
}
int main()
{
    try{
        WSADATA ws{};check(WSAStartup(MAKEWORD(2,2),&ws)==0,"Winsock");
        serial_vectors();
        for(const auto& f:fixtures){try{check_codec(f);if(f.id.ends_with(".tcp"))network(f);else if(f.id.ends_with(".udp"))udp_network(f);}
            catch(const std::exception& e){throw std::runtime_error(std::string(f.id)+": "+e.what());}}
        WSACleanup();return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
