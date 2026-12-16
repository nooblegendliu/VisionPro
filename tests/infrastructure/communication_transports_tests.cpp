#include "communication_loopback.hpp"
#include "../../source/infrastructure/serial_chunk_input.hpp"
#include <iostream>
#include <thread>

namespace
{
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;

sockaddr_in local_address(std::uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return addr;
}
std::uint16_t free_port(int type)
{
    // A free TCP port may be reserved or in use by UDP on the same host.
    Socket temporary{socket(AF_INET, type, 0)};
    auto address = local_address(0);
    int length = sizeof(address);
    check(bind(temporary.value, reinterpret_cast<const sockaddr*>(&address), length) == 0, "bind fixture port");
    check(getsockname(temporary.value, reinterpret_cast<sockaddr*>(&address), &length) == 0, "get fixture port");
    return ntohs(address.sin_port);
}
void receive_timeout(SOCKET s)
{
    DWORD ms = 2000;
    check(setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms), sizeof(ms)) == 0,
          "receive timeout");
}
Socket client(std::uint16_t port, std::uint16_t source_port = 0)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (source_port) {
        const auto local=local_address(source_port);
        check(bind(s,reinterpret_cast<const sockaddr*>(&local),sizeof(local))==0,"could not bind test peer");
    }
    const auto address = local_address(port);
    if (s == INVALID_SOCKET || connect(s, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
        throw std::runtime_error("connect to shared listener " + std::to_string(port) +
                                 " failed: " + std::to_string(WSAGetLastError()));
    receive_timeout(s);
    return Socket{s};
}
void send_text(SOCKET socket, std::string_view data)
{
    check(send(socket, data.data(), static_cast<int>(data.size()), 0) == static_cast<int>(data.size()),
          "send fixture bytes");
}
void reply_is(SOCKET socket, std::string_view expected)
{
    std::vector<char> buf(expected.size());
    std::size_t pos = 0;
    while (pos < buf.size())
    {
        const int n = recv(socket, buf.data() + pos, static_cast<int>(buf.size() - pos), 0);
        check(n > 0, "missing reply");
        pos += n;
    }
    check(std::string_view(buf.data(), buf.size()) == expected, "reply delivered to wrong sender");
}
ResourceDefinition device(std::string_view adapter, CommunicationTransportKind kind, std::uint16_t port, bool upload)
{
    CommunicationEndpoint ep{"127.0.0.1", port, 1, CommunicationSettings{true, false}};
    ep.receive_mode = TcpReceiveMode::Delimiter;
    ep.receive_delimiter = Bytes{'\r', '\n'};
    ep.transport.kind = kind;
    ep.transport.local_port = port;
    ep.transport.upload = upload;
    return {take(IdFactory::generate<ResourceId>()), "fixture", ResourceKind::Device,
            DeviceResource{take(SchemaIdFactory::parse<SchemaId>(adapter)), take(communication_config(ep))}};
}

void serial_gap()
{
    visionpro::infrastructure::detail::SerialChunkInput input(10ms);
    const auto t = std::chrono::steady_clock::time_point{};
    check(input.append(Bytes{'A'}, t, 4) && input.append(Bytes{'B'}, t + 9ms, 4), "serial input");
    check(!input.take(t + 18ms) && input.take(t + 19ms) == Bytes{'A', 'B'}, "character gap split");
    check(input.append(Bytes{'x'}, t + 30ms, 4), "serial input before disconnect");
    input.clear();
    check(input.append(Bytes{'C'}, t + 31ms, 4) && input.take(t + 41ms) == Bytes{'C'}, "serial reconnect replay");
}

void uploaded_read_chunk()
{
    Listener peer;
    auto device=peer.resource("visionpro.tcp");
    auto config=take(communication_endpoint(device));
    config.transport.upload=true;
    std::get<DeviceResource>(device.location).configuration=take(communication_config(config));
    auto lease=take(open_communication(device));
    check(!peer.has_client(50ms), "An upload endpoint connected before activation.");
    lease->activate();
    auto socket=peer.accept_client();
    send_text(socket.value,std::string_view("\0\0\0\1A",5));
    check(take(lease->receive_frame(2s))==Bytes{0,0,0,1,'A'},
          "ReadChunk upload stripped a length-like prefix from the raw payload.");
}
void server()
{
    const auto port = free_port(SOCK_STREAM);
    auto config = device("visionpro.tcp.server", CommunicationTransportKind::TcpServer, port, false);
    auto saved = take(communication_endpoint(config));
    const auto source_port=free_port(SOCK_STREAM);
    saved.transport.server_target="127.0.0.1";
    saved.transport.server_target_port=source_port;
    std::get<DeviceResource>(config.location).configuration=take(communication_config(saved));
    check(saved.transport.kind == CommunicationTransportKind::TcpServer && saved.transport.local_port == port,
          "server role/port not retained");
    auto owner = take(open_communication(config));
    auto node = owner->borrow("second node");
    check(owner->shares_connection(*node), "nodes do not share listener");
    take(owner->connect());
    auto stream = take(owner->arm_events());
    auto a = client(port, source_port);
    auto b = client(port);
    auto rule = take(IdFactory::generate<CommunicationEventId>());
    send_text(a.value, "A");
    send_text(b.value, "B\r\n");
    auto first = take(stream->next(2s));
    const auto output_peer = node->destination_epoch().id;
    check(output_peer!=0,"configured server output did not find its peer");
    take(node->output_raw(output_peer,{'s'}));
    reply_is(a.value,"s");
    check(std::get<Bytes>(first.data) == Bytes{'B'} && !first.uploaded, "unuploaded receive event was lost");
    take(stream->respond_raw(first, rule, {'b'}, 1s));
    reply_is(b.value, "b");
    send_text(a.value, "1\r\nA2\r\n");
    auto second = take(stream->next(2s));
    auto third = take(stream->next(2s));
    check(std::get<Bytes>(second.data) == Bytes{'A', '1'} && std::get<Bytes>(third.data) == Bytes{'A', '2'} &&
              second.peer_identity != first.peer_identity && second.peer_identity == third.peer_identity,
          "per-client boundaries");
    take(stream->respond_raw(second, rule, {'1'}, 1s));
    take(stream->respond_raw(third, rule, {'2'}, 1s));
    reply_is(a.value, "12");
    send_text(a.value, "partial");
    shutdown(a.value, SD_BOTH);
    send_text(b.value, "keep\r\n");
    auto live = take(stream->next(2s));
    check(std::get<Bytes>(live.data) == Bytes{'k', 'e', 'e', 'p'}, "closing one client damaged the other");
    owner->disconnect();
    check(node->status().phase == CommunicationPhase::Disabled && !stream->current(live),
          "shared stop did not retire receipt");
    check(std::holds_alternative<Diagnostic>(node->output_raw(output_peer,{'x'})),"stale server notification was accepted");
    take(owner->connect());
    auto c = client(port);
    send_text(c.value, "new\r\n");
    auto fresh = stream->next(2s);
    if (std::holds_alternative<Diagnostic>(fresh))
        fresh = stream->next(2s); // One explicit stop notice belongs to the previous session.
    check(std::get<Bytes>(take(std::move(fresh)).data) == Bytes{'n', 'e', 'w'}, "old data was replayed");
    check(std::holds_alternative<Diagnostic>(stream->respond_raw(live, rule, {'x'}, 1s)), "stale reply accepted");
}
void udp()
{
    const auto port = free_port(SOCK_DGRAM);
    auto owner = take(open_communication(device("visionpro.udp", CommunicationTransportKind::Udp, port, true)));
    take(owner->connect());
    auto monitor = owner->monitor();
    auto a = Socket{socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)}, b = Socket{socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
    receive_timeout(a.value);
    receive_timeout(b.value);
    const auto dest = local_address(port);
    auto put = [&](SOCKET s, std::string_view data) {
        check(sendto(s, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr *>(&dest),
                     sizeof(dest)) == static_cast<int>(data.size()),
              "fixture UDP send");
    };
    put(a.value, "held");
    check(take(owner->receive_frame(2s)) == Bytes{'h', 'e', 'l', 'd'}, "upload stole the ordinary node's data");
    auto events = take(owner->arm_events());
    auto rule = take(IdFactory::generate<CommunicationEventId>());
    put(a.value, "one\r\ntwo\r\n");
    put(b.value, "three");
    auto one = take(events->next(2s)), two = take(events->next(2s)), three = take(events->next(2s));
    check(one.uploaded && two.uploaded && three.uploaded && std::get<Bytes>(one.data) == Bytes{'o', 'n', 'e'} &&
              std::get<Bytes>(two.data) == Bytes{'t', 'w', 'o'} &&
              std::get<Bytes>(three.data) == Bytes{'t', 'h', 'r', 'e', 'e'} && one.peer_identity == two.peer_identity &&
              one.peer_identity != three.peer_identity,
          "UDP datagram splitting or sender identity");
    take(events->respond_raw(one, rule, {'A'}, 1s));
    take(events->respond_raw(three, rule, {'B'}, 1s));
    reply_is(a.value, "A");
    reply_is(b.value, "B");
    auto rows = monitor->take();
    std::size_t uploaded{};
    for (auto &row : rows.records)
        if (row->kind == CommunicationTraceKind::UploadedData)
            ++uploaded;
    check(uploaded == 4, "upload did not publish each complete frame exactly once");
    owner->disconnect();
    put(b.value, "old");
    check(!events->current(three), "stopped UDP destination remained active");
}
} // namespace
int main()
{
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data))
        return 1;
    try
    {
        serial_gap();
        uploaded_read_chunk();
        server();
        udp();
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        WSACleanup();
        return 1;
    }
    WSACleanup();
    return 0;
}
