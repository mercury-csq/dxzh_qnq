/**
 * @file audio_broadcast.h
 * @brief A2H/A3H 广播会话、UDP 穿透握手与 TCP/RTP 音频接收。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef AUDIO_BROADCAST_H
#define AUDIO_BROADCAST_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <thread>
#include <netinet/in.h>

/** @brief 单路广播会话控制器；控制调用串行化，接收由独立线程执行。 */
class AudioBroadcast
{
public:
    /** @brief 广播错误回调：通道号、结果码和 SSRC。 */
    using ErrorHandler = std::function<void(uint8_t, uint16_t, uint32_t)>;
    /**
     * @brief 保存错误回调，创建尚未占用设备和 socket 的广播控制器。
     * @param error_handler 错误回调，接收通道、错误码和 SSRC；调用时机见 activate。
     */
    explicit AudioBroadcast(ErrorHandler error_handler);
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~AudioBroadcast();

    // 控制接口由 UDP 分发线程串行调用。
    /**
     * @brief 校验 A2H 的 27 字节数据域并预留音频输出与网络资源。
     * @param data A2H 原始数据域：通道、编码、采样率索引、位宽、协议、IP、端口和 SSRC。
     * @param size 必须为 27 字节。
     * @param device_id 有效的 6 字节本机终端号，复制到媒体链路握手包。
     * @return 0 表示准备成功；1 表示音频忙；3 表示参数或音频初始化失败；4 表示 socket 准备失败。
     * @note 控制线程串行调用；prepare 成功后必须 activate 或 shutdown。
     * @note 16 字节地址按尾部 NUL/空格填充的 IPv4 文本解析；端口和 SSRC 字段为大端。
     */
    uint16_t prepare(const uint8_t *data, size_t size, const uint8_t *device_id);
    /**
     * @brief 在 A2H 原命令应答发出后启动广播接收线程。
     * @note 必须在 A2H 原命令回显成功后调用；错误回调在接收线程或启动失败路径执行。
     */
    void activate(); ///< A2H 原命令回显发送成功后调用。
    /**
     * @brief 仅在通道与 SSRC 匹配活动广播时停止接收和播放。
     * @param channel 请求停止的通道，当前仅允许 1。
     * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
     * @return 0 表示成功；1 表示当前 SSRC 不存在；2 表示通道错误。错误请求不结束当前会话。
     */
    uint16_t stop(uint8_t channel, uint32_t ssrc);
    /**
     * @brief 停止并等待接收线程，随后释放广播资源；可重复调用。
     * @note 应先停止 UDP 分发；禁止从本对象的接收线程调用，以免 join 自身。
     */
    void shutdown(); ///< 停止 UDP 分发后调用。

private:
    /**
     * @brief 完成 UDP/TCP 建链握手，循环接收 RTP 并在退出时回收会话。
     */
    void receive_main();
    /**
     * @brief 以短周期 poll 等待 socket 事件，同时响应停止请求。
     * @param events poll 事件掩码，例如 POLLIN 或 POLLOUT。
     * @param timeout_ms 超时或等待间隔，单位为毫秒。
     * @return 目标事件就绪时返回 true；停止、超时或 poll 错误时返回 false。
     */
    bool wait_socket(short events, int timeout_ms);
    /**
     * @brief 处理非阻塞 socket 的短写和可重试错误，发送全部字节。
     * @param data 要完整发送的数据缓冲区。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 全部字节发送成功时返回 true；停止、超时或不可重试错误时返回 false。
     */
    bool send_bytes(const uint8_t *data, size_t size);
    /**
     * @brief 从 TCP 连续读取指定字节数，保留分段接收进度。
     * @param data 接收缓冲区，至少可写 size 字节。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 全部字节接收成功时返回 true；停止、超时、断线或不可重试错误时返回 false。
     */
    bool receive_bytes(uint8_t *data, size_t size);
    /**
     * @brief 解析 RTP 头及负载，仅将当前 SSRC 的有效 G.711 数据送入解码器。
     * @param data 完整 RTP 包，包含固定头和可选头。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 有效负载成功提交或包被过滤时返回 true；ADEC 提交失败时返回 false。
     */
    bool play_rtp(const uint8_t *data, size_t size);
    /**
     * @brief 关闭当前 socket 并归还广播独占的 ADEC/AO 资源。
     */
    void cleanup();

    /**
     * @brief 按 5 秒窗口记录收包和解码提交累计值；不打印每个音频包。
     * @param final 为 true 时忽略时间窗口，打印退出统计。
     */
    void log_stats(bool final = false);

    /** @brief 由业务层提供的广播错误上报回调。 */
    ErrorHandler error_handler_;
    /** @brief 广播接收工作线程。 */
    std::thread worker_;
    /** @brief 当前广播会话是否活动的原子标志。 */
    std::atomic<bool> active_{false};
    /** @brief 通知广播收发循环退出的原子停止标志。 */
    std::atomic<bool> stopping_{false};
    /** @brief 广播接收 socket，-1 表示未持有。 */
    int socket_ = -1;
    /** @brief 发送端 IPv4 与端口，字段采用 socket 所需网络序。 */
    sockaddr_in server_{};
    /** @brief 媒体链路握手身份：1 字节通道和 6 字节终端号。 */
    uint8_t identity_[7]{};
    /** @brief G.711 编码，0 为 A-law，1 为 μ-law。 */
    uint8_t codec_ = 0;
    /** @brief true 使用 TCP/RFC 4571，false 使用 UDP。 */
    bool tcp_ = false;
    /** @brief 当前广播 RTP 会话的主机序 SSRC。 */
    uint32_t ssrc_ = 0;
    /** @brief TCP 媒体连接内锁定的实际 RTP SSRC，不改变 A3H 使用的请求标识。 */
    uint32_t media_ssrc_ = 0;
    bool media_ssrc_locked_ = false;
    /** @brief 是否已接收首个有效 RTP 序号。 */
    bool have_sequence_ = false;
    /** @brief 最近一个接受的 16 位 RTP 序号，用于重复/迟到过滤。 */
    uint16_t sequence_ = 0;
    uint64_t received_packets_ = 0, played_packets_ = 0, payload_bytes_ = 0;
    uint64_t invalid_packets_ = 0, ssrc_drops_ = 0, type_drops_ = 0, late_drops_ = 0;
    uint64_t missing_packets_ = 0;
    bool have_timestamp_ = false;
    uint32_t last_timestamp_ = 0;
    uint64_t timestamp_advance_ = 0;
    uint64_t stats_last_packets_ = 0, stats_last_bytes_ = 0, stats_last_timestamp_advance_ = 0;
    std::chrono::steady_clock::time_point stats_time_;
};

#endif
