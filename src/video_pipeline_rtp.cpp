/**
 * @file video_pipeline_rtp.cpp
 * @brief 主站 RTP 发送、RFC 4571 TCP 建链、NAL 分片和丢帧恢复。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "video_pipeline_rtp.h"
#include "video_pipeline_internal.h"
#include "udp_comm.h"
#include <string>
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

extern "C" {
#include "ss_mpi_venc.h"
}

/// RTP 发送相关（用于 89H 视频传输）
static int g_rtp_sock = -1;      ///< UDP 模式 socket
static int g_rtp_tcp_sock = -1;  ///< TCP 模式已连接 socket
static bool g_rtp_tcp_mode = false; ///< true=TCP, false=UDP
static std::string g_platform_iface_name = "eth1"; ///< 平台通信网卡，由 udp_online.conf 覆盖

/** @brief TCP 非阻塞建链候选，保存 socket 与尝试状态。 */
typedef struct
{
    /** @brief 持有的文件或 socket 描述符，-1 表示无效。 */
    int fd;
    /** @brief 当前 TCP 建链候选启动的毫秒时刻。 */
    uint64_t started_ms;
    /** @brief 用于诊断的 TCP 建链尝试编号。 */
    unsigned int attempt_id;
} RtpTcpConnectCandidate;

static struct sockaddr_in g_rtp_target_addr;                                                                  ///< UDP 模式目标地址
static uint32_t g_rtp_ssrc = 0;                                                                               ///< RTP SSRC
static uint16_t g_rtp_seq = 0;                                                                                ///< RTP 序列号
static std::atomic<uint64_t> g_rtp_timestamp_base_ms{0};                                                      ///< 首次建链成功的单调时钟基准
static std::atomic<uint32_t> g_rtp_last_timestamp{0};                                                         ///< 最近一次 RTP 时间戳
static std::atomic<uint64_t> g_rtp_last_idr_request_ms{0};                                                    ///< 最近一次 RTP 会话触发 IDR 的时刻
static std::atomic<uint64_t> g_rtp_connected_ms{0};                                                           ///< 当前 TCP 连接建立时刻，用于首帧时延诊断
static std::atomic<bool> g_rtp_first_idr_sent{false};                                                         ///< 当前连接首个 IDR 已完整写入 TCP
static std::atomic<bool> g_rtp_venc_ready{false};                                                             ///< VENC 通道可接受 IDR 请求
static unsigned int g_rtp_tcp_backpressure_count = 0;                                                         ///< TCP 模式下连续发送阻塞计数
/** @brief RTP 最大包大小（字节） */
#define RTP_MAX_PACKET_SIZE 1200                                                                              // RTP 最大包大小（字节）
/** @brief 单个 NAL 的异常保护上限，约 300 KiB */
#define RTP_MAX_FRAGMENTS_PER_NAL 256                                                                         // 单个 NAL 的异常保护上限，约 300 KiB
/** @brief 只吸收短时峰值，满队列时立即丢弃旧帧 */
#define RTP_JOB_QUEUE_MAX 12                                                                                  // 只吸收短时峰值，满队列时立即丢弃旧帧
/** @brief 应用层握手超时，避免单次黑洞等待拖慢启动 */
#define RTP_TCP_CONNECT_TIMEOUT_MS 2000                                                                       // 应用层握手超时，避免单次黑洞等待拖慢启动
/** @brief TCP 建链失败后的最小重试间隔 */
#define RTP_TCP_CONNECT_RETRY_MS 300                                                                          // TCP 建链失败后的最小重试间隔
/** @brief 主站单会话协议只允许一个握手 socket */
#define RTP_TCP_CONNECT_CANDIDATE_MAX 1                                                                       // 主站单会话协议只允许一个握手 socket
/** @brief 黑洞网络下的最大重试退避 */
#define RTP_TCP_CONNECT_BACKOFF_MAX_MS 10000                                                                  // 黑洞网络下的最大重试退避
/** @brief 短连接断开时保留退避级别 */
#define RTP_TCP_STABLE_CONNECTION_RESET_MS 10000                                                              // 短连接断开时保留退避级别
/** @brief 非阻塞握手完成状态检查间隔 */
#define RTP_TCP_CONNECT_POLL_MS 100                                                                           // 非阻塞握手完成状态检查间隔
/** @brief TCP 可写状态轮询间隔 */
#define RTP_TCP_SEND_POLL_MS 200                                                                              // TCP 可写状态轮询间隔
/** @brief 连续无发送进展的超时时间 */
#define RTP_TCP_IDLE_TIMEOUT_MS 2000                                                                          // 连续无发送进展的超时时间
/** @brief 已部分写入的 RFC4571 包续传上限 */
#define RTP_TCP_PARTIAL_PACKET_TIMEOUT_MS 6000                                                                // 已部分写入的 RFC4571 包续传上限
/** @brief 连续零进展后重建 TCP 连接 */
#define RTP_TCP_BACKPRESSURE_RECONNECT_COUNT 3                                                               // 连续零进展后重建 TCP 连接
/** @brief 保留原有 TCP 发送缓冲区，吸收瞬时发送峰值 */
#define RTP_TCP_SEND_BUFFER_SIZE (1024 * 1024)                                                                // 保留原有 TCP 发送缓冲区，吸收瞬时发送峰值
/** @brief 避免连续请求 IDR 形成码流峰值 */
#define RTP_IDR_REQUEST_MIN_INTERVAL_MS 500                                                                   // 避免连续请求 IDR 形成码流峰值
/** @brief 兼顾 4G 链路流畅度与运动画面画质 */
#define RTP_H264_MAX_BIT_RATE_KBPS 2304                                                                       // 兼顾 4G 链路流畅度与运动画面画质
/** @brief 固定码控选择：TD_FALSE=AVBR，TD_TRUE=CBR */
#define RTP_H264_USE_CBR TD_FALSE                                                                             // 固定码控选择：TD_FALSE=AVBR，TD_TRUE=CBR
/** @brief 切换为 CBR 时的固定码率 */
#define RTP_H264_CBR_BIT_RATE_KBPS 1800                                                                       // 切换为 CBR 时的固定码率
/** @brief 编码与 RTP 队列统计周期 */
#define H264_STATS_INTERVAL_MS 5000                                                                           // 编码与 RTP 队列统计周期
static pthread_mutex_t g_rtp_mutex = PTHREAD_MUTEX_INITIALIZER;                                               ///< RTP 发送相关互斥锁
/// 回调查询不能等待 TCP 发送/续传持有的网络锁，否则编码线程也会停住。
static std::mutex g_rtp_callback_mutex;
static std::deque<std::pair<std::vector<uint8_t>, uint32_t>> g_rtp_job_queue;                                 ///< RTP 发送任务队列，元素为 (访问单元, 90 kHz PTS)
static std::mutex g_rtp_queue_mutex;                                                                          ///< RTP 发送任务队列互斥锁
static std::condition_variable g_rtp_queue_cv;                                                                ///< RTP 发送任务队列条件变量
static std::mutex g_rtp_worker_state_mutex;                                                                   ///< RTP 发送工作线程状态互斥锁
static std::atomic<bool> g_rtp_worker_running{false};                                                         ///< RTP 发送工作线程运行状态标志
static std::atomic<bool> g_rtp_transport_configured{false};                                                   ///< 89H 会话已配置且允许入队
static std::atomic<bool> g_rtp_transport_ready{false};                                                        ///< socket 已完成建链，可以接收 P 帧
static std::thread g_rtp_worker_thread;                                                                       ///< RTP 发送工作线程
static std::atomic<bool> g_rtp_waiting_for_idr{true};                                                         ///< 丢帧/新会话后仅从 IDR 恢复
/** @brief 并行非阻塞 TCP 建链候选槽位。 */
static RtpTcpConnectCandidate g_rtp_tcp_candidates[RTP_TCP_CONNECT_CANDIDATE_MAX] = {
    {-1, 0, 0}};
/** @brief 下一个 TCP 建链候选允许启动的时刻，单位为毫秒。 */
static uint64_t g_rtp_tcp_next_candidate_ms = 0;
/** @brief TCP 建链尝试的递增编号。 */
static unsigned int g_rtp_tcp_attempt_sequence = 0;
/** @brief 当前 TCP 重连退避间隔，单位为毫秒。 */
static uint64_t g_rtp_tcp_retry_backoff_ms = RTP_TCP_CONNECT_RETRY_MS;
static unsigned int g_rtp_tcp_connect_failures = 0;                                                           ///< TCP 模式下连接失败计数
static std::atomic<bool> g_rtp_tcp_backpressured{false};                                                      ///< 当前连接零字节回压，暂停帧入队
static std::atomic<bool> g_rtp_h264{true};                                                                     ///< 当前编码器输出格式
/** @brief RTP 业务回调的借用上下文指针。 */
static void *g_rtp_callback_opaque = NULL;
/** @brief 查询业务是否允许媒体发送的回调。 */
static VideoRtpActiveCallback g_rtp_active_callback = NULL;
/** @brief 向协议层报告 RTP 网络异常的回调。 */
static VideoRtpNetworkErrorCallback g_rtp_error_callback = NULL;
/*
 * @brief 构造并发送单个 RTP 负载，按编码类型处理分片和网络异常。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_rtp_to_master(const uint8_t *data, size_t len, bool is_last_packet,
                              uint32_t timestamp, bool h264);                                                   ///< 发送单个 NAL 到主控
/*
 * @brief 发送 H.264/H.265 访问单元到主控
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_access_unit_to_master(const uint8_t *data, size_t len, uint32_t timestamp);                  ///< 发送 H.264/H.265 访问单元到主控
/*
 * @brief 返回系统时钟的毫秒时间，用于现有视频统计和调度。
 * @return 用于当前超时或调度流程的毫秒时间值。
 */
uint64_t now_ms(void);
/*
 * @brief 在 VENC 就绪时请求 IDR，以恢复新建或中断后的 RTP 解码。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool request_rtp_encoder_idr(const char *reason);            ///< 请求编码器生成 IDR 帧
/*
 * @brief 报告 RTP 网络错误
 */
static void report_rtp_network_error();                             ///< 报告 RTP 网络错误
/*
 * @brief 关闭所有 TCP 建链候选 socket
 */
static void close_rtp_tcp_candidates_locked();                      ///< 关闭所有 TCP 建链候选 socket
/*
 * @brief 关闭当前 TCP 连接 socket
 */
