/**
 * @file audio_broadcast.cpp
 * @brief A2H/A3H 广播会话、UDP 穿透握手与 TCP/RTP 音频接收。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "audio_broadcast.h"
#include "audio_alarm.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
/**
 * @brief 读取大端 16 位无符号整数。
 * @param p 输入数据；可访问范围由对应长度参数限定。
 * @return 按大端解释的 16 位无符号整数。
 */
uint16_t be16(const uint8_t *p) { return (uint16_t(p[0]) << 8) | p[1]; }
/**
 * @brief 读取大端 32 位无符号整数。
 * @param p 输入数据；可访问范围由对应长度参数限定。
 * @return 按大端解释的 32 位无符号整数。
 */
uint32_t be32(const uint8_t *p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | p[3];
}
}

/*
 * @brief 保存错误回调，创建尚未占用设备和 socket 的广播控制器。
 * @param handler 业务回调；调用时机与生命周期见接口说明。
 */
AudioBroadcast::AudioBroadcast(ErrorHandler handler) : error_handler_(std::move(handler)) {}
/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
AudioBroadcast::~AudioBroadcast() { shutdown(); }

/*
 * @brief 校验 A2H 的 27 字节数据域并预留音频输出与网络资源。
 * @return 0 表示准备成功；1 表示音频忙；3 表示参数或音频初始化失败；4 表示 socket 准备失败。
 * @note 控制线程串行调用；prepare 成功后必须 activate 或 shutdown。
 * @note 16 字节地址按尾部 NUL/空格填充的 IPv4 文本解析；端口和 SSRC 字段为大端。
 */
