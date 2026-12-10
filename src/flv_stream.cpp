/**
 * @file flv_stream.cpp
 * @brief 极简 HTTP-FLV 服务：单进程内把 H.264 AU 打成 FLV 标签，用 chunked 编码推给浏览器。
 *
 * 设计取舍：
 * - 不依赖额外服务，lighttpd 继续服务静态页面，FLV 走独立端口（默认 8080）；
 * - 每个客户端独立队列 + 关键帧对齐，队列溢出时丢弃并等待下一个 IDR；
 * - 新客户端从最近的关键帧开始补发，避免花屏；
 * - 只支持 H.264；H.265 时直接忽略，由前端回退到 HLS。
 */

#include "flv_stream.h"

#include "hls_writer.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
constexpr int FLV_PORT_DEFAULT = 8080;
constexpr size_t FLV_CLIENT_QUEUE_MAX = 8 * 1024 * 1024;   ///< 单客户端积压上限
constexpr size_t FLV_PRIME_MAX_BYTES = 2 * 1024 * 1024;    ///< 新客户端补发窗口
constexpr int64_t FLV_PRIME_WINDOW_MS = 2000;

struct FlvTag
{
    std::vector<uint8_t> bytes;
    uint32_t ts_ms = 0;
    bool key = false;
};

struct FlvClient
{
    int fd = -1;
    std::deque<std::vector<uint8_t>> queue;
    size_t bytes = 0;
    bool need_key = false;
    bool closed = false;
    std::thread th;
};

std::mutex g_flv_mutex;
std::condition_variable g_flv_cv;
std::list<std::shared_ptr<FlvClient>> g_flv_clients;
std::deque<FlvTag> g_flv_prime;
std::vector<uint8_t> g_flv_seq_tag;
bool g_flv_has_seq = false;
int64_t g_flv_base_pts = -1;
std::atomic<bool> g_flv_active{false};
int g_flv_listen_fd = -1;
std::thread g_flv_accept_thread;
int g_flv_port = FLV_PORT_DEFAULT;

bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    while (len > 0)
    {
        const ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

/** @brief 按 HTTP chunked 编码发送一段数据。 */
bool send_chunk(int fd, const uint8_t *data, size_t len)
{
    char hdr[32];
    const int hl = snprintf(hdr, sizeof(hdr), "%zx\r\n", len);
    return send_all(fd, hdr, static_cast<size_t>(hl)) &&
           send_all(fd, data, len) &&
           send_all(fd, "\r\n", 2);
}

void append_be32(std::vector<uint8_t> &v, uint32_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

/** @brief 组装一个完整 FLV tag（含 11 字节头与尾部 PreviousTagSize）。 */
std::vector<uint8_t> build_flv_tag(uint8_t type, const uint8_t *payload, size_t len, uint32_t ts_ms)
{
    std::vector<uint8_t> tag;
    tag.reserve(11 + len + 4);
    tag.push_back(type);
    tag.push_back(static_cast<uint8_t>(len >> 16));
    tag.push_back(static_cast<uint8_t>(len >> 8));
    tag.push_back(static_cast<uint8_t>(len));
    tag.push_back(static_cast<uint8_t>(ts_ms >> 16));
    tag.push_back(static_cast<uint8_t>(ts_ms >> 8));
    tag.push_back(static_cast<uint8_t>(ts_ms));
    tag.push_back(static_cast<uint8_t>(ts_ms >> 24));
    tag.push_back(0);
    tag.push_back(0);
    tag.push_back(0);
    if (len > 0)
        tag.insert(tag.end(), payload, payload + len);
    append_be32(tag, static_cast<uint32_t>(11 + len));
    return tag;
}

bool find_start_code(const uint8_t *data, size_t len, size_t from, size_t *pos, size_t *sc_len)
{
    for (size_t i = from; i + 3 <= len; ++i)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            if (i > 0 && data[i - 1] == 0)
            {
                *pos = i - 1;
                *sc_len = 4;
            }
            else
            {
                *pos = i;
                *sc_len = 3;
            }
            return true;
        }
    }
    return false;
}

/**
 * @brief Annex-B（00 00 01 / 00 00 00 01）转 AVCC（4 字节大端长度前缀）。
 * @note FLV 的 AVC NALU 包要求长度前缀格式，直接塞起始码会被 demuxer 判为
 *       “NaluSize > DataSize”，表现为花屏或无法播放。
 */