static void close_rtp_tcp_socket_locked();                          ///< 关闭当前 TCP 连接 socket
/*
 * @brief 安排下一次 TCP 建链尝试
 */
static void schedule_rtp_tcp_retry_locked();                        ///< 安排下一次 TCP 建链尝试

// RTP 发送线程主循环：负责建链、处理回压、生成时间戳并消费发送队列。
/*
 * @brief RTP 发送线程主循环：负责建链、处理回压、生成时间戳并消费发送队列。
 */
static void rtp_worker_main();
// 创建 RTP 发送线程；已经运行时保持幂等，未配置会话时不启动。
/*
 * @brief 创建 RTP 发送线程；已经运行时保持幂等，未配置会话时不启动。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool start_rtp_worker();
// 停止 RTP 发送线程并清空尚未发送的访问单元。
/*
 * @brief 停止 RTP 发送线程并清空尚未发送的访问单元。
 */
static void stop_rtp_worker();
// 将编码后的访问单元加入 RTP 队列，必要时补齐参数集并等待随机访问帧恢复。
/*
 * @brief 提交一个编码后的 H.264 访问单元到 RTP 发送队列。
 */
void video_rtp_push_access_unit(const uint8_t *data, size_t len, bool is_idr,
                               uint32_t timestamp90k);

// 89H 会话参数只在会话开始时配置，避免编码线程逐帧等待网络发送锁。
// 配置 RTP 传输模式、目标地址、SSRC 和会话状态，并启动后台发送线程。
/*
 * @brief 配置一次 RTP 会话，并启动后台发送线程。
 */
void video_rtp_configure(bool tcp_mode, uint32_t dest_ip, uint16_t dest_port, uint32_t ssrc)
{
    g_rtp_transport_configured.store(false);            // 先禁止入队，避免编码线程在配置过程中入队
    g_rtp_transport_ready.store(false);                 // 先禁止发送，避免编码线程在配置过程中发送
    stop_rtp_worker();                                  // 停止 RTP 发送工作线程，确保配置期间不会有发送操作
    pthread_mutex_lock(&g_rtp_mutex);
    close_rtp_tcp_socket_locked();                      // 关闭当前 TCP 连接 socket
    close_rtp_tcp_candidates_locked();                  // 关闭所有 TCP 建链候选 socket
    if (g_rtp_sock >= 0)                                // 关闭 UDP socket
    {
        close(g_rtp_sock);
        g_rtp_sock = -1;
    }
    memset(&g_rtp_target_addr, 0, sizeof(g_rtp_target_addr));
    g_rtp_target_addr.sin_family = AF_INET;                     // 设置目标地址族为 IPv4
    g_rtp_target_addr.sin_addr.s_addr = dest_ip;                // 设置目标 IP 地址
    g_rtp_target_addr.sin_port = htons(dest_port);              // 设置目标端口（网络字节序）
    g_rtp_ssrc = ssrc;                                          // 设置 RTP SSRC
    g_rtp_tcp_mode = tcp_mode;                                  // 设置传输模式（TCP 或 UDP）
    g_rtp_seq = 0;                                              // 重置 RTP 序列号
    g_rtp_timestamp_base_ms.store(0);                           // 重置 RTP 时间戳基准
    g_rtp_last_timestamp.store(0);                              // 重置最近一次 RTP 时间戳
    g_rtp_last_idr_request_ms.store(0);                         // 重置最近一次 IDR 请求时间
    g_rtp_connected_ms.store(0);                                // 重置 TCP 连接建立时间
    g_rtp_first_idr_sent.store(false);                          // 重置首个 IDR 发送标志
    g_rtp_tcp_backpressure_count = 0;
    g_rtp_tcp_next_candidate_ms = 0;
    g_rtp_tcp_attempt_sequence = 0;
    g_rtp_tcp_retry_backoff_ms = RTP_TCP_CONNECT_RETRY_MS;
    g_rtp_tcp_connect_failures = 0;
    g_rtp_tcp_backpressured.store(false);
    g_rtp_waiting_for_idr.store(true);
    pthread_mutex_unlock(&g_rtp_mutex);
    g_rtp_transport_configured.store(true);
    // 会话一配置就开始建链，不再等首个 IDR 到达后才触发 connect()。
    // 网络准备与编码完全解耦，主站稍晚上线时也能在下一次重试后立即恢复。
    (void)start_rtp_worker();
    // TCP 必须等三次握手完成后再请求 IDR；提前产生的 IDR 无法发送，
    // 反而会制造无意义的 AU 丢失恢复。UDP 无建链过程，可立即请求。
    if (!tcp_mode)
        (void)request_rtp_encoder_idr("session start");
}

// 停止 RTP 传输，关闭 socket、停止发送线程并重置会话状态。
/*
 * @brief 停止 RTP 会话，清空发送队列并关闭 TCP/UDP socket。
 */
void video_rtp_stop()
{
    // 停止 RTP 发送工作线程
    g_rtp_transport_configured.store(false);
    g_rtp_transport_ready.store(false);
    stop_rtp_worker();
    pthread_mutex_lock(&g_rtp_mutex);
    close_rtp_tcp_socket_locked();
    close_rtp_tcp_candidates_locked();
    if (g_rtp_sock >= 0)
    {
        close(g_rtp_sock);
        g_rtp_sock = -1;
    }
    memset(&g_rtp_target_addr, 0, sizeof(g_rtp_target_addr));
    g_rtp_ssrc = 0;
    g_rtp_seq = 0;
    g_rtp_timestamp_base_ms.store(0);
    g_rtp_last_timestamp.store(0);
    g_rtp_last_idr_request_ms.store(0);
    g_rtp_connected_ms.store(0);
    g_rtp_first_idr_sent.store(false);
    g_rtp_tcp_backpressure_count = 0;
    g_rtp_tcp_next_candidate_ms = 0;
    g_rtp_tcp_attempt_sequence = 0;
    g_rtp_tcp_retry_backoff_ms = RTP_TCP_CONNECT_RETRY_MS;
    g_rtp_tcp_connect_failures = 0;
    g_rtp_tcp_backpressured.store(false);
    g_rtp_waiting_for_idr.store(true);
    pthread_mutex_unlock(&g_rtp_mutex);
}

/*
 * @brief 注册 RTP 活跃状态和网络错误回调，opaque 由调用方管理生命周期。
 */
void video_rtp_set_callbacks(void *opaque,
                             VideoRtpActiveCallback active_callback,
                             VideoRtpNetworkErrorCallback error_callback)
{
    std::lock_guard<std::mutex> lock(g_rtp_callback_mutex);
    g_rtp_callback_opaque = opaque;
    g_rtp_active_callback = active_callback;
    g_rtp_error_callback = error_callback;
}

// 设置承载 RTP 数据的平台网卡名称；后续 TCP/UDP socket 会尝试绑定该网卡地址。
/*
 * @brief 设置 RTP 使用的本地网卡名称，例如 eth1；空名称不会修改当前配置。
 */
void video_rtp_set_interface_name(const char *name)
{
    if (!name || name[0] == '\0')
        return;
    pthread_mutex_lock(&g_rtp_mutex);
    g_platform_iface_name = name;
    pthread_mutex_unlock(&g_rtp_mutex);
}

// 查询主控侧 RTP 会话是否处于可用状态；回调由上层业务决定。
/*
 * @brief 查询当前业务回调是否允许 RTP 发送。
 * @return 条件表达式 callback && callback(opaque) 的布尔结果。
 */
bool video_rtp_is_active()
{
    VideoRtpActiveCallback callback;
    void *opaque;
    {
        std::lock_guard<std::mutex> lock(g_rtp_callback_mutex);
        callback = g_rtp_active_callback;
        opaque = g_rtp_callback_opaque;
    }
    return callback && callback(opaque);
}

// 更新 VENC 是否已经准备好，使 RTP 模块能够安全请求 IDR 关键帧。
/*
 * @brief 更新 VENC 是否已初始化完成，只有 ready 为 true 时才会请求 IDR 关键帧。
 */
void video_rtp_set_venc_ready(bool ready)
{
    g_rtp_venc_ready.store(ready);
}

/*
 * @brief 更新当前 VENC 输出编码格式，RTP 负载类型和 NAL 分片规则随之切换。
 */
void video_rtp_set_codec(bool h264)
{
    g_rtp_h264.store(h264);
    fprintf(stderr, "[RTP] payload codec set to %s\n", h264 ? "H.264/PT=96" : "H.265/PT=98");
}

// 按最小请求间隔向 VENC 请求 IDR，避免网络恢复或队列溢出时重复触发编码峰值。
/**
 * @brief 在 VENC 就绪时请求 IDR，以恢复新建或中断后的 RTP 解码。
 * @param reason 诊断信息文本或接收错误说明的输出指针。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool request_rtp_encoder_idr(const char *reason)
{
    // 先检查 VENC 是否已创建，再按当前编码模式请求 IDR；
    // 新连接或丢帧后以关键帧重新建立接收端解码参考链。
    if (!g_rtp_venc_ready.load())
        return false;

    const uint64_t request_ms = now_ms();
    uint64_t previous_ms = g_rtp_last_idr_request_ms.load();
    do
    {
        if (previous_ms != 0 && request_ms - previous_ms < RTP_IDR_REQUEST_MIN_INTERVAL_MS)
            return false;
    } while (!g_rtp_last_idr_request_ms.compare_exchange_weak(previous_ms, request_ms));

    const td_s32 ret = ss_mpi_venc_request_idr(g_yolov8_ctx.venc_chn, TD_TRUE);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[RTP] request encoder IDR failed (%s): %#x\n",
                reason ? reason : "unknown", ret);
        return false;
    }
    fprintf(stderr, "[RTP] requested encoder IDR (%s)\n", reason ? reason : "unknown");
    return true;
}

// 构造一个标准 RTP 包：写入版本、marker、负载类型、序列号、时间戳和 SSRC。
/**
 * @brief 构造一个标准 RTP 包：写入版本、marker、负载类型、序列号、时间戳和 SSRC。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_last_packet 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param timestamp 当前媒体单元的时间戳，时基由对应调用链决定。
 * @return 返回 packet。
 */