uint16_t AudioBroadcast::prepare(const uint8_t *data, size_t size, const uint8_t *device_id)
{
    // 先完整校验 A2H 字段，拒绝覆盖活动会话；
    // 旧线程已结束时先 join，再按采样率索引预留音频链路。
    // socket 准备失败立即撤销设备预留，成功后只标记 active，尚不开始握手。
    static const uint32_t rates[] = {8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000};
    char ip[17] = {};
    if (data && size >= 21)
    {
        std::memcpy(ip, data + 5, 16);
        for (size_t i = 16; i > 0 && (ip[i - 1] == ' ' || ip[i - 1] == '\0'); --i)
            ip[i - 1] = '\0';
    }
    const int channel = data && size >= 1 ? data[0] : -1;
    const int codec = data && size >= 2 ? data[1] : -1;
    const int rate_index = data && size >= 3 ? data[2] : -1;
    const int bit_width = data && size >= 4 ? data[3] : -1;
    const int transport = data && size >= 5 ? data[4] : -1;
    const int rate_hz = rate_index >= 0 && rate_index < 8 ? static_cast<int>(rates[rate_index]) : -1;
    const int port = data && size >= 23 ? be16(data + 21) : -1;
    const uint32_t requested_ssrc = data && size >= 27 ? be32(data + 23) : 0;
    std::fprintf(stderr,
                 "[A2H] request len=%zu channel=%d codec=%d(%s) rate_index=%d rate_hz=%d bit_width=%d(%s) transport=%d(%s) ip=%s port=%d request_ssrc=%08X\n",
                 size, channel, codec,
                 codec == 0 ? "G711A" : codec == 1 ? "G711U" : "invalid",
                 rate_index, rate_hz,
                 bit_width,
                 bit_width == 0 ? "8-bit" : bit_width == 1 ? "16-bit" : "invalid",
                 transport, transport == 0 ? "UDP" : transport == 1 ? "TCP" : "invalid",
                 ip[0] ? ip : "unavailable", port, requested_ssrc);
    if (!data || size != 27 || data[0] != 1 || data[1] > 1 ||
        data[2] > 7 || data[3] > 1 || data[4] > 1)
        return 3;
    // 16 字节 IP 字段采用点分十进制 IPv4 文本，尾部以空字符或空格填充。
    sockaddr_in server = {};
    server.sin_family = AF_INET;
    server.sin_port = htons(be16(data + 21));
    if (inet_pton(AF_INET, ip, &server.sin_addr) != 1 ||
        server.sin_addr.s_addr == INADDR_ANY || server.sin_port == 0)
        return 3;
    if (active_.load())
        return 1;
    shutdown();
    const uint16_t result = AudioAlarm::instance().begin_broadcast(rates[data[2]], data[1]);
    if (result)
        return result;
    tcp_ = data[4] == 1;
    codec_ = data[1];
    server_ = server;
    ssrc_ = be32(data + 23);
    media_ssrc_ = ssrc_;
    media_ssrc_locked_ = false;
    identity_[0] = data[0];
    std::memcpy(identity_ + 1, device_id, 6);
    have_sequence_ = false;
    received_packets_ = played_packets_ = payload_bytes_ = 0;
    invalid_packets_ = ssrc_drops_ = type_drops_ = late_drops_ = missing_packets_ = 0;
    have_timestamp_ = false;
    last_timestamp_ = 0;
    timestamp_advance_ = 0;
    stats_last_packets_ = stats_last_bytes_ = stats_last_timestamp_advance_ = 0;
    stats_time_ = std::chrono::steady_clock::now();
    socket_ = ::socket(AF_INET, tcp_ ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (socket_ < 0 || fcntl(socket_, F_SETFL, O_NONBLOCK) < 0)
    {
        cleanup();
        return 4;
    }
    stopping_.store(false);
    active_.store(true);
    std::fprintf(stderr, "[A2H] prepared: ch=%u codec=%u rate=%u transport=%s ip=%s port=%u ssrc=%08X\n",
                 identity_[0], codec_, rates[data[2]], tcp_ ? "TCP" : "UDP", ip,
                 ntohs(server_.sin_port), ssrc_);
    return 0;
}

/*
 * @brief 在 A2H 原命令应答发出后启动广播接收线程。
 * @note 必须在 A2H 原命令回显成功后调用；错误回调在接收线程或启动失败路径执行。
 */
void AudioBroadcast::activate()
{
    // 线程捕获本对象，因此对象必须活到 shutdown 完成；
    // 创建线程抛异常时清理已准备的 socket 和音频，并立即发送 A2H 网络错误。
    try { worker_ = std::thread(&AudioBroadcast::receive_main, this); }
    catch (...)
    {
        cleanup();
        active_.store(false);
        error_handler_(identity_[0], 4, ssrc_);
    }
}

/*
 * @brief 关闭当前 socket 并归还广播独占的 ADEC/AO 资源。
 */
void AudioBroadcast::cleanup()
{
    // socket 只由会话接收线程或其 join 后的控制线程关闭，避免 fd 被复用后的误关闭；
    // 音频释放接口可重复调用。
    if (socket_ >= 0)
        ::close(socket_);
    socket_ = -1;
    AudioAlarm::instance().end_broadcast();
}

/*
 * @brief 停止并等待接收线程，随后释放广播资源；可重复调用。
 * @note 应先停止 UDP 分发；禁止从本对象的接收线程调用，以免 join 自身。
 */
void AudioBroadcast::shutdown()
{
    // 先用原子标志通知 poll/收发循环退出，再 join 确认不会继续访问成员，最后执行幂等清理并复位 active。
    stopping_.store(true);
    if (worker_.joinable())
        worker_.join();
    cleanup();
    active_.store(false);
}

/*
 * @brief 仅在通道与 SSRC 匹配活动广播时停止接收和播放。
 * @return 0 表示成功；1 表示当前 SSRC 不存在；2 表示通道错误。错误请求不结束当前会话。
 */
uint16_t AudioBroadcast::stop(uint8_t channel, uint32_t ssrc)
{
    // 错误通道和错误 SSRC 仅返回结果码，不改变活动会话；
    // 匹配后复用 shutdown 等待网络及播放工作全部退出。
    if (channel != 1)
        return 2;
    if (!active_.load() || ssrc != ssrc_)
        return 1;
    shutdown();
    std::fprintf(stderr, "[A3H] stopped: ch=%u ssrc=%08X\n", channel, ssrc);
    return 0;
}

/*
 * @brief 以短周期 poll 等待 socket 事件，同时响应停止请求。
 * @return 目标事件就绪时返回 true；停止、超时或 poll 错误时返回 false。
 */
bool AudioBroadcast::wait_socket(short events, int timeout_ms)
{
    // 总等待时间使用 steady_clock；
    // 每次 poll 最长 100 ms，使停止操作无需等完整业务超时。
    // EINTR 重试，其余错误或非目标事件终止等待。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stopping_.load() && std::chrono::steady_clock::now() < deadline)
    {
        pollfd pfd = {socket_, events, 0};
        const int rc = poll(&pfd, 1, 100);
        if (rc > 0)
        {
            if (pfd.revents & events)
                return true;
            errno = ECONNRESET;
            return false;
        }
        if (rc < 0 && errno != EINTR)
            return false;
    }
    errno = stopping_.load() ? ECANCELED : ETIMEDOUT;
    return false;
}

/*
 * @brief 处理非阻塞 socket 的短写和可重试错误，发送全部字节。
 * @return 全部字节发送成功时返回 true；停止、超时或不可重试错误时返回 false。
 */
bool AudioBroadcast::send_bytes(const uint8_t *data, size_t size)
{
    // 等待可写后发送剩余区间，短写只推进成功字节数；
    // EINTR/EAGAIN 保留当前位置重试，MSG_NOSIGNAL 防止断线写触发进程 SIGPIPE。
    while (size && !stopping_.load())
    {
        if (!wait_socket(POLLOUT, 5000))
            return false;
        const ssize_t n = ::send(socket_, data, size, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
        {
            if (n == 0)
                errno = ECONNRESET;
            return false;
        }
        data += n;
        size -= n;
    }
    return size == 0;
}

/*
 * @brief 从 TCP 连续读取指定字节数，保留分段接收进度。
 * @return 全部字节接收成功时返回 true；停止、超时、断线或不可重试错误时返回 false。
 */
bool AudioBroadcast::receive_bytes(uint8_t *data, size_t size)
{
    // 按剩余长度接收 TCP 数据并推进写指针；
    // recv=0 表示对端关闭，部分读取不会丢失进度，停止和单次等待超时均结束当前帧读取。
    while (size && !stopping_.load())
    {
        if (!wait_socket(POLLIN, 10000))
        {
            if (!stopping_.load())
                std::fprintf(stderr, "[A2H] TCP read stalled: remaining=%zu errno=%d\n", size, errno);
            return false;
        }
        const ssize_t n = recv(socket_, data, size, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
        {
            if (n == 0)
                errno = ECONNRESET;
            return false;
        }
        data += n;
        size -= n;
    }
    return size == 0;
}

/*
 * @brief 解析 RTP 头及负载，仅将当前 SSRC 的有效 G.711 数据送入解码器。
 * @param p 完整 RTP 包，包含固定头、可选头、负载及填充。
 * @return 有效负载成功提交或包被过滤时返回 true；ADEC 提交失败时返回 false。
 */
bool AudioBroadcast::play_rtp(const uint8_t *p, size_t size)
{
    // 依次检查版本、SSRC、负载类型、CSRC、扩展和 padding 的长度边界；
    // 用 16 位序号差过滤重复/迟到包，再分块送入 MMZ/ADEC，避免输入缓冲超过 4096 字节。
    ++received_packets_;
    if (size < 12 || (p[0] >> 6) != 2)
    {
        ++invalid_packets_;
        if (invalid_packets_ <= 3)
            std::fprintf(stderr, "[A2H] invalid RTP size=%zu first=%02X %02X\n",
                         size, size ? p[0] : 0, size > 1 ? p[1] : 0);
        return true;
    }
    const uint32_t incoming_ssrc = be32(p + 8);
    // UDP 按命令 SSRC 严格过滤；TCP 已绑定独立媒体连接，允许首次有效包使用
    // 服务器自己的 RTP 标识，之后锁定，防止流中途串音。A3H 仍使用 ssrc_。
    if ((!tcp_ || media_ssrc_locked_) && incoming_ssrc != media_ssrc_)
    {
        if (++ssrc_drops_ <= 3)
            std::fprintf(stderr, "[A2H] SSRC mismatch received=%08X expected=%08X request=%08X\n",
                         incoming_ssrc, media_ssrc_, ssrc_);
        return true;
    }
    const uint8_t pt = p[1] & 0x7f;
    if (pt != (codec_ == 0 ? 8 : 0) && pt < 96)
    {
        if (++type_drops_ <= 3)
            std::fprintf(stderr, "[A2H] payload type mismatch pt=%u codec=%u\n", pt, codec_);
        return true;
    }
    size_t offset = 12 + (p[0] & 15) * 4;
    if (offset > size)
    {
        ++invalid_packets_;
        return true;
    }
    if (p[0] & 0x10)
    {
        if (size - offset < 4)
        {
            ++invalid_packets_;
            return true;
        }
        offset += 4 + size_t(be16(p + offset + 2)) * 4;
        if (offset > size)
        {
            ++invalid_packets_;
            return true;
        }
    }
    if (p[0] & 0x20)
    {
        if (size == offset || p[size - 1] == 0 || p[size - 1] > size - offset)
        {
            ++invalid_packets_;
            return true;
        }
        size -= p[size - 1];
    }
    const uint16_t seq = be16(p + 2);
    const uint32_t timestamp = be32(p + 4);
    if (offset >= size || (have_sequence_ && int16_t(seq - sequence_) <= 0))
    {
        ++late_drops_;
        return true;
    }
    if (tcp_ && !media_ssrc_locked_)
    {
        media_ssrc_ = incoming_ssrc;
        media_ssrc_locked_ = true;
        std::fprintf(stderr, "[A2H] TCP media SSRC locked=%08X request=%08X%s\n",
                     media_ssrc_, ssrc_, media_ssrc_ == ssrc_ ? "" : " (server compatibility)");
    }
    if (have_sequence_)
        missing_packets_ += uint16_t(seq - sequence_) - 1;
    if (have_timestamp_)
        timestamp_advance_ += uint32_t(timestamp - last_timestamp_);
    last_timestamp_ = timestamp;
    have_timestamp_ = true;
    if (!played_packets_)
        std::fprintf(stderr, "[A2H] first RTP pt=%u seq=%u ssrc=%08X payload=%zu\n",
                     pt, seq, media_ssrc_, size - offset);
    have_sequence_ = true;
    sequence_ = seq;
    // 将超大 RTP 负载分块提交，保证每次输入不超过 ADEC 缓冲区容量。
    while (offset < size && !stopping_.load())
    {
        const size_t count = std::min(size - offset, size_t(4096));
        if (!AudioAlarm::instance().write_broadcast(p + offset, count))
        {
            errno = EIO;
            return false;
        }
        offset += count;
        payload_bytes_ += count;
    }
    ++played_packets_;
    log_stats();
    return true;
}

void AudioBroadcast::log_stats(bool final)
{
    const auto now = std::chrono::steady_clock::now();
    if (!final && now - stats_time_ < std::chrono::seconds(5))
        return;
    const double elapsed = std::chrono::duration<double>(now - stats_time_).count();
    const uint64_t window_packets = played_packets_ - stats_last_packets_;
    const uint64_t window_bytes = payload_bytes_ - stats_last_bytes_;
    const uint64_t window_ts = timestamp_advance_ - stats_last_timestamp_advance_;
    const double packets_per_second = elapsed > 0.0 ? window_packets / elapsed : 0.0;
    const double bytes_per_second = elapsed > 0.0 ? window_bytes / elapsed : 0.0;
    stats_time_ = now;
    stats_last_packets_ = played_packets_;
    stats_last_bytes_ = payload_bytes_;
    stats_last_timestamp_advance_ = timestamp_advance_;
    std::fprintf(stderr, "[A2H] %s rx=%llu submitted=%llu bytes=%llu rate{packets=%.1f/s payload=%.0fB/s rtp_ts=%llu payload_ts=%llu} drops{invalid=%llu ssrc=%llu pt=%llu late=%llu} missing=%llu\n",
                 final ? "final" : "stats", (unsigned long long)received_packets_,
                 (unsigned long long)played_packets_, (unsigned long long)payload_bytes_,
                 packets_per_second, bytes_per_second, (unsigned long long)window_ts,
                 (unsigned long long)window_bytes,
                 (unsigned long long)invalid_packets_, (unsigned long long)ssrc_drops_,
                 (unsigned long long)type_drops_, (unsigned long long)late_drops_,
                 (unsigned long long)missing_packets_);
}

/*
 * @brief 完成 UDP/TCP 建链握手，循环接收 RTP 并在退出时回收会话。
 */
void AudioBroadcast::receive_main()
{
    // 建链后 TCP 先发送 7 字节身份，UDP 则按 SEQ=0 回显和 SEQ=1 完成穿透。
    // 接收阶段 TCP 按两字节大端长度拆包，UDP 按数据报处理；
    // 所有退出路径先释放资源，仅非主动停止才回报错误。
    bool ok = true;
    const char *stage = "connect";
    if (::connect(socket_, reinterpret_cast<sockaddr *>(&server_), sizeof(server_)) < 0)
    {
        ok = errno == EINPROGRESS && wait_socket(POLLOUT, 5000);
        int error = 0;
        socklen_t length = sizeof(error);
        if (ok)
        {
            ok = getsockopt(socket_, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0;
            if (error)
                errno = error;
        }
    }
    if (ok)
        std::fprintf(stderr, "[A2H] %s connected to %s:%u\n", tcp_ ? "TCP" : "UDP",
                     inet_ntoa(server_.sin_addr), ntohs(server_.sin_port));
    if (ok && tcp_)
    {
        stage = "send-identity";
        ok = send_bytes(identity_, sizeof(identity_));
        if (ok)
            std::fprintf(stderr, "[A2H] identity sent: ch=%u device=%02X%02X%02X%02X%02X%02X; awaiting audio\n",
                         identity_[0], identity_[1], identity_[2], identity_[3], identity_[4], identity_[5], identity_[6]);
    }
    if (ok && !tcp_)
    {
        stage = "UDP-handshake";
        // 重发 SEQ=0 直到收到服务器回显，再发送 SEQ=1 完成 NAT 穿透。
        uint8_t hello[8];
        std::memcpy(hello, identity_, 7);
        hello[7] = 0;
        bool confirmed = false;
        for (int attempt = 0; attempt < 5 && !stopping_.load(); ++attempt)
        {
            if (!send_bytes(hello, sizeof(hello)))
                break;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!stopping_.load() && std::chrono::steady_clock::now() < until)
            {
                if (!wait_socket(POLLIN, 100))
                    continue;
                uint8_t reply[65536];
                const ssize_t n = recv(socket_, reply, sizeof(reply), 0);
                if (n == 8 && std::memcmp(reply, hello, 8) == 0)
                {
                    confirmed = true;
                    break;
                }
            }
            if (confirmed)
                break;
        }
        hello[7] = 1;
        ok = confirmed && send_bytes(hello, sizeof(hello));
        if (!confirmed)
            errno = ETIMEDOUT;
        if (ok)
            std::fprintf(stderr, "[A2H] UDP SEQ=0/1 handshake complete\n");
    }
    std::vector<uint8_t> packet(65536);
    bool framing_logged = false;
    while (ok && !stopping_.load())
    {
        stage = "await-media";
        log_stats();
        // 喊话停顿期间保留连接；帧中途断流仍由 receive_bytes 的超时保护。
        if (!wait_socket(POLLIN, 1000))
        {
            if (errno == ETIMEDOUT)
                continue;
            ok = false;
            break;
        }
        if (tcp_)
        {
            uint8_t header[2];
            stage = "TCP-length";
            ok = receive_bytes(header, 2);
            if (!ok)
                break;
            size_t length = be16(header);
            const bool interleaved = header[0] == '$';
            if (interleaved)
            {
                // RTSP interleaved 使用 '$'、通道、2 字节长度；兼容媒体服务端常见封装。
                uint8_t size_bytes[2];
                ok = receive_bytes(size_bytes, 2);
                if (!ok)
                    break;
                length = be16(size_bytes);
            }
            if (!framing_logged)
            {
                std::fprintf(stderr, "[A2H] TCP framing=%s header=%02X %02X length=%zu\n",
                             interleaved ? "interleaved" : "RFC4571", header[0], header[1], length);
                framing_logged = true;
            }
            if (!length)
                continue;
            if (!interleaved && (header[0] >> 6) == 2 && received_packets_ == 0)
                std::fprintf(stderr, "[A2H] warning: TCP prefix looks like a raw RTP header; server must send RFC4571 or interleaved lengths\n");
            stage = "TCP-body/playback";
            ok = receive_bytes(packet.data(), length) && play_rtp(packet.data(), length);
        }
        else
        {
            stage = "UDP-body/playback";
            const ssize_t n = recv(socket_, packet.data(), packet.size(), 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            ok = n >= 0 && play_rtp(packet.data(), size_t(n));
        }
    }
    const int receive_error = errno;
    log_stats(true);
    cleanup();
    if (!ok && !stopping_.load())
    {
        std::fprintf(stderr, "[A2H] failed stage=%s ssrc=%08X errno=%d (%s)\n",
                     stage, ssrc_, receive_error, std::strerror(receive_error));
        error_handler_(identity_[0], 4, ssrc_);
    }
    active_.store(false);
}