bool annexb_to_avcc(const uint8_t *data, size_t len, std::vector<uint8_t> &out)
{
    std::vector<std::pair<size_t, size_t>> starts; // (起始码位置, NAL 起始位置)
    size_t from = 0;
    size_t pos = 0;
    size_t sc = 0;
    while (find_start_code(data, len, from, &pos, &sc))
    {
        starts.emplace_back(pos, pos + sc);
        from = pos + sc;
    }
    if (starts.empty())
        return false;

    out.clear();
    out.reserve(len);
    for (size_t i = 0; i < starts.size(); ++i)
    {
        const size_t nal_start = starts[i].second;
        const size_t nal_end = (i + 1 < starts.size()) ? starts[i + 1].first : len;
        if (nal_start >= nal_end)
            continue;
        const uint32_t n = static_cast<uint32_t>(nal_end - nal_start);
        out.push_back(static_cast<uint8_t>(n >> 24));
        out.push_back(static_cast<uint8_t>(n >> 16));
        out.push_back(static_cast<uint8_t>(n >> 8));
        out.push_back(static_cast<uint8_t>(n));
        out.insert(out.end(), data + nal_start, data + nal_end);
    }
    return !out.empty();
}

/** @brief 从关键帧 AU 中提取 SPS/PPS 并生成 FLV AVC sequence header。 */
bool build_avc_sequence_tag(const uint8_t *data, size_t len)
{
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    size_t from = 0;
    size_t pos = 0;
    size_t sc = 0;
    while (find_start_code(data, len, from, &pos, &sc))
    {
        const size_t nal_start = pos + sc;
        size_t next_pos = 0;
        size_t next_sc = 0;
        const size_t nal_end = find_start_code(data, len, nal_start, &next_pos, &next_sc) ? next_pos : len;
        if (nal_start < nal_end)
        {
            const int type = data[nal_start] & 0x1F;
            if (type == 7 && sps.empty())
                sps.assign(data + nal_start, data + nal_end);
            else if (type == 8 && pps.empty())
                pps.assign(data + nal_start, data + nal_end);
        }
        from = nal_start + 1;
    }
    if (sps.size() < 4 || pps.empty())
        return false;

    std::vector<uint8_t> avcc;
    avcc.push_back(0x01);
    avcc.push_back(sps[1]);
    avcc.push_back(sps[2]);
    avcc.push_back(sps[3]);
    avcc.push_back(0xFF); // lengthSizeMinusOne = 3
    avcc.push_back(0xE1); // numOfSequenceParameterSets = 1
    avcc.push_back(static_cast<uint8_t>(sps.size() >> 8));
    avcc.push_back(static_cast<uint8_t>(sps.size()));
    avcc.insert(avcc.end(), sps.begin(), sps.end());
    avcc.push_back(0x01); // numOfPictureParameterSets = 1
    avcc.push_back(static_cast<uint8_t>(pps.size() >> 8));
    avcc.push_back(static_cast<uint8_t>(pps.size()));
    avcc.insert(avcc.end(), pps.begin(), pps.end());

    // AVCDecoderConfigurationRecord：frametype=1, codecid=7, AVCPacketType=0
    std::vector<uint8_t> payload;
    payload.push_back(0x17);
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.insert(payload.end(), avcc.begin(), avcc.end());

    g_flv_seq_tag = build_flv_tag(9, payload.data(), payload.size(), 0);
    return true;
}

/** @brief 新客户端补发：找到最近的关键帧，返回其后的标签副本。 */
std::deque<FlvTag> snapshot_for_new_client(bool *need_key)
{
    std::deque<FlvTag> out;
    size_t last_key = g_flv_prime.size();
    for (size_t i = g_flv_prime.size(); i > 0; --i)
    {
        if (g_flv_prime[i - 1].key)
        {
            last_key = i - 1;
            break;
        }
    }
    if (last_key == g_flv_prime.size())
    {
        *need_key = true;
        return out;
    }
    *need_key = false;
    for (size_t i = last_key; i < g_flv_prime.size(); ++i)
        out.push_back(g_flv_prime[i]);
    return out;
}

void close_client(const std::shared_ptr<FlvClient> &client)
{
    if (client->fd >= 0)
    {
        close(client->fd);
        client->fd = -1;
    }
}