static std::vector<uint8_t> build_rtp_packet(const uint8_t *data, size_t len, bool is_last_packet, uint32_t timestamp)
{
    // 构造 12 字节 RTP 固定头，序号、时间戳和 SSRC 按网络序写入；
    // marker 仅标记访问单元的最后一个分片。
    std::vector<uint8_t> packet;
    packet.reserve(12 + len);

    uint8_t rtp_header[12];
    rtp_header[0] = 0x80;
    rtp_header[1] = (is_last_packet ? 0x80 : 0x00) | (g_rtp_h264.load() ? 96 : 98);
    rtp_header[2] = (g_rtp_seq >> 8) & 0xFF;
    rtp_header[3] = g_rtp_seq & 0xFF;
    g_rtp_seq++;
    rtp_header[4] = (timestamp >> 24) & 0xFF;
    rtp_header[5] = (timestamp >> 16) & 0xFF;
    rtp_header[6] = (timestamp >> 8) & 0xFF;
    rtp_header[7] = timestamp & 0xFF;
    rtp_header[8] = (g_rtp_ssrc >> 24) & 0xFF;
    rtp_header[9] = (g_rtp_ssrc >> 16) & 0xFF;
    rtp_header[10] = (g_rtp_ssrc >> 8) & 0xFF;
    rtp_header[11] = g_rtp_ssrc & 0xFF;

    packet.insert(packet.end(), rtp_header, rtp_header + 12);
    packet.insert(packet.end(), data, data + len);
    return packet;
}

// 关闭所有尚未完成 TCP 三次握手的候选 socket，并清空候选状态。
/**
 * @brief 关闭所有尚未完成 TCP 三次握手的候选 socket，并清空候选状态。
 */
static void close_rtp_tcp_candidates_locked()
{
    for (size_t i = 0; i < RTP_TCP_CONNECT_CANDIDATE_MAX; ++i)
    {
        if (g_rtp_tcp_candidates[i].fd >= 0)
        {
            (void)shutdown(g_rtp_tcp_candidates[i].fd, SHUT_RDWR);
            close(g_rtp_tcp_candidates[i].fd);
        }
        g_rtp_tcp_candidates[i].fd = -1;
        g_rtp_tcp_candidates[i].started_ms = 0;
        g_rtp_tcp_candidates[i].attempt_id = 0;
    }
}

// 调用方持有 g_rtp_mutex。先终止双向传输，让主站及时释放旧 TCP 会话。
// 关闭当前已建立的 TCP 连接，并清除回压标志。
/**
 * @brief 调用方持有 g_rtp_mutex。先终止双向传输，让主站及时释放旧 TCP 会话。
 */
static void close_rtp_tcp_socket_locked()
{
    g_rtp_tcp_backpressured.store(false);
    if (g_rtp_tcp_sock < 0)
        return;

    (void)shutdown(g_rtp_tcp_sock, SHUT_RDWR);
    close(g_rtp_tcp_sock);
    g_rtp_tcp_sock = -1;
}

// 调用方持有 g_rtp_mutex。连接异常后沿用当前退避级别，避免发送失败
// 将重试间隔重置为 300 ms，造成主站尚未释放旧会话时的连接风暴。
// 根据当前退避级别计算下一次 TCP 建链时间，并逐步扩大重试间隔。
/**
 * @brief 调用方持有 g_rtp_mutex。连接异常后沿用当前退避级别，避免发送失败
 */
static void schedule_rtp_tcp_retry_locked()
{
    const uint64_t retry_delay_ms = g_rtp_tcp_retry_backoff_ms;
    g_rtp_tcp_next_candidate_ms = now_ms() + retry_delay_ms;
    g_rtp_tcp_retry_backoff_ms = std::min<uint64_t>(
        RTP_TCP_CONNECT_BACKOFF_MAX_MS, retry_delay_ms * 2);
}

// 创建一个非阻塞 TCP 建链候选，绑定平台网卡，并发起异步 connect。
/**
 * @brief 创建一个非阻塞 TCP 建链候选，绑定平台网卡，并发起异步 connect。
 * @param now 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int create_rtp_tcp_candidate_locked(uint64_t now)
{
    size_t slot = RTP_TCP_CONNECT_CANDIDATE_MAX;
    for (size_t i = 0; i < RTP_TCP_CONNECT_CANDIDATE_MAX; ++i)
    {
        if (g_rtp_tcp_candidates[i].fd < 0)
        {
            slot = i;
            break;
        }
    }
    if (slot == RTP_TCP_CONNECT_CANDIDATE_MAX)
    {
        errno = EAGAIN;
        return -1;
    }

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    std::string iface_ip;
    if (UdpComm::getIfaceIPv4(g_platform_iface_name, iface_ip))
    {
        struct sockaddr_in local_addr;
        memset(&local_addr, 0, sizeof(local_addr));
        local_addr.sin_family = AF_INET;
        local_addr.sin_port = 0;
        if (inet_pton(AF_INET, iface_ip.c_str(), &local_addr.sin_addr) != 1)
        {
            close(fd);
            errno = EINVAL;
            return -1;
        }
        if (bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
        {
            const int bind_error = errno;
            close(fd);
            errno = bind_error;
            return -1;
        }
    }
    else
    {
        fprintf(stderr, "[RTP] Cannot get %s IP, TCP socket not bound\n",
                g_platform_iface_name.c_str());
    }

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
    {
        const int flags_error = errno;
        close(fd);
        errno = flags_error;
        return -1;
    }

    // 限制内核 SYN 重传窗口；应用层以 2 秒为最终握手边界。
    int sync_count = 2;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_SYNCNT, &sync_count, sizeof(sync_count));

    const unsigned int attempt_id = ++g_rtp_tcp_attempt_sequence;
    fprintf(stderr, "[RTP] TCP connect attempt #%u to %s:%u\n", attempt_id,
            inet_ntoa(g_rtp_target_addr.sin_addr), ntohs(g_rtp_target_addr.sin_port));
    const int connect_ret = connect(fd, (const struct sockaddr *)&g_rtp_target_addr,
                                    sizeof(g_rtp_target_addr));
    if (connect_ret != 0 && errno != EINPROGRESS)
    {
        const int connect_error = errno;
        close(fd);
        errno = connect_error;
        return -1;
    }

    g_rtp_tcp_candidates[slot].fd = fd;
    g_rtp_tcp_candidates[slot].started_ms = now;
    g_rtp_tcp_candidates[slot].attempt_id = attempt_id;
    // 单会话主站只能存在一个握手；该 socket 超时前不创建新的连接。
    g_rtp_tcp_next_candidate_ms = now + RTP_TCP_CONNECT_TIMEOUT_MS;
    return 0;
}

// 调用方持有 g_rtp_mutex。同一时刻只保留一个握手 socket，避免主站会话竞争。
// 轮询 TCP 握手结果；成功后配置 socket 参数并开放 RTP 数据发送。
/**
 * @brief 调用方持有 g_rtp_mutex。同一时刻只保留一个握手 socket，避免主站会话竞争。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int connect_rtp_tcp_locked()
{
    if (g_rtp_tcp_sock >= 0)
        return 0;

    const uint64_t now = now_ms();
    const uint64_t retry_delay_ms = g_rtp_tcp_retry_backoff_ms;
    if (now >= g_rtp_tcp_next_candidate_ms)
    {
        if (create_rtp_tcp_candidate_locked(now) != 0 && errno != EAGAIN)
        {
            const int connect_error = errno;
            ++g_rtp_tcp_connect_failures;
            g_rtp_tcp_next_candidate_ms = now + retry_delay_ms;
            g_rtp_tcp_retry_backoff_ms = std::min<uint64_t>(
                RTP_TCP_CONNECT_BACKOFF_MAX_MS, retry_delay_ms * 2);
            fprintf(stderr, "[RTP] TCP connect setup failed: %s, retry in %llu ms\n",
                    strerror(connect_error), (unsigned long long)retry_delay_ms);
        }
    }

    int connected_slot = -1;
    bool candidate_failed = false;
    for (size_t i = 0; i < RTP_TCP_CONNECT_CANDIDATE_MAX; ++i)
    {
        RtpTcpConnectCandidate &candidate = g_rtp_tcp_candidates[i];
        if (candidate.fd < 0)
            continue;

        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(candidate.fd, &write_fds);
        struct timeval timeout = {0, 0};
        const int ready = select(candidate.fd + 1, NULL, &write_fds, NULL, &timeout);
        if (ready > 0)
        {
            int socket_error = 0;
            socklen_t error_len = sizeof(socket_error);
            if (getsockopt(candidate.fd, SOL_SOCKET, SO_ERROR,
                           &socket_error, &error_len) == 0 && socket_error == 0)
            {
                connected_slot = (int)i;
                break;
            }
            fprintf(stderr, "[RTP] TCP connect attempt #%u failed: %s\n",
                    candidate.attempt_id, strerror(socket_error ? socket_error : errno));
            close(candidate.fd);
            candidate.fd = -1;
            candidate.started_ms = 0;
            candidate.attempt_id = 0;
            ++g_rtp_tcp_connect_failures;
            candidate_failed = true;
        }
        else if (ready < 0 || now - candidate.started_ms >= RTP_TCP_CONNECT_TIMEOUT_MS)
        {
            fprintf(stderr, "[RTP] TCP connect attempt #%u timed out after %llu ms\n",
                    candidate.attempt_id,
                    (unsigned long long)(now - candidate.started_ms));
            close(candidate.fd);
            candidate.fd = -1;
            candidate.started_ms = 0;
            candidate.attempt_id = 0;
            ++g_rtp_tcp_connect_failures;
            candidate_failed = true;
        }
    }

    if (connected_slot < 0)
    {
        if (candidate_failed)
        {
            // `now` 是本轮 select 开始时的时间；握手超时后它已经过期，
            // 必须以当前时间计算退避，否则下一次连接会立即再次发起。
            const bool initial_connect = g_rtp_connected_ms.load() == 0;
            const uint64_t effective_retry_delay_ms =
                initial_connect ? RTP_TCP_CONNECT_RETRY_MS : retry_delay_ms;
            const uint64_t retry_scheduled_ms = now_ms();
            g_rtp_tcp_next_candidate_ms = retry_scheduled_ms + effective_retry_delay_ms;
            if (initial_connect)
                g_rtp_tcp_retry_backoff_ms = RTP_TCP_CONNECT_RETRY_MS;
            else
                g_rtp_tcp_retry_backoff_ms = std::min<uint64_t>(
                    RTP_TCP_CONNECT_BACKOFF_MAX_MS, retry_delay_ms * 2);
            fprintf(stderr, "[RTP] TCP retry scheduled in %llu ms (next backoff=%llu ms)\n",
                    (unsigned long long)effective_retry_delay_ms,
                    (unsigned long long)g_rtp_tcp_retry_backoff_ms);
        }
        errno = EAGAIN;
        return -1;
    }

    const unsigned int connected_attempt = g_rtp_tcp_candidates[connected_slot].attempt_id;
    g_rtp_tcp_sock = g_rtp_tcp_candidates[connected_slot].fd;
    g_rtp_tcp_candidates[connected_slot].fd = -1;
    close_rtp_tcp_candidates_locked();
    g_rtp_tcp_connect_failures = 0;
    g_rtp_tcp_backpressure_count = 0;
    const uint64_t previous_connected_ms = g_rtp_connected_ms.load();
    const uint64_t connected_now_ms = now_ms();
    if (previous_connected_ms == 0 ||
        connected_now_ms - previous_connected_ms >= RTP_TCP_STABLE_CONNECTION_RESET_MS)
    {
        // 只有初次建链或上一条连接已稳定在线，才恢复最快重试速度。
        g_rtp_tcp_retry_backoff_ms = RTP_TCP_CONNECT_RETRY_MS;
    }
    g_rtp_tcp_backpressured.store(false);
    // 同一 89H 会话的 TCP 重连必须保留 RTP 时间线和序列号。
    // 主站通常按 SSRC 维护解码状态；在重连后把时间戳回退到 0，会使
    // 首个 IDR 被当作过期数据并关闭新连接。新会话会在
    // video_rtp_configure() 中统一重置这些状态。
    g_rtp_connected_ms.store(connected_now_ms);
    g_rtp_first_idr_sent.store(false);
    g_rtp_transport_ready.store(true);
    int one = 1;
    setsockopt(g_rtp_tcp_sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int send_buffer_size = RTP_TCP_SEND_BUFFER_SIZE;
    if (setsockopt(g_rtp_tcp_sock, SOL_SOCKET, SO_SNDBUF,
                   &send_buffer_size, sizeof(send_buffer_size)) != 0)
    {
        fprintf(stderr, "[RTP] TCP set send buffer failed: %s\n", strerror(errno));
    }
    else
    {
        int actual_send_buffer_size = 0;
        socklen_t actual_size_len = sizeof(actual_send_buffer_size);
        if (getsockopt(g_rtp_tcp_sock, SOL_SOCKET, SO_SNDBUF,
                       &actual_send_buffer_size, &actual_size_len) == 0)
        {
            fprintf(stderr, "[RTP] TCP send buffer requested=%d actual=%d bytes\n",
                    send_buffer_size, actual_send_buffer_size);
        }
    }
    fprintf(stderr, "[RTP] TCP connected on attempt #%u to %s:%u\n", connected_attempt,
            inet_ntoa(g_rtp_target_addr.sin_addr), ntohs(g_rtp_target_addr.sin_port));
    // 新 TCP 字节流必须从新的随机接入点开始，不沿用上一连接的 IDR 限频窗口。
    g_rtp_last_idr_request_ms.store(0);
    (void)request_rtp_encoder_idr("TCP connected");
    return 0;
}

// TCP 连接丢失或 AU 发送失败后清空旧帧，重新进入“只等待 IDR”的恢复状态。
/**
 * @brief TCP 连接丢失或 AU 发送失败后清空旧帧，重新进入“只等待 IDR”的恢复状态。
 */
