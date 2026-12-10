// Included beside Wire: all methods run under the connection's existing I/O mutex.
struct RoutedMessage
{
    Bytes data;
    std::uint64_t peer{};
    std::shared_ptr<std::atomic_bool> active;
};

class RoutedTransport
{
    struct Peer
    {
        SOCKET socket;
        sockaddr_in remote;
        std::uint64_t id;
        std::shared_ptr<std::atomic_bool> active{std::make_shared<std::atomic_bool>(true)};
        detail::TcpFrameInput input;
        detail::TcpFrameInput::Frame frame;
        std::shared_ptr<void> reader, buffered_reader;
        Peer(SOCKET s, sockaddr_in address, std::uint64_t identity, const CommunicationEndpoint &endpoint)
            : socket(s), remote(address), id(identity),
              input(endpoint.receive_delimiter.value_or(Bytes{}))
        {
        }
        ~Peer()
        {
            active->store(false);
            closesocket(socket);
        }
    };
    std::vector<std::unique_ptr<Peer>> peers_;
    std::size_t next_{};
    std::uint64_t identity_{};
    std::deque<RoutedMessage> datagrams_;
    std::shared_ptr<void> datagram_reader_;

    static std::uint64_t udp_identity(const sockaddr_in &a)
    {
        return (static_cast<std::uint64_t>(a.sin_addr.s_addr) << 16) | a.sin_port;
    }
    static sockaddr_in address(std::string_view host, std::uint16_t port)
    {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        const std::string spelling(host);
        InetPtonA(AF_INET, spelling.c_str(), &a.sin_addr);
        return a;
    }

  public:
    void clear()
    {
        peers_.clear();
        datagrams_.clear();
        datagram_reader_.reset();
        next_ = 0;
    }
    std::size_t peer_count() const
    {
        return peers_.size();
    }
    std::uint64_t output_peer(const CommunicationTransport &t) const
    {
        if (t.server_target.empty())
            return 0;
        const auto target = address(t.server_target, t.server_target_port);
        const auto found = std::ranges::find_if(peers_, [&](const auto &p) {
            return p->active->load() && p->remote.sin_addr.s_addr == target.sin_addr.s_addr &&
                   p->remote.sin_port == target.sin_port;
        });
        return found == peers_.end() ? 0 : (*found)->id;
    }
    Check accept_clients(SOCKET listener, const CommunicationEndpoint &ep)
    {
        for (;;)
        {
            sockaddr_in from{};
            int len = sizeof(from);
            const SOCKET client = accept(listener, reinterpret_cast<sockaddr *>(&from), &len);
            if (client == INVALID_SOCKET)
            {
                const int code = WSAGetLastError();
                if (code == WSAEWOULDBLOCK)
                    break;
                return socket_error("accept", code);
            }
            u_long one = 1;
            if (ioctlsocket(client, FIONBIO, &one))
            {
                closesocket(client);
                continue;
            }
            peers_.push_back(std::make_unique<Peer>(client, from, ++identity_, ep));
        }
        std::erase_if(peers_, [](const auto &p) {
            char b{};
            const auto n = recv(p->socket, &b, 1, MSG_PEEK);
            // Consume buffered complete frames before retiring the peer.
            return !p->input.buffered() && (n == 0 || (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK));
        });
        return std::monostate{};
    }
    Result<std::optional<RoutedMessage>> server_receive(SOCKET listener, const CommunicationEndpoint &ep,
                                                        const std::shared_ptr<void> &reader, TraceHub &trace,
                                                        std::uint64_t epoch)
    {
        auto result = accept_clients(listener, ep);
        if (auto *e = std::get_if<Diagnostic>(&result))
            return *e;
        for (std::size_t visited = 0; visited < peers_.size(); ++visited)
        {
            auto &p = *peers_[next_++ % peers_.size()];
            if (!p.input.buffered())
            {
                auto buf = p.input.buffer();
                const int n = recv(p.socket, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0);
                if (n <= 0)
                    continue;
                trace.record(epoch, Kind::ReceiveBytes, buf.first(n));
                p.input.filled(n);
                p.buffered_reader = reader;
            }
            while (p.input.buffered())
            {
                if (!p.frame.partial())
                    p.reader = p.buffered_reader;
                std::size_t used{};
                auto parsed = p.input.consume(p.frame, CommunicationLease::max_payload_size, used);
                if (parsed == detail::TcpFrameInput::Result::TooLong)
                {
                    shutdown(p.socket, SD_BOTH);
                    p.active->store(false);
                    p.input.clear();
                    break;
                }
                if (parsed == detail::TcpFrameInput::Result::Complete)
                {
                    auto data = std::move(p.frame.bytes);
                    p.frame = {};
                    if (p.reader == reader)
                        return std::optional<RoutedMessage>{{std::move(data), p.id, p.active}};
                }
            }
        }
        return std::optional<RoutedMessage>{};
    }
    Result<std::optional<RoutedMessage>> udp_receive(SOCKET socket, const CommunicationEndpoint &ep,
                                                     const std::shared_ptr<void> &reader, TraceHub &trace,
                                                     std::uint64_t epoch)
    {
        if (datagram_reader_ != reader)
        {
            datagrams_.clear();
            datagram_reader_ = reader;
        }
        if (datagrams_.empty())
        {
            std::array<std::uint8_t, 65536> buf;
            sockaddr_in from{};
            int size = sizeof(from);
            const int n = recvfrom(socket, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr *>(&from), &size);
            if (n < 0)
            {
                const auto code = WSAGetLastError();
                if (code == WSAEWOULDBLOCK || code == WSAECONNRESET)
                    return std::optional<RoutedMessage>{};
                return socket_error("recvfrom", code);
            }
            auto bytes = std::span(buf).first(n);
            trace.record(epoch, Kind::ReceiveBytes, bytes);
            const auto id = udp_identity(from);
            if (!ep.receive_delimiter)
                datagrams_.push_back({{bytes.begin(), bytes.end()}, id, {}});
            else
            {
                auto start = bytes.begin();
                while (start != bytes.end())
                {
                    auto end =
                        std::search(start, bytes.end(), ep.receive_delimiter->begin(), ep.receive_delimiter->end());
                    datagrams_.push_back({{start, end}, id, {}});
                    if (end == bytes.end())
                        break;
                    start = end + ep.receive_delimiter->size();
                }
            }
        }
        if (datagrams_.empty())
            return std::optional<RoutedMessage>{};
        auto message = std::move(datagrams_.front());
        datagrams_.pop_front();
        return std::optional<RoutedMessage>{std::move(message)};
    }
    Result<std::size_t> write(SOCKET socket, const CommunicationEndpoint &ep, std::uint64_t peer,
                              std::span<const std::uint8_t> bytes, const Deadline &deadline)
    {
        const auto &t = ep.transport;
        if (t.kind == CommunicationTransportKind::Udp)
        {
            auto to = address(ep.host, ep.port);
            if (peer)
            {
                to.sin_addr.s_addr = static_cast<u_long>(peer >> 16);
                to.sin_port = static_cast<u_short>(peer);
            }
            const int n = sendto(socket, reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()),
                                 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
            if (n == SOCKET_ERROR)
                return socket_error("sendto", WSAGetLastError());
            return static_cast<std::size_t>(n);
        }
        auto ready = accept_clients(socket, ep);
        if (auto *e = std::get_if<Diagnostic>(&ready))
            return *e;
        const auto target = address(t.server_target, t.server_target_port);
        auto found = std::ranges::find_if(peers_, [&](const auto &p) {
            return peer ? p->id == peer
                        : !t.server_target.empty() && p->remote.sin_addr.s_addr == target.sin_addr.s_addr &&
                              p->remote.sin_port == target.sin_port;
        });
        if (found == peers_.end())
            return error(ErrorCode::InputUnavailable, "所选客户端未连接。服务端主动发送须指定目标 IP 和端口。");
        auto &p = **found;
        for (;;)
        {
            auto writable = wait_socket(p.socket, true, deadline);
            if (auto *e = std::get_if<Diagnostic>(&writable))
                return *e;
            const int n =
                send(p.socket, reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()), 0);
            if (n >= 0)
                return static_cast<std::size_t>(n);
            const auto code = WSAGetLastError();
            if (code == WSAEWOULDBLOCK)
                continue;
            p.active->store(false);
            shutdown(p.socket, SD_BOTH);
            return socket_error("client send", code);
        }
    }
};