void client_thread(std::shared_ptr<FlvClient> client)
{
    static const uint8_t flv_header[13] = {'F', 'L', 'V', 1, 1, 0, 0, 0, 9, 0, 0, 0, 0};

    std::deque<FlvTag> prime;
    bool need_key = false;
    std::vector<uint8_t> seq;
    {
        std::lock_guard<std::mutex> lock(g_flv_mutex);
        prime = snapshot_for_new_client(&need_key);
        seq = g_flv_seq_tag;
    }

    // 注意：响应头声明了 Transfer-Encoding: chunked，所有数据（包括 FLV 文件头）
    // 都必须按 chunk 编码写入，否则浏览器会报 ERR_INVALID_CHUNKED_ENCODING。
    if (!send_chunk(client->fd, flv_header, sizeof(flv_header)))
        goto done;
    if (!seq.empty() && !send_chunk(client->fd, seq.data(), seq.size()))
        goto done;
    for (const FlvTag &tag : prime)
    {
        if (!send_chunk(client->fd, tag.bytes.data(), tag.bytes.size()))
            goto done;
    }

    for (;;)
    {
        std::vector<uint8_t> item;
        {
            std::unique_lock<std::mutex> lock(g_flv_mutex);
            g_flv_cv.wait_for(lock, std::chrono::milliseconds(300), [&client] {
                return client->closed || !client->queue.empty() || !g_flv_active.load();
            });
            if (client->closed || !g_flv_active.load())
                break;
            if (client->queue.empty())
                continue;
            item = std::move(client->queue.front());
            client->queue.pop_front();
            client->bytes -= item.size();
        }
        if (!item.empty() && !send_chunk(client->fd, item.data(), item.size()))
            break;
    }

done:
    if (client->fd >= 0)
        (void)send_chunk(client->fd, nullptr, 0); // 结束块（0\r\n\r\n），对端已断开时失败可忽略
    {
        std::lock_guard<std::mutex> lock(g_flv_mutex);
        client->closed = true;
        client->queue.clear();
        client->bytes = 0;
    }
    close_client(client);
}

void accept_thread()
{
    while (g_flv_active.load())
    {
        struct pollfd pfd;
        pfd.fd = g_flv_listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = poll(&pfd, 1, 300);
        if (pr <= 0)
            continue;

        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        const int fd = accept(g_flv_listen_fd, reinterpret_cast<struct sockaddr *>(&addr), &alen);
        if (fd < 0)
        {
            if (g_flv_active.load())
                fprintf(stderr, "[flv] accept failed: %s\n", strerror(errno));
            continue;
        }

        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv;
        tv.tv_sec = 3;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        char req[1024] = {0};
        const ssize_t rn = recv(fd, req, sizeof(req) - 1, 0);
        if (rn <= 0)
        {
            close(fd);
            continue;
        }

        if (strncmp(req, "OPTIONS", 7) == 0)
        {
            static const char opt[] =
                "HTTP/1.1 204 No Content\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
                "Access-Control-Allow-Headers: *\r\n"
                "Content-Length: 0\r\n\r\n";
            send_all(fd, opt, sizeof(opt) - 1);
            close(fd);
            continue;
        }

        // HLS 观看心跳：页面每隔若干秒打一次，用于判断是否有观看者，
        // 无人观看时暂停 HLS 封装以省 CPU/内存带宽。
        if (strstr(req, "/hls/heartbeat"))
        {
            hls_writer_touch_viewer();
            static const char ack[] =
                "HTTP/1.1 204 No Content\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            send_all(fd, ack, sizeof(ack) - 1);
            close(fd);
            continue;
        }

        static const char resp[] =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/x-flv\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n\r\n";
        if (!send_all(fd, resp, sizeof(resp) - 1))
        {
            close(fd);
            continue;
        }

        std::shared_ptr<FlvClient> client = std::make_shared<FlvClient>();
        client->fd = fd;
        {
            std::lock_guard<std::mutex> lock(g_flv_mutex);
            g_flv_clients.push_back(client);
        }
        client->th = std::thread(client_thread, client);
        client->th.detach();
        fprintf(stderr, "[flv] client connected: %s\n", inet_ntoa(addr.sin_addr));
    }
}