static void prepare_rtp_reconnect()
{
    bool first_loss = false;
    {
        std::lock_guard<std::mutex> lock(g_rtp_queue_mutex);
        first_loss = !g_rtp_waiting_for_idr.exchange(true);
        g_rtp_job_queue.clear();
    }
    if (first_loss)
        fprintf(stderr, "[RTP] TCP connection lost, dropping stale frames and waiting for IDR\n");
}

// 调用方持有 g_rtp_mutex。每次只发送一个完整的 RFC4571 帧，并在函数内
// 保留当前帧偏移。零字节回压可以安全放弃当前帧；部分写入则继续续传，
// 超过保护时间后才关闭连接，避免接收端停在不完整的长度前缀或 RTP 包体。
/**
 * @brief 调用方持有 g_rtp_mutex。每次只发送一个完整的 RFC4571 帧，并在函数内
 * @param sockfd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param bytes_sent 输出发生发送失败前已写入的字节数，用于区分零字节回压与部分包发送。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_tcp_framed_packet(int sockfd, const uint8_t *data, size_t len,
                                  size_t *bytes_sent)
{
    size_t offset = 0;
    if (bytes_sent)
        *bytes_sent = 0;
    std::chrono::steady_clock::time_point last_progress = std::chrono::steady_clock::now();
    while (offset < len)
    {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const long idle_ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                 now - last_progress)
                                 .count();
        const long idle_limit_ms = offset == 0 ? RTP_TCP_IDLE_TIMEOUT_MS
                                               : RTP_TCP_PARTIAL_PACKET_TIMEOUT_MS;
        if (idle_ms >= idle_limit_ms)
        {
            if (offset == 0)
            {
                g_rtp_tcp_backpressured.store(true);
                errno = EAGAIN;
            }
            else
            {
                errno = ETIMEDOUT;
            }
            return -1;
        }
        if (!g_rtp_worker_running.load() || !g_rtp_transport_configured.load())
        {
            errno = ECANCELED;
            return -1;
        }
        const long remaining_ms = idle_limit_ms - idle_ms;
        const long poll_ms = std::min<long>(RTP_TCP_SEND_POLL_MS, std::max<long>(1, remaining_ms));
        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(sockfd, &write_fds);

        struct timeval timeout;
        timeout.tv_sec = poll_ms / 1000L;
        timeout.tv_usec = (poll_ms % 1000L) * 1000L;

        int ready = select(sockfd + 1, NULL, &write_fds, NULL, &timeout);
        if (ready <= 0)
        {
            if (ready < 0 && errno != EINTR)
                return -1;
            continue;
        }

        // MSG_NOSIGNAL 避免 SIGPIPE 信号导致程序崩溃；MSG_DONTWAIT 避免阻塞。
        ssize_t sent = send(sockfd, data + offset, len - offset, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0)
        {
            offset += (size_t)sent;
            if (bytes_sent)
                *bytes_sent = offset;
            g_rtp_tcp_backpressured.store(false);
            last_progress = std::chrono::steady_clock::now();
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (sent == 0)
            errno = ECONNRESET;
        return -1;
    }
    return 0;
}

// 判断错误是否表示暂时回压，而不是连接已经明确断开。
/**
 * @brief 判断错误是否表示暂时回压，而不是连接已经明确断开。
 * @param error_code 操作状态、结果码或错误类别，具体取值见返回/应答约定。
 * @return 条件表达式 error_code == EAGAIN || error_code == EWOULDBLOCK || error_code == ETIMEDOUT 的布尔结果。
 */
static bool is_tcp_backpressure_error(int error_code)
{
    return error_code == EAGAIN || error_code == EWOULDBLOCK || error_code == ETIMEDOUT;
}

// 调用方持有 g_rtp_mutex。返回 1 表示连接重新可写，0 表示仍在回压，
// -1 表示连接已经明确失效。
/**
 * @brief 调用方持有 g_rtp_mutex。返回 1 表示连接重新可写，0 表示仍在回压，
 * @return 1 表示可写，0 表示暂不可写，-1 表示 socket 或网络错误。
 */