class SerialTransport
{
    HANDLE port_{INVALID_HANDLE_VALUE};

  public:
    ~SerialTransport()
    {
        close();
    }
    bool is_open() const
    {
        return port_ != INVALID_HANDLE_VALUE;
    }
    void close()
    {
        if (is_open())
        {
            CloseHandle(port_);
            port_ = INVALID_HANDLE_VALUE;
        }
    }
    static Diagnostic failure(std::string operation)
    {
        const auto code = GetLastError();
        return error(ErrorCode::InvalidResource, "串口 " + operation + " 失败 (Win32 " + std::to_string(code) + ")。");
    }
    Check open(const SerialPortSettings &s)
    {
        const auto path = std::string("\\\\.\\") + s.port;
        port_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (!is_open())
            return failure("open");
        DCB d{};
        d.DCBlength = sizeof(d);
        if (!GetCommState(port_, &d))
            return failure("GetCommState");
        d.BaudRate = s.baud;
        d.ByteSize = static_cast<BYTE>(s.data_bits);
        d.Parity = s.parity == 'E' ? EVENPARITY : s.parity == 'O' ? ODDPARITY : NOPARITY;
        d.StopBits = s.stop_bits == 1 ? ONESTOPBIT : TWOSTOPBITS;
        d.fBinary = TRUE;
        d.fParity = s.parity != 'N';
        d.fOutxCtsFlow = FALSE;
        d.fOutxDsrFlow = FALSE;
        d.fOutX = d.fInX = FALSE;
        d.fDsrSensitivity = FALSE;
        d.fNull = FALSE;
        d.fAbortOnError = FALSE;
        if (!SetCommState(port_, &d))
            return failure("SetCommState");
        COMMTIMEOUTS timeouts{};
        timeouts.ReadIntervalTimeout = MAXDWORD;
        timeouts.WriteTotalTimeoutConstant = 20;
        if (!SetCommTimeouts(port_, &timeouts))
            return failure("SetCommTimeouts");
        if (!PurgeComm(port_, PURGE_RXCLEAR | PURGE_TXCLEAR))
            return failure("PurgeComm");
        return std::monostate{};
    }
    Result<std::size_t> read(std::span<std::uint8_t> bytes)
    {
        DWORD n{};
        if (!ReadFile(port_, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr))
            return failure("read");
        return static_cast<std::size_t>(n);
    }
    Result<std::size_t> write(std::span<const std::uint8_t> bytes)
    {
        DWORD n{};
        if (!WriteFile(port_, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr))
            return failure("write");
        return static_cast<std::size_t>(n);
    }
};