/** @brief 把标签推给所有客户端，并维护补发窗口。 */
void publish_tag_locked(const std::vector<uint8_t> &bytes, uint32_t ts_ms, bool key)
{
    FlvTag entry;
    entry.bytes = bytes;
    entry.ts_ms = ts_ms;
    entry.key = key;
    g_flv_prime.push_back(std::move(entry));
    while (!g_flv_prime.empty() &&
           (g_flv_prime.size() > 400 ||
            (ts_ms > g_flv_prime.front().ts_ms &&
             ts_ms - g_flv_prime.front().ts_ms > FLV_PRIME_WINDOW_MS)))
        g_flv_prime.pop_front();

    for (auto &client : g_flv_clients)
    {
        if (client->closed)
            continue;
        if (client->need_key && !key)
            continue;
        if (client->need_key && key)
            client->need_key = false;
        if (client->bytes + bytes.size() > FLV_CLIENT_QUEUE_MAX)
        {
            client->queue.clear();
            client->bytes = 0;
            client->need_key = true;
            continue;
        }
        client->queue.push_back(bytes);
        client->bytes += bytes.size();
    }
    g_flv_cv.notify_all();
}
} // namespace

int flv_stream_start(int port)
{
    if (g_flv_active.load())
        return 0;
    g_flv_port = (port > 0 && port < 65536) ? port : FLV_PORT_DEFAULT;

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        fprintf(stderr, "[flv] socket failed: %s\n", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(g_flv_port));

    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0 || listen(fd, 8) < 0)
    {
        fprintf(stderr, "[flv] bind/listen %d failed: %s\n", g_flv_port, strerror(errno));
        close(fd);
        return -1;
    }

    {
        std::lock_guard<std::mutex> lock(g_flv_mutex);
        g_flv_prime.clear();
        g_flv_seq_tag.clear();
        g_flv_has_seq = false;
        g_flv_base_pts = -1;
    }

    g_flv_listen_fd = fd;
    g_flv_active.store(true);
    g_flv_accept_thread = std::thread(accept_thread);
    fprintf(stderr, "[flv] HTTP-FLV listening on 0.0.0.0:%d/live.flv\n", g_flv_port);
    return 0;
}

void flv_stream_stop(void)
{
    if (!g_flv_active.exchange(false))
        return;

    if (g_flv_listen_fd >= 0)
    {
        close(g_flv_listen_fd);
        g_flv_listen_fd = -1;
    }
    {
        std::lock_guard<std::mutex> lock(g_flv_mutex);
        for (auto &client : g_flv_clients)
        {
            client->closed = true;
            if (client->fd >= 0)
            {
                shutdown(client->fd, SHUT_RDWR);
            }
            client->queue.clear();
            client->bytes = 0;
        }
        g_flv_clients.clear();
        g_flv_prime.clear();
    }
    g_flv_cv.notify_all();

    if (g_flv_accept_thread.joinable())
        g_flv_accept_thread.join();
    fprintf(stderr, "[flv] HTTP-FLV stopped\n");
}

int flv_stream_is_active(void)
{
    return g_flv_active.load() ? 1 : 0;
}

void flv_stream_write_access_unit(const uint8_t *data, size_t len,
                                  int64_t pts90k, int is_idr, int is_hevc)
{
    if (!data || len == 0 || !g_flv_active.load())
        return;
    if (is_hevc)
        return; // H.265 的 FLV 封装兼容性差，交给前端回退 HLS

    std::lock_guard<std::mutex> lock(g_flv_mutex);
    if (!g_flv_has_seq)
    {
        if (!is_idr)
            return;
        if (!build_avc_sequence_tag(data, len))
            return;
        g_flv_has_seq = true;
        g_flv_base_pts = pts90k;
        fprintf(stderr, "[flv] AVC sequence header ready\n");
    }

    int64_t rel = pts90k - g_flv_base_pts;
    if (rel < 0)
        rel = 0;
    const uint32_t ts_ms = static_cast<uint32_t>(rel / 90);

    std::vector<uint8_t> avcc;
    if (!annexb_to_avcc(data, len, avcc))
        return;

    std::vector<uint8_t> payload;
    payload.reserve(avcc.size() + 5);
    payload.push_back(is_idr ? 0x17 : 0x27);
    payload.push_back(0x01); // AVC NALU
    payload.push_back(0);
    payload.push_back(0);
    payload.push_back(0);
    payload.insert(payload.end(), avcc.begin(), avcc.end());

    const std::vector<uint8_t> tag = build_flv_tag(9, payload.data(), payload.size(), ts_ms);
    publish_tag_locked(tag, ts_ms, is_idr != 0);
}