static int probe_rtp_tcp_writable_locked()
{
    // 在已连接 socket 上执行零超时可写探测并检查 SO_ERROR；
    // 区分临时回压与已断开的连接，供发送线程决定等待或重连。
    if (g_rtp_tcp_sock < 0)
    {
        errno = ENOTCONN;
        return -1;
    }

    fd_set read_fds;
    fd_set write_fds;
    fd_set error_fds;
    FD_ZERO(&read_fds);
    FD_ZERO(&write_fds);
    FD_ZERO(&error_fds);
    FD_SET(g_rtp_tcp_sock, &read_fds);
    FD_SET(g_rtp_tcp_sock, &write_fds);
    FD_SET(g_rtp_tcp_sock, &error_fds);
    struct timeval timeout = {0, 0};
    const int ready = select(g_rtp_tcp_sock + 1, &read_fds, &write_fds,
                             &error_fds, &timeout);
    if (ready < 0)
    {
        if (errno == EINTR)
            return 0;
        return -1;
    }
    if (ready == 0)
        return 0;

    int socket_error = 0;
    socklen_t error_len = sizeof(socket_error);
    if (getsockopt(g_rtp_tcp_sock, SOL_SOCKET, SO_ERROR,
                   &socket_error, &error_len) != 0)
        return -1;
    if (socket_error != 0)
    {
        errno = socket_error;
        return -1;
    }

    if (FD_ISSET(g_rtp_tcp_sock, &read_fds))
    {
        uint8_t byte = 0;
        const ssize_t peeked = recv(g_rtp_tcp_sock, &byte, sizeof(byte),
                                    MSG_PEEK | MSG_DONTWAIT);
        if (peeked == 0)
        {
            errno = ECONNRESET;
            return -1;
        }
        if (peeked < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return -1;
    }
    if (FD_ISSET(g_rtp_tcp_sock, &error_fds))
    {
        errno = EIO;
        return -1;
    }
    return FD_ISSET(g_rtp_tcp_sock, &write_fds) ? 1 : 0;
}

// RFC 4571: each RTP packet carried by a TCP byte stream has a 16-bit
// network-order length prefix so the receiver can recover packet boundaries.
/**
 * @brief RFC 4571: each RTP packet carried by a TCP byte stream has a 16-bit
 * @param sockfd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
 * @param packet 待填充的 AVPacket 或 RTP 包数据，具体类型以声明为准。
 * @param packet_len 对应数据区的有效长度，单位为字节。
 * @param stream_corrupted 输出编码流是否发现不一致或不可用的数据。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_tcp_rtp_packet(int sockfd, const uint8_t *packet, size_t packet_len,
                               bool *stream_corrupted)
{
    size_t bytes_sent = 0;
    if (stream_corrupted)
        *stream_corrupted = false;
    if (!packet || packet_len == 0 || packet_len > UINT16_MAX)
    {
        errno = EMSGSIZE;
        return -1;
    }

    // 长度前缀和 RTP 包体作为一个可续传单元，偏移不会跨调用丢失。
    const uint16_t network_len = htons((uint16_t)packet_len);
    std::vector<uint8_t> framed_packet;
    framed_packet.reserve(sizeof(network_len) + packet_len);
    framed_packet.insert(framed_packet.end(),
                         reinterpret_cast<const uint8_t *>(&network_len),
                         reinterpret_cast<const uint8_t *>(&network_len) + sizeof(network_len));
    framed_packet.insert(framed_packet.end(), packet, packet + packet_len);
    if (send_tcp_framed_packet(sockfd, framed_packet.data(), framed_packet.size(),
                               &bytes_sent) != 0)
    {
        if (stream_corrupted && bytes_sent > 0)
            *stream_corrupted = true;
        return -1;
    }
    return 0;
}

// 通过上层回调报告 RTP 网络错误，避免网络线程直接修改业务状态。
/**
 * @brief 通过上层回调报告 RTP 网络错误，避免网络线程直接修改业务状态。
 */
static void report_rtp_network_error()
{
    VideoRtpNetworkErrorCallback callback;
    void *opaque;
    {
        std::lock_guard<std::mutex> lock(g_rtp_callback_mutex);
        callback = g_rtp_error_callback;
        opaque = g_rtp_callback_opaque;
    }
    if (callback)
        callback(opaque);
}

/*
 * @brief 向主站发送 RTP 包（支持 TCP 和 UDP 模式，绑定配置网卡）
 * @param data      NAL 数据（不含起始码）
 * @param len       数据长度
 * @param is_last_packet 当前 RTP 包是否为访问单元最后一个包（用于 marker 位）
 * @param timestamp RTP 时间戳
 * @return 0 成功，-1 失败
 */
/**
 * @brief 构造并发送单个 RTP 负载，按编码类型处理分片和网络异常。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_last_packet 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param timestamp 当前媒体单元的时间戳，时基由对应调用链决定。
 * @param h264 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_rtp_to_master(const uint8_t *data, size_t len, bool is_last_packet,
                              uint32_t timestamp, bool h264)
{
    // fprintf(stderr, "[RTP] send_rtp_to_master called, len=%zu, is_last_packet=%d\n", len, is_last_packet);
    if (len == 0 || data == NULL)
        return -1;

    pthread_mutex_lock(&g_rtp_mutex);

    // ---------- 检查目标地址是否有效 ----------
    if (g_rtp_target_addr.sin_family != AF_INET || g_rtp_target_addr.sin_port == 0)
    {
        fprintf(stderr, "[RTP] Invalid target address\n");
        pthread_mutex_unlock(&g_rtp_mutex);
        report_rtp_network_error();
        return -1;
    }

    bool use_tcp = g_rtp_tcp_mode;
    int ret = 0;

    if (use_tcp)
    {
        if (connect_rtp_tcp_locked() != 0)
        {
            const int connect_error = errno;
            pthread_mutex_unlock(&g_rtp_mutex);
            errno = connect_error;
            return -1;
        }

        // --------- 发送 RTP 包（单包或 FU-A 分片） ----------
        const size_t max_single_payload = RTP_MAX_PACKET_SIZE - 12; // RTP 头部 12 字节
        if (len <= max_single_payload)
        {
            bool stream_corrupted = false;
            // 单个 RTP 包发送
            std::vector<uint8_t> rtp_packet = build_rtp_packet(data, len, is_last_packet, timestamp); // 构建 RTP 包
            // 发送 RTP 包
            if (send_tcp_rtp_packet(g_rtp_tcp_sock, rtp_packet.data(), rtp_packet.size(),
                                    &stream_corrupted) != 0)
            {
                const int send_error = errno;
                const bool backpressure = is_tcp_backpressure_error(send_error);
                bool reconnect_needed = false;
                if (backpressure)
                    ++g_rtp_tcp_backpressure_count;
                fprintf(stderr,
                        "[RTP] TCP send RTP failed: %s (consecutive backpressure=%u)\n",
                        strerror(send_error), g_rtp_tcp_backpressure_count);
                if (stream_corrupted || !backpressure || send_error == ETIMEDOUT)
                {
                    close_rtp_tcp_socket_locked();
                    g_rtp_transport_ready.store(false);
                    schedule_rtp_tcp_retry_locked();
                    reconnect_needed = true;
                }
                pthread_mutex_unlock(&g_rtp_mutex);
                if (reconnect_needed)
                    prepare_rtp_reconnect();
                errno = send_error;
                return -1;
            }
            g_rtp_tcp_backpressure_count = 0;
            pthread_mutex_unlock(&g_rtp_mutex);
            return 0;
        }

        // 大 NAL 按当前编码格式分别使用 RFC 6184 FU-A 或 RFC 7798 FU 分片。
        const size_t nal_header_size = h264 ? 1 : 2;
        if (len <= nal_header_size)
        {
            pthread_mutex_unlock(&g_rtp_mutex);
            return -1;
        }
        const uint8_t nal_type = h264 ? (data[0] & 0x1F) : ((data[0] >> 1) & 0x3F);
        const uint8_t h264_fu_indicator = (data[0] & 0xE0) | 0x1C;
        const uint8_t h265_fu_indicator[2] = {
            static_cast<uint8_t>((data[0] & 0x81) | (49 << 1)), data[1]};
        const uint8_t *nal_payload = data + nal_header_size;
        const size_t nal_payload_len = len - nal_header_size;
        const size_t fu_header_size = h264 ? 2 : 3;
        const size_t fragment_payload_size = RTP_MAX_PACKET_SIZE - 12 - fu_header_size;
        const size_t fragment_count = (nal_payload_len + fragment_payload_size - 1) / fragment_payload_size;
        if (fragment_count > RTP_MAX_FRAGMENTS_PER_NAL)
        {
            fprintf(stderr, "[RTP] reject abnormal NAL len=%zu fragments=%zu\n", len, fragment_count);
            pthread_mutex_unlock(&g_rtp_mutex);
            errno = EMSGSIZE;
            return -1;
        }
        size_t offset = 0;
        bool first_fragment = true;

        while (offset < nal_payload_len)
        {
            bool stream_corrupted = false;
            const size_t chunk_size = std::min(fragment_payload_size, nal_payload_len - offset);
            const bool last_fragment = offset + chunk_size == nal_payload_len;
            const uint8_t fu_header = (first_fragment ? 0x80 : 0x00) |
                                      (last_fragment ? 0x40 : 0x00) | nal_type;
            std::vector<uint8_t> packet;
            packet.reserve(12 + fu_header_size + chunk_size);

            uint8_t rtp_header[12];
            rtp_header[0] = 0x80;
            rtp_header[1] = (last_fragment && is_last_packet ? 0x80 : 0x00) |
                            (h264 ? 96 : 98);
            rtp_header[2] = (g_rtp_seq >> 8) & 0xFF;
            rtp_header[3] = g_rtp_seq & 0xFF;
            g_rtp_seq++;
            rtp_header[4] = (timestamp >> 24) & 0xFF;
            rtp_header[5] = (timestamp >> 16) & 0xFF;
            rtp_header[6] = (timestamp >> 8) & 0xFF;
            rtp_header[7] = timestamp & 0xFF;
            rtp_header[8] = (g_rtp_ssrc >> 24) & 0xFF;
            rtp_header[9] = (g_rtp_ssrc >> 16) & 0xFF;
            rtp_header[10] = (g_rtp_ssrc >> 8) & 0xFF;
            rtp_header[11] = g_rtp_ssrc & 0xFF;
            packet.insert(packet.end(), rtp_header, rtp_header + 12);
            if (h264) {
                packet.push_back(h264_fu_indicator);
                packet.push_back(fu_header);
            } else {
                packet.push_back(h265_fu_indicator[0]);
                packet.push_back(h265_fu_indicator[1]);
                packet.push_back(fu_header);
            }
            packet.insert(packet.end(), nal_payload + offset,
                          nal_payload + offset + chunk_size);

            if (send_tcp_rtp_packet(g_rtp_tcp_sock, packet.data(), packet.size(),
                                    &stream_corrupted) != 0)
            {
                const int send_error = errno;
                const bool backpressure = is_tcp_backpressure_error(send_error);
                bool reconnect_needed = false;
                if (backpressure)
                    ++g_rtp_tcp_backpressure_count;
                fprintf(stderr,
                        "[RTP] TCP send FU-A failed: %s (consecutive backpressure=%u)\n",
                        strerror(send_error), g_rtp_tcp_backpressure_count);
                if (stream_corrupted || !backpressure || send_error == ETIMEDOUT)
                {
                    close_rtp_tcp_socket_locked();
                    g_rtp_transport_ready.store(false);
                    schedule_rtp_tcp_retry_locked();
                    reconnect_needed = true;
                }
                pthread_mutex_unlock(&g_rtp_mutex);
                if (reconnect_needed)
                    prepare_rtp_reconnect();
                errno = send_error;
                return -1;
            }
            offset += chunk_size;
            first_fragment = false;
        }

        g_rtp_tcp_backpressure_count = 0;
        pthread_mutex_unlock(&g_rtp_mutex);
        return 0;
    }

    // ---------- UDP 模式 ----------
    if (g_rtp_sock < 0)
    {
        g_rtp_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_rtp_sock < 0)
        {
            perror("UDP socket creation");
            pthread_mutex_unlock(&g_rtp_mutex);
            report_rtp_network_error();
            return -1;
        }
        // 绑定到配置网卡，确保 RTP 从平台通信链路发出。
        std::string iface_ip;
        if (UdpComm::getIfaceIPv4(g_platform_iface_name, iface_ip))
        {
            struct sockaddr_in local_addr;
            memset(&local_addr, 0, sizeof(local_addr));
            local_addr.sin_family = AF_INET;
            local_addr.sin_port = 0;
            if (inet_pton(AF_INET, iface_ip.c_str(), &local_addr.sin_addr) == 1)
            {
                if (bind(g_rtp_sock, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
                {
                    fprintf(stderr, "[RTP] bind UDP socket to %s failed: %s\n",
                            g_platform_iface_name.c_str(), strerror(errno));
                    close(g_rtp_sock);
                    g_rtp_sock = -1;
                    pthread_mutex_unlock(&g_rtp_mutex);
                    report_rtp_network_error();
                    return -1;
                }
                fprintf(stderr, "[RTP] UDP socket bound to %s IP %s\n",
                        g_platform_iface_name.c_str(), iface_ip.c_str());
            }
        }
        // 保持有限缓冲，网络拥塞时优先丢弃并等待下一个自然 IDR，避免累积长延迟。
        int sndbuf = 256 * 1024;
        if (setsockopt(g_rtp_sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0)
            fprintf(stderr, "[RTP] UDP set send buffer failed: %s\n", strerror(errno));
        uint64_t expected_base = 0;
        (void)g_rtp_timestamp_base_ms.compare_exchange_strong(expected_base, now_ms());
        g_rtp_transport_ready.store(true);
    }

    // ---------- UDP 分片处理 ----------
    if (len + 12 > RTP_MAX_PACKET_SIZE)
    {
        const size_t nal_header_size = h264 ? 1 : 2;
        if (len <= nal_header_size) {
            pthread_mutex_unlock(&g_rtp_mutex);
            errno = EINVAL;
            return -1;
        }
        const uint8_t nal_type = h264 ? (data[0] & 0x1F) : ((data[0] >> 1) & 0x3F);
        const uint8_t h264_fu_indicator = (data[0] & 0xE0) | 0x1C;
        const uint8_t h265_fu_indicator[2] = {
            static_cast<uint8_t>((data[0] & 0x81) | (49 << 1)), data[1]};
        const uint8_t *payload_data = data + nal_header_size;
        size_t payload_len = len - nal_header_size;
        const size_t fu_header_size = h264 ? 2 : 3;
        const size_t fragment_payload_size = RTP_MAX_PACKET_SIZE - 12 - fu_header_size;
        const size_t fragment_count = (payload_len + fragment_payload_size - 1) / fragment_payload_size;
        if (fragment_count > RTP_MAX_FRAGMENTS_PER_NAL)
        {
            fprintf(stderr, "[RTP] reject abnormal UDP NAL len=%zu fragments=%zu\n", len, fragment_count);
            pthread_mutex_unlock(&g_rtp_mutex);
            errno = EMSGSIZE;
            return -1;
        }

        size_t offset = 0;
        uint16_t seq = g_rtp_seq;
        bool first = true;
        ret = 0;
        std::vector<uint8_t> send_buf;
        send_buf.reserve(1500);

        while (offset < payload_len)
        {
            size_t chunk_size = std::min(fragment_payload_size, payload_len - offset);
            uint8_t fu_header = 0;
            if (first)
            {
                fu_header = (1 << 7) | (0 << 6) | nal_type; // S=1
                first = false;
            }
            else if (offset + chunk_size >= payload_len)
            {
                fu_header = (0 << 7) | (1 << 6) | nal_type; // E=1
            }
            else
            {
                fu_header = (0 << 7) | (0 << 6) | nal_type; // S=0, E=0
            }

            uint8_t rtp_header[12];
            rtp_header[0] = 0x80;
            uint8_t marker = ((fu_header & 0x40) && is_last_packet) ? 1 : 0;
            rtp_header[1] = (marker << 7) | (h264 ? 96 : 98);
            rtp_header[2] = (seq >> 8) & 0xFF;
            rtp_header[3] = seq & 0xFF;
            seq++;
            rtp_header[4] = (timestamp >> 24) & 0xFF;
            rtp_header[5] = (timestamp >> 16) & 0xFF;
            rtp_header[6] = (timestamp >> 8) & 0xFF;
            rtp_header[7] = timestamp & 0xFF;
            rtp_header[8] = (g_rtp_ssrc >> 24) & 0xFF;
            rtp_header[9] = (g_rtp_ssrc >> 16) & 0xFF;
            rtp_header[10] = (g_rtp_ssrc >> 8) & 0xFF;
            rtp_header[11] = g_rtp_ssrc & 0xFF;

            send_buf.clear();
            send_buf.insert(send_buf.end(), rtp_header, rtp_header + 12);
            if (h264) {
                send_buf.push_back(h264_fu_indicator);
                send_buf.push_back(fu_header);
            } else {
                send_buf.push_back(h265_fu_indicator[0]);
                send_buf.push_back(h265_fu_indicator[1]);
                send_buf.push_back(fu_header);
            }
            send_buf.insert(send_buf.end(), payload_data + offset, payload_data + offset + chunk_size);
            offset += chunk_size;

            ssize_t sent = sendto(g_rtp_sock, send_buf.data(), send_buf.size(), MSG_DONTWAIT,
                                  (struct sockaddr *)&g_rtp_target_addr, sizeof(g_rtp_target_addr));
            if (sent != (ssize_t)send_buf.size())
            {
                char ip_str[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &g_rtp_target_addr.sin_addr, ip_str, sizeof(ip_str));
                fprintf(stderr, "[RTP] UDP fragment dropped: %s (errno=%d) to %s:%u, size=%zu\n",
                        strerror(errno), errno, ip_str, ntohs(g_rtp_target_addr.sin_port), send_buf.size());
                ret = -1;
                break;
            }
        }
        g_rtp_seq = seq;
        pthread_mutex_unlock(&g_rtp_mutex);
        return ret;
    }

    // ---------- UDP 单包发送 ----------
    std::vector<uint8_t> rtp_packet = build_rtp_packet(data, len, is_last_packet, timestamp);
    ssize_t sent = sendto(g_rtp_sock, rtp_packet.data(), rtp_packet.size(), MSG_DONTWAIT,
                          (struct sockaddr *)&g_rtp_target_addr, sizeof(g_rtp_target_addr));
    if (sent != (ssize_t)rtp_packet.size())
    {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &g_rtp_target_addr.sin_addr, ip_str, sizeof(ip_str));
        fprintf(stderr, "[RTP] UDP packet dropped: %s (errno=%d) to %s:%u, size=%zu\n",
                strerror(errno), errno, ip_str, ntohs(g_rtp_target_addr.sin_port), rtp_packet.size());
        pthread_mutex_unlock(&g_rtp_mutex);
        return -1;
    }

    pthread_mutex_unlock(&g_rtp_mutex);
    return 0;
}

/**
 * @brief 识别指定偏移处的三字节或四字节 Annex B 起始码。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param offset 数据起始偏移，单位为字节。
 * @return 识别到的起始码长度 3 或 4；未匹配返回 0。
 */
static size_t annexb_start_code_length(const uint8_t *data, size_t len, size_t offset)
{
    if (offset + 4 <= len && data[offset] == 0x00 && data[offset + 1] == 0x00 &&
        data[offset + 2] == 0x00 && data[offset + 3] == 0x01)
    {
        return 4;
    }
    if (offset + 3 <= len && data[offset] == 0x00 && data[offset + 1] == 0x00 &&
        data[offset + 2] == 0x01)
    {
        return 3;
    }
    return 0;
}

// 扫描 Annex-B 格式访问单元，判断其中是否包含指定类型的 H.264/H.265 NAL。
/**
 * @brief 扫描 Annex-B 格式访问单元，判断其中是否包含指定类型的 H.264/H.265 NAL。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param nal_type 需要匹配的 H.264/H.265 NAL 类型。
 * @param h264 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool access_unit_has_nal_type(const uint8_t *data, size_t len, uint8_t nal_type,
                                     bool h264)
{
    // 逐个扫描 Annex B 起始码并按 H.264/H.265 头部布局提取 NAL 类型；
    // 只在完整头部存在时比较，避免读取尾部残片。
    bool found_start_code = false;
    if (!data || len == 0)
        return false;

    for (size_t i = 0; i < len;)
    {
        const size_t code_len = annexb_start_code_length(data, len, i);
        if (code_len == 0)
        {
            ++i;
            continue;
        }
        found_start_code = true;
        const size_t nal_offset = i + code_len;
        const size_t header_size = h264 ? 1 : 2;
        if (nal_offset + header_size > len)
            return false;
        const uint8_t current_type = h264 ? (data[nal_offset] & 0x1F)
                                           : ((data[nal_offset] >> 1) & 0x3F);
        if (current_type == nal_type)
            return true;
        i = nal_offset;
    }
    if (found_start_code)
        return false;
    if (!h264 && len < 2)
        return false;
    return (h264 ? (data[0] & 0x1F) : ((data[0] >> 1) & 0x3F)) == nal_type;
}

/**
 * @brief 判断当前 H.264/H.265 访问单元是否含随机接入图像。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool access_unit_is_irap(const uint8_t *data, size_t len)
{
    if (g_rtp_h264.load())
        return access_unit_has_nal_type(data, len, 5, true);
    for (uint8_t type = 16; type <= 23; ++type) {
        if (access_unit_has_nal_type(data, len, type, false))
            return true;
    }
    return false;
}

/**
 * @brief 扫描访问单元并更新 SPS/PPS 或 VPS/SPS/PPS 缓存。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 */
static void cache_access_unit_parameter_sets(const uint8_t *data, size_t len)
{
    // 持参数集缓存锁扫描访问单元，把 H.264 SPS/PPS 或 H.265 VPS/SPS/PPS 保存为带起始码数据，供新连接关键帧前补发。
    if (!data || len == 0)
        return;
    const bool h264 = g_rtp_h264.load();
    std::lock_guard<std::mutex> lock(g_h264_parameter_set_mutex);
    for (size_t cursor = 0; cursor < len;) {
        const size_t code_len = annexb_start_code_length(data, len, cursor);
        if (code_len == 0) {
            ++cursor;
            continue;
        }
        size_t nal_end = cursor + code_len;
        while (nal_end < len && annexb_start_code_length(data, len, nal_end) == 0)
            ++nal_end;
        const size_t nal_start = cursor + code_len;
        if (nal_start < nal_end) {
            const uint8_t type = h264 ? (data[nal_start] & 0x1F)
                                      : ((data[nal_start] >> 1) & 0x3F);
            std::vector<uint8_t> *target = nullptr;
            if (h264 && type == 7) target = &g_h264_sps_annexb;
            else if (h264 && type == 8) target = &g_h264_pps_annexb;
            else if (!h264 && type == 32) target = &g_h265_vps_annexb;
            else if (!h264 && type == 33) target = &g_h265_sps_annexb;
            else if (!h264 && type == 34) target = &g_h265_pps_annexb;
            if (target)
                target->assign(data + cursor, data + nal_end);
        }
        cursor = nal_end;
    }
}

// ==================== H.264/H.265 访问单元发送到主控 ====================
// 标记当前访问单元已经丢失，清空旧队列并让发送流程重新等待完整 IDR。
/**
 * @brief 标记当前访问单元已经丢失，清空旧队列并让发送流程重新等待完整 IDR。
 */
static void mark_rtp_access_unit_lost()
{
    bool first_loss;
    {
        std::lock_guard<std::mutex> lock(g_rtp_queue_mutex);
        // 与 IDR 入队在同一临界区切换恢复状态，避免刚入队的
        // IDR 被清掉后又错误地继续接收 P 帧。
        first_loss = !g_rtp_waiting_for_idr.exchange(true);
        g_rtp_job_queue.clear();
    }
    if (first_loss)
        fprintf(stderr, "[RTP] access unit incomplete, waiting for a new IDR\n");
}

// RTP 后台线程：周期性维护 TCP 连接，按队列顺序发送 AU，并在断流后触发恢复状态。
/**
 * @brief RTP 后台线程：周期性维护 TCP 连接，按队列顺序发送 AU，并在断流后触发恢复状态。
 */
static void rtp_worker_main()
{
    while (g_rtp_worker_running.load())
    {
        // 首次进入线程就发起连接，避免空队列 wait_for 带来固定 1 秒启动等待。
        if (g_rtp_tcp_mode && g_rtp_transport_configured.load() &&
            !g_rtp_transport_ready.load())
        {
            pthread_mutex_lock(&g_rtp_mutex);
            (void)connect_rtp_tcp_locked();
            pthread_mutex_unlock(&g_rtp_mutex);
        }

        bool writable_recovered = false;
        bool connection_failed = false;
        int connection_error = 0;
        if (g_rtp_tcp_mode && g_rtp_transport_configured.load() &&
            g_rtp_transport_ready.load() && g_rtp_tcp_backpressured.load())
        {
            pthread_mutex_lock(&g_rtp_mutex);
            const int writable = probe_rtp_tcp_writable_locked();
            if (writable > 0)
            {
                g_rtp_tcp_backpressured.store(false);
                writable_recovered = true;
            }
            else if (writable < 0)
            {
                connection_error = errno;
                close_rtp_tcp_socket_locked();
                g_rtp_transport_ready.store(false);
                schedule_rtp_tcp_retry_locked();
                connection_failed = true;
            }
            pthread_mutex_unlock(&g_rtp_mutex);

            if (connection_failed)
            {
                fprintf(stderr, "[RTP] TCP connection failed during backpressure: %s\n",
                        strerror(connection_error));
                prepare_rtp_reconnect();
            }
            else if (writable_recovered)
            {
                // 先给对端和内核发送缓冲区留出排空时间，避免立即生成大 IDR 再次回压。
                fprintf(stderr, "[RTP] TCP writable again, waiting for a natural recovery IDR\n");
            }
        }

        std::pair<std::vector<uint8_t>, uint32_t> job;
        {
            std::unique_lock<std::mutex> lock(g_rtp_queue_mutex);
            // 握手和回压期间短周期检查 socket；稳定后恢复低频空闲唤醒。
            const unsigned int wait_ms =
                (g_rtp_tcp_mode && (!g_rtp_transport_ready.load() ||
                                    g_rtp_tcp_backpressured.load()))
                    ? RTP_TCP_CONNECT_POLL_MS
                    : RTP_TCP_CONNECT_RETRY_MS;
            g_rtp_queue_cv.wait_for(lock, std::chrono::milliseconds(wait_ms), []
                                    { return !g_rtp_job_queue.empty() || !g_rtp_worker_running.load(); });
            if (!g_rtp_worker_running.load() && g_rtp_job_queue.empty())
                break;
            if (!g_rtp_job_queue.empty())
            {
                job = std::move(g_rtp_job_queue.front());
                g_rtp_job_queue.pop_front();
                // 唤醒可能正在等待队列空间的编码生产者。
                g_rtp_queue_cv.notify_one();
            }
        }

        if (job.first.empty())
            continue;

        try
        {
            const uint32_t timestamp = job.second;
            g_rtp_last_timestamp.store(timestamp);
            const bool job_is_idr = access_unit_is_irap(job.first.data(), job.first.size());
            const bool job_is_recovery_idr = job_is_idr && g_rtp_waiting_for_idr.load();
            if (send_access_unit_to_master(job.first.data(), job.first.size(), timestamp) != 0)
            {
                mark_rtp_access_unit_lost();
            }
            else if (job_is_idr)
            {
                // 只有 IDR 已完整写入 TCP/UDP 后，才允许后续依赖帧入队。
                if (job_is_recovery_idr)
                    g_rtp_waiting_for_idr.store(false);
                if (!g_rtp_first_idr_sent.exchange(true))
                {
                    const uint64_t connected_ms = g_rtp_connected_ms.load();
                    fprintf(stderr,
                            "[RTP] first IDR sent: bytes=%zu timestamp=%u connect_to_send=%llu ms\n",
                            job.first.size(), timestamp,
                            (unsigned long long)(connected_ms > 0 ? now_ms() - connected_ms : 0));
                }
            }
        }
        catch (const std::exception &e)
        {
            fprintf(stderr, "[RTP] worker exception: %s\n", e.what());
            mark_rtp_access_unit_lost();
        }
        catch (...)
        {
            fprintf(stderr, "[RTP] worker unknown exception\n");
            mark_rtp_access_unit_lost();
        }
    }
}

// 启动 RTP 后台线程；调用方可以重复调用，函数会保证最多存在一个工作线程。
/**
 * @brief 启动 RTP 后台线程；调用方可以重复调用，函数会保证最多存在一个工作线程。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool start_rtp_worker()
{
    std::lock_guard<std::mutex> lock(g_rtp_worker_state_mutex);
    if (!g_rtp_transport_configured.load())
        return false;
    if (g_rtp_worker_running.load())
        return true;
    if (g_rtp_worker_thread.joinable())
    {
        g_rtp_worker_thread.join();
    }
    g_rtp_worker_running.store(true);
    g_rtp_worker_thread = std::thread(rtp_worker_main);
    return true;
}

// 停止 RTP 后台线程，唤醒条件变量并等待线程退出，随后丢弃残留发送任务。
/**
 * @brief 停止 RTP 后台线程，唤醒条件变量并等待线程退出，随后丢弃残留发送任务。
 */
static void stop_rtp_worker()
{
    // 锁内设置工作线程停止条件并唤醒队列等待者；
    // 离开锁后 join，防止发送线程退出时还需要同一把锁而造成死锁。
    {
        std::lock_guard<std::mutex> lock(g_rtp_worker_state_mutex);
        if (!g_rtp_worker_running.load() && !g_rtp_worker_thread.joinable())
            return;
        g_rtp_worker_running.store(false);
    }
    {
        std::lock_guard<std::mutex> lock(g_rtp_queue_mutex);
        g_rtp_job_queue.clear();
    }
    g_rtp_queue_cv.notify_all();
    std::lock_guard<std::mutex> lock(g_rtp_worker_state_mutex);
    if (g_rtp_worker_thread.joinable())
    {
        g_rtp_worker_thread.join();
    }
}

// 接收编码器输出的完整访问单元，做会话状态检查、SPS/PPS 补齐和队列过载处理。
/*
 * @brief 提交一个编码后的 H.264 访问单元到 RTP 发送队列。
 */
void video_rtp_push_access_unit(const uint8_t *data, size_t len, bool is_idr,
                                uint32_t timestamp90k)
{
    if (!data || len == 0)
        return;
    cache_access_unit_parameter_sets(data, len);
    is_idr = is_idr || access_unit_is_irap(data, len);
    if (!video_rtp_is_active())
        return;

    // TCP 建链完成前不入队任何帧。UDP 不需要握手，socket 由 worker 在发送
    // 第一帧时按出口网卡懒创建，因此不能用 transport_ready 拦截 UDP 首帧。
    if (g_rtp_tcp_mode && !g_rtp_transport_ready.load())
        return;
    // 对端未恢复读取前不再生成 IDR 峰值，也不让自然 IDR 反复唤醒发送线程。
    if (g_rtp_tcp_mode && g_rtp_tcp_backpressured.load())
        return;
    if (!is_idr && g_rtp_waiting_for_idr.load())
        return;

    if (!start_rtp_worker())
        return;

    std::vector<uint8_t> payload;
    if (is_idr)
    {
        const bool h264 = g_rtp_h264.load();
        const bool has_vps = !h264 && access_unit_has_nal_type(data, len, 32, false);
        const bool has_sps = access_unit_has_nal_type(data, len, h264 ? 7 : 33, h264);
        const bool has_pps = access_unit_has_nal_type(data, len, h264 ? 8 : 34, h264);
        std::lock_guard<std::mutex> lock(g_h264_parameter_set_mutex);
        const size_t prefix_size = (!h264 && !has_vps ? g_h265_vps_annexb.size() : 0) +
                                   (has_sps ? 0 : h264 ? g_h264_sps_annexb.size() : g_h265_sps_annexb.size()) +
                                   (has_pps ? 0 : h264 ? g_h264_pps_annexb.size() : g_h265_pps_annexb.size());
        payload.reserve(prefix_size + len);
        if (!h264 && !has_vps)
            payload.insert(payload.end(), g_h265_vps_annexb.begin(), g_h265_vps_annexb.end());
        if (!has_sps && h264)
            payload.insert(payload.end(), g_h264_sps_annexb.begin(), g_h264_sps_annexb.end());
        else if (!has_sps)
            payload.insert(payload.end(), g_h265_sps_annexb.begin(), g_h265_sps_annexb.end());
        if (!has_pps && h264)
            payload.insert(payload.end(), g_h264_pps_annexb.begin(), g_h264_pps_annexb.end());
        else if (!has_pps)
            payload.insert(payload.end(), g_h265_pps_annexb.begin(), g_h265_pps_annexb.end());
        payload.insert(payload.end(), data, data + len);
    }
    else
    {
        payload.assign(data, data + len);
    }
    bool overflow = false;
    size_t dropped_frames = 0;
    {
        std::lock_guard<std::mutex> lock(g_rtp_queue_mutex);
        if (!g_rtp_transport_configured.load())
            return;
        if (g_rtp_job_queue.size() >= RTP_JOB_QUEUE_MAX)
        {
            ++g_h264_stats.rtp_queue_overflow_count;
            // 实时视频丢弃过时排队帧，不反向阻塞编码线程。
            dropped_frames = g_rtp_job_queue.size();
            g_rtp_job_queue.clear();
            overflow = !is_idr && !g_rtp_waiting_for_idr.exchange(true);
        }
        if (!g_rtp_waiting_for_idr.load() || is_idr)
        {
            if (is_idr)
            {
                const bool first_idr = g_rtp_waiting_for_idr.load();
                // IDR 之前排队的帧已经过时；恢复期间要等 IDR 完整发出后才放行 P 帧。
                g_rtp_job_queue.clear();
                if (first_idr && g_rtp_tcp_mode && !g_rtp_first_idr_sent.load())
                {
                    const uint64_t connected_ms = g_rtp_connected_ms.load();
                    fprintf(stderr, "[RTP] first IDR ready %llu ms after TCP connected\n",
                            (unsigned long long)(connected_ms > 0 ? now_ms() - connected_ms : 0));
                }
            }
            g_rtp_job_queue.emplace_back(std::move(payload), timestamp90k);
            if (g_rtp_job_queue.size() > g_h264_stats.rtp_queue_high_water)
                g_h264_stats.rtp_queue_high_water = g_rtp_job_queue.size();
        }
    }
    if (overflow)
    {
        if (g_rtp_tcp_mode)
        {
            fprintf(stderr,
                    "[RTP] TCP send queue overflow, dropped %zu stale frames and wait for IDR\n",
                    dropped_frames);
        }
        else
        {
            fprintf(stderr,
                    "[RTP] send queue overflow, dropped %zu stale frames and request encoder IDR\n",
                    dropped_frames);
            (void)request_rtp_encoder_idr("send queue overflow");
        }
    }
    g_rtp_queue_cv.notify_one();
}

// 将一个 Annex-B 访问单元拆成 NALU，按 RTP 单包或 FU-A 分片格式发送到主控。
// TCP 模式额外套用 RFC4571 长度前缀，UDP 模式直接通过 sendto() 发出 RTP 包。
/**
 * @brief 将一个 Annex-B 访问单元拆成 NALU，按 RTP 单包或 FU-A 分片格式发送到主控。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param timestamp 当前媒体单元的时间戳，时基由对应调用链决定。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int send_access_unit_to_master(const uint8_t *data, size_t len,
                                     uint32_t timestamp)
{
    if (!data || len == 0)
        return -1;

    std::vector<std::pair<size_t, size_t>> nals;
    size_t current_nal_start = 0;
    bool found_start_code = false;

    for (size_t i = 0; i < len;)
    {
        const size_t code_len = annexb_start_code_length(data, len, i);
        if (code_len == 0)
        {
            ++i;
            continue;
        }

        if (found_start_code && current_nal_start < i)
        {
            nals.push_back(std::make_pair(current_nal_start, i - current_nal_start));
        }
        found_start_code = true;
        current_nal_start = i + code_len;
        i += code_len;
    }

    if (!found_start_code)
    {
        nals.push_back(std::make_pair(0, len));
    }
    else if (current_nal_start < len)
    {
        nals.push_back(std::make_pair(current_nal_start, len - current_nal_start));
    }

    if (nals.empty())
        return -1;

    const bool h264 = g_rtp_h264.load();
    const uint8_t payload_type = h264 ? 96 : 98;
    // TCP 下先按 RFC4571 包边界组装，再逐包发送。发送偏移只属于当前包，
    // 因此当前包零字节回压时可以放弃剩余 AU 而不破坏 TCP 字节流。
    pthread_mutex_lock(&g_rtp_mutex);
    if (g_rtp_tcp_mode)
    {
        if (connect_rtp_tcp_locked() != 0)
        {
            const int connect_error = errno;
            pthread_mutex_unlock(&g_rtp_mutex);
            errno = connect_error;
            return -1;
        }

        const size_t max_single_payload = RTP_MAX_PACKET_SIZE - 12;
        std::vector<std::vector<uint8_t>> tcp_packets;
        size_t tcp_total_bytes = 0;
        auto append_packet = [&](const uint8_t *payload, size_t payload_len,
                                 bool marker) {
            const uint16_t rfc4571_len = htons((uint16_t)(12 + payload_len));
            const uint32_t ssrc = g_rtp_ssrc;
            std::vector<uint8_t> framed_packet;
            framed_packet.reserve(sizeof(rfc4571_len) + 12 + payload_len);
            framed_packet.insert(framed_packet.end(),
                                 reinterpret_cast<const uint8_t *>(&rfc4571_len),
                                 reinterpret_cast<const uint8_t *>(&rfc4571_len) + sizeof(rfc4571_len));
            framed_packet.push_back(0x80);
            framed_packet.push_back((marker ? 0x80 : 0x00) | payload_type);
            framed_packet.push_back((g_rtp_seq >> 8) & 0xFF);
            framed_packet.push_back(g_rtp_seq & 0xFF);
            ++g_rtp_seq;
            framed_packet.push_back((timestamp >> 24) & 0xFF);
            framed_packet.push_back((timestamp >> 16) & 0xFF);
            framed_packet.push_back((timestamp >> 8) & 0xFF);
            framed_packet.push_back(timestamp & 0xFF);
            framed_packet.push_back((ssrc >> 24) & 0xFF);
            framed_packet.push_back((ssrc >> 16) & 0xFF);
            framed_packet.push_back((ssrc >> 8) & 0xFF);
            framed_packet.push_back(ssrc & 0xFF);
            framed_packet.insert(framed_packet.end(), payload, payload + payload_len);
            tcp_total_bytes += framed_packet.size();
            tcp_packets.emplace_back(std::move(framed_packet));
        };

        for (size_t i = 0; i < nals.size(); ++i)
        {
            const uint8_t *nal = data + nals[i].first;
            const size_t nal_len = nals[i].second;
            const bool last_nal = i + 1 == nals.size();
            const size_t nal_header_size = h264 ? 1 : 2;
            if (nal_len <= max_single_payload)
            {
                append_packet(nal, nal_len, last_nal);
                continue;
            }
            if (nal_len <= nal_header_size)
            {
                pthread_mutex_unlock(&g_rtp_mutex);
                errno = EINVAL;
                return -1;
            }

            const size_t payload_len = nal_len - nal_header_size;
            const size_t fu_header_size = h264 ? 2 : 3;
            const size_t max_chunk = RTP_MAX_PACKET_SIZE - 12 - fu_header_size;
            const size_t fragment_count = (payload_len + max_chunk - 1) / max_chunk;
            if (fragment_count > RTP_MAX_FRAGMENTS_PER_NAL)
            {
                fprintf(stderr, "[RTP] reject abnormal NAL len=%zu fragments=%zu\n",
                        nal_len, fragment_count);
                pthread_mutex_unlock(&g_rtp_mutex);
                errno = EMSGSIZE;
                return -1;
            }

            const uint8_t nal_type = h264 ? (nal[0] & 0x1F) : ((nal[0] >> 1) & 0x3F);
            const uint8_t h264_fu_indicator = (nal[0] & 0xE0) | 0x1C;
            const uint8_t h265_fu_indicator[2] = {
                static_cast<uint8_t>((nal[0] & 0x81) | (49 << 1)), nal[1]};
            for (size_t offset = 0; offset < payload_len;)
            {
                const size_t chunk_size = std::min(max_chunk, payload_len - offset);
                const bool first = offset == 0;
                const bool last = offset + chunk_size == payload_len;
                std::vector<uint8_t> fu_payload;
                fu_payload.reserve(fu_header_size + chunk_size);
                if (h264) {
                    fu_payload.push_back(h264_fu_indicator);
                } else {
                    fu_payload.push_back(h265_fu_indicator[0]);
                    fu_payload.push_back(h265_fu_indicator[1]);
                }
                fu_payload.push_back((first ? 0x80 : 0x00) |
                                     (last ? 0x40 : 0x00) | nal_type);
                fu_payload.insert(fu_payload.end(), nal + nal_header_size + offset,
                                  nal + nal_header_size + offset + chunk_size);
                append_packet(fu_payload.data(), fu_payload.size(), last && last_nal);
                offset += chunk_size;
            }
        }

        size_t au_bytes_sent = 0;
        for (size_t packet_index = 0; packet_index < tcp_packets.size(); ++packet_index)
        {
            size_t packet_bytes_sent = 0;
            const std::vector<uint8_t> &framed_packet = tcp_packets[packet_index];
            if (send_tcp_framed_packet(g_rtp_tcp_sock, framed_packet.data(),
                                       framed_packet.size(), &packet_bytes_sent) == 0)
            {
                au_bytes_sent += framed_packet.size();
                continue;
            }

            const int send_error = errno;
            const bool backpressure = is_tcp_backpressure_error(send_error);
            const bool current_packet_partial = packet_bytes_sent > 0;
            bool reconnect_needed = false;
            au_bytes_sent += packet_bytes_sent;
            if (backpressure)
                ++g_rtp_tcp_backpressure_count;
            fprintf(stderr,
                    "[RTP] TCP send AU failed: %s, bytes=%zu/%zu, packet=%zu/%zu"
                    " (consecutive backpressure=%u)\n",
                    strerror(send_error), au_bytes_sent, tcp_total_bytes,
                    packet_index + 1, tcp_packets.size(), g_rtp_tcp_backpressure_count);
            const bool backpressure_limit_reached =
                backpressure &&
                g_rtp_tcp_backpressure_count >= RTP_TCP_BACKPRESSURE_RECONNECT_COUNT;
            if (current_packet_partial || !backpressure || send_error == ETIMEDOUT ||
                backpressure_limit_reached)
            {
                if (backpressure_limit_reached)
                    fprintf(stderr, "[RTP] TCP backpressure limit reached, reconnecting\n");
                close_rtp_tcp_socket_locked();
                g_rtp_transport_ready.store(false);
                schedule_rtp_tcp_retry_locked();
                reconnect_needed = true;
            }
            else
            {
                fprintf(stderr,
                        "[RTP] TCP zero-progress backpressure, retaining connection until writable\n");
            }
            pthread_mutex_unlock(&g_rtp_mutex);
            if (reconnect_needed)
                prepare_rtp_reconnect();
            errno = send_error;
            return -1;
        }
        g_rtp_tcp_backpressure_count = 0;
        pthread_mutex_unlock(&g_rtp_mutex);
        return 0;
    }
    pthread_mutex_unlock(&g_rtp_mutex);

    for (size_t i = 0; i < nals.size(); ++i)
    {
        const uint8_t *nal = data + nals[i].first;
        const bool is_last_nal = (i + 1 == nals.size());
        if (send_rtp_to_master(nal, nals[i].second, is_last_nal, timestamp, h264) != 0)
        {
            return -1;
        }
    }
    return 0;
}
