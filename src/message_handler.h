/**
 * @file message_handler.h
 * @brief 终端控制协议、握手心跳、监测线程和照片/文件/媒体会话状态机。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef MESSAGE_HANDLER_H
#define MESSAGE_HANDLER_H

#include "udp_comm.h"
#include "audio_broadcast.h"
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>
#include <atomic>
#include <functional>
#include <pthread.h>

/** @brief 控制协议、周期任务和媒体/照片/文件状态机的业务协调器。 */
class MessageHandler
{
public:
    /** @brief A7H 目标字段：类别、置信度和归一化矩形坐标。 */
    struct AiAlarmTarget
    {
        /** @brief A7H 目标类别编号。 */
        uint8_t type;
        /** @brief A7H 目标置信度字段。 */
        uint8_t confidence;
        /** @brief 目标框左边界，归一化到 0~255。 */
        uint8_t left;
        /** @brief 目标框上边界，归一化到 0~255。 */
        uint8_t top;
        /** @brief 目标框右边界，归一化到 0~255。 */
        uint8_t right;
        /** @brief 目标框下边界，归一化到 0~255。 */
        uint8_t bottom;
    };

    /** @brief 完整文件发布后的应用处理回调，返回协议状态码。 */
    using FileReceivedHandler = std::function<uint16_t(const std::string &file_name,
                                                       const std::string &file_path,
                                                       uint8_t file_type)>;
    /** @brief 启动视频传输的注入回调，返回是否成功。 */
    using VideoTransportStartHandler = std::function<bool(bool tcp_mode, uint32_t dest_ip,
                                                          uint16_t dest_port, uint32_t ssrc)>;
    /** @brief 停止当前视频传输的注入回调。 */
    using VideoTransportStopHandler = std::function<void()>;

    /**
     * @brief 初始化 MessageHandler 的状态和资源句柄；实际资源申请由后续初始化接口完成。
     * @param udp 共享 UDP 通信对象，生命周期必须覆盖处理器。
     */
    explicit MessageHandler(UdpComm &udp);
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~MessageHandler();

    /**
     * @brief 加载终端配置并注册控制协议回调。
     */
    void init();
    // 在 UDP 监听线程启动后发送首次开机联络包，避免握手响应丢失。
    /**
     * @brief 在 UDP 监听线程启动后发送首次开机联络包，避免握手响应丢失。
     */
    void startProtocol();
    // 停止协议定时、UDP 分发和广播，供主程序在关闭 UDP 前调用。
    /**
     * @brief 停止协议定时、UDP 分发和广播，供主程序在关闭 UDP 前调用。
     */
    void stopProtocol();
    /**
     * @brief 推进握手、校时、心跳、照片和告警重试等周期状态机。
     */
    void tick();

    // 文件完整落盘后按文件名分派操作；返回协议状态码（0 表示成功）。
    /**
     * @brief 文件完整落盘后按文件名分派操作；返回协议状态码（0 表示成功）。
     * @param handler 业务回调；调用时机与生命周期见接口说明。
     */
    void setFileReceivedHandler(FileReceivedHandler handler);

    // 4G 状态由 MessageHandler 统一采集，并同时用于心跳和视频水印。
    /**
     * @brief 4G 状态由 MessageHandler 统一采集，并同时用于心跳和视频水印。
     * @param serial_device Linux 设备节点路径。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool startSignalMonitor(const char *serial_device = "/dev/ttyUSB0");
    // 停止 4G 信号监测线程
    /**
     * @brief 停止 4G 信号监测线程
     */
    void stopSignalMonitor();
    // 获取信号强度（0-100），返回 true 表示信号有效，false 表示信号无效。
    /**
     * @brief 获取信号强度（0-100），返回 true 表示信号有效，false 表示信号无效。
     * @param signal_strength 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     * @return 当前 AT+CSQ 结果有效时返回 true，并写入 0~100 的信号强度；否则返回 false。
     */
    bool getSignalStrength(uint8_t *signal_strength) const;
    // 启动 ADS1115 电压采集；连续 3 次失败后电压值为 0xFF。
    /**
     * @brief 启动 ADS1115 电压采集；连续 3 次失败后电压值为 0xFF。
     * @param i2c_device Linux 设备节点路径。
     * @param address 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool startVoltageMonitor(const char *i2c_device = "/dev/i2c-7", uint8_t address = 0x48);
    /**
     * @brief 设置电压采样停止标志并等待监测线程退出。
     */
    void stopVoltageMonitor();
    // 电池电压以 0.1V 为单位，例如 12.0V 返回 120；0xFF 表示采集无效。
    /**
     * @brief 电池电压以 0.1V 为单位，例如 12.0V 返回 120；0xFF 表示采集无效。
     * @return 以 0.1 V 为单位的电池电压；0xFF 表示采样无效。
     */
    uint8_t getBatteryVoltage() const;
    // 电池电压以 0.01V 为单位，例如 12.00V 返回 1200；0xFFFF 表示采集无效。
    /**
     * @brief 电池电压以 0.01V 为单位，例如 12.00V 返回 1200；0xFFFF 表示采集无效。
     * @return 以 0.01 V 为单位的电池电压；0xFFFF 表示采样无效。
     */
    uint16_t getBatteryVoltageCentivolts() const;

    // 同时更新心跳状态；电压以 0.1V 为单位，0xFF 表示采集无效。
    /**
     * @brief 同时更新心跳状态；电压以 0.1V 为单位，0xFF 表示采集无效。
     * @param signal_strength 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     * @param battery_voltage 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     */
    void updateHeartbeatStatus(uint8_t signal_strength, uint8_t battery_voltage);

    // 照片上传接口（供主循环调用）
    /**
     * @brief 照片上传接口（供主循环调用）
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     * @param channel 协议通道号，从 1 开始计数。
     * @param preset 预置位或巡航编号，具体支持范围取决于摄像机。
     * @param capture_timestamp_ms 抓拍时刻的毫秒时间戳，0 时由上传流程选择当前时间。
     * @return 成功提交到照片上传状态机时返回 true；忙或参数无效时返回 false。
     */
    bool start_photo_transfer(const uint8_t *data, size_t size, uint8_t channel,
                              uint8_t preset, uint64_t capture_timestamp_ms = 0);
    /**
     * @brief 查询照片上传状态机是否处于空闲态。
     * @return 照片状态为 PHOTO_IDLE 时返回 true。
     */
    bool is_photo_transfer_idle() const { return photo_state_ == PHOTO_IDLE; }

    // 抓拍时上报智能分析告警（A7H），收到主站 AAH 后停止重发。
    /**
     * @brief 抓拍时上报智能分析告警（A7H），收到主站 AAH 后停止重发。
     * @param channel 协议通道号，从 1 开始计数。
     * @param preset 预置位或巡航编号，具体支持范围取决于摄像机。
     * @param targets AI 目标集合，内容由协议结构定义。
     * @param image_path 配套图像路径，用于告警关联或结果落盘。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool report_ai_alarm(uint8_t channel, uint8_t preset,
                         const std::vector<AiAlarmTarget> &targets,
                         const std::string &image_path);

    // 获取拍照配置
    /**
     * @brief 获取拍照配置
     * @return 返回 photo_channel_。
     */
    uint8_t get_photo_channel() const { return photo_channel_; }
    // 最近一次上传使用的预置位；尚未上传时为当前位置(0)。
    /**
     * @brief 最近一次上传使用的预置位；尚未上传时为当前位置(0)。
     * @return 返回 photo_upload_preset_。
     */
    uint8_t get_photo_preset() const { return photo_upload_preset_; }

    // 视频传输状态查询
    /**
     * @brief 视频传输状态查询
     * @return 当前视频会话 active 标志。
     */
    bool isVideoTransmitting() const;

    // 注入视频传输层，协议处理器不直接依赖 RTP/MPP 实现。
    /**
     * @brief 注入视频传输层，协议处理器不直接依赖 RTP/MPP 实现。
     * @param start_handler 业务回调；调用时机与生命周期见接口说明。
     * @param stop_handler 业务回调；调用时机与生命周期见接口说明。
     */
    void setVideoTransportHandlers(VideoTransportStartHandler start_handler,
                                   VideoTransportStopHandler stop_handler);

    // 获取视频传输目标信息（IP、端口、SSRC）
    /**
     * @brief 获取视频传输目标信息（IP、端口、SSRC）
     * @param ip 输出目标 IPv4 地址，网络字节序；指针不能为空。
     * @param port 输出目标端口，主机字节序；指针不能为空。
     * @param ssrc 输出当前 SSRC，主机序整数；指针不能为空。
     * @return 存在活动视频会话时写入目标 IP、端口和 SSRC 并返回 true；否则返回 false。
     */
    bool getVideoTarget(uint32_t *ip, uint16_t *port, uint32_t *ssrc) const;

    // RTP 建链或发送失败时回报 89H 网络错误并停止当前会话。
    /**
     * @brief RTP 建链或发送失败时回报 89H 网络错误并停止当前会话。
     */
    void reportVideoNetworkError();

private:
    // ----- 配置结构 -----
    /** @brief 持久化终端配置；单位和协议字段由各成员注释规定。 */
    struct DeviceConfig
    {
        std::string password;       ///< 密码
        uint8_t heartbeat_interval; ///< 心跳间隔（分钟）
        uint16_t collect_interval;  ///< 采集间隔（秒）
        uint16_t sleep_duration;    ///< 休眠时长（秒）
        uint16_t online_duration;   ///< 在线时长（秒）
        uint8_t restart_day;        ///< 重启时间
        uint8_t restart_hour;       ///< 重启时间
        uint8_t restart_minute;     ///< 重启时间
        std::string cipher;         ///< 配置协议使用的加密串。
        std::string https_ca_file;  ///< D4H HTTPS 自定义 CA PEM；空值使用 OpenSSL 默认 CA
    };

    /** @brief 单组拍照时刻与预置位配置。 */
    struct PhotoScheduleEntry
    {
        /** @brief 计划拍照小时，范围为 0~23。 */
        uint8_t hour;
        /** @brief 计划拍照分钟，范围为 0~59。 */
        uint8_t minute;
        /** @brief 计划抓拍使用的摄像机预置位。 */
        uint8_t preset;
    };

    /** @brief F0H~F3H 文件接收状态、临时文件及分包接收位图。 */
    struct IncomingFileState
    {
        /** @brief 文件接收会话当前是否活动。 */
        bool active;
        /** @brief 当前接收文件的协议类型。 */
        uint8_t file_type;
        /** @brief 声明的文件总字节数。 */
        uint32_t file_size;
        /** @brief 文件预期分包总数。 */
        uint32_t total_packets;
        /** @brief 已接收的不同分包数量。 */
        uint32_t received_packet_count;
        /** @brief 收到的重复分包数量。 */
        uint32_t duplicate_packet_count;
        /** @brief 是否已判定主站包序号的端序。 */
        bool packet_number_order_known;
        /** @brief true 表示分包序号使用小端兼容解析。 */
        bool packet_number_little_endian;
        /** @brief 持有的文件或 socket 描述符，-1 表示无效。 */
        int fd;
        /** @brief 经过校验的接收文件名称。 */
        std::string file_name;
        /** @brief 尚未校验发布的临时文件路径。 */
        std::string temporary_path;
        /** @brief 校验完成后发布的正式文件路径。 */
        std::string final_path;
        /** @brief 分包接收位图，下标对应协议分包序号。 */
        std::vector<bool> received_packets;
        /** @brief 本次文件接收开始的单调时刻。 */
        std::chrono::steady_clock::time_point transfer_start_time;
        /** @brief 最近一次有效文件数据活动的单调时刻。 */
        std::chrono::steady_clock::time_point last_activity;
    };

    // 视频传输状态
    /** @brief 当前视频会话参数；active 为原子值，其余字段由 video_mutex_ 保护。 */
    struct VideoState
    {
        std::atomic<bool> active; ///< 是否正在传输
        uint8_t channel;          ///< 视频通道
        uint8_t stream_type;      ///< 0主码流，1子码流
        uint8_t protocol;         ///< 0 UDP，1 TCP
        uint32_t dest_ip;         ///< 目标IP（网络序）
        uint16_t dest_port;       ///< 目标端口（网络序）
        uint32_t ssrc;            ///< SSRC（网络序）
    };

    // 照片上传状态机
    /** @brief 照片从请求确认、分包发送到结束确认的状态机阶段。 */
    enum PhotoSendState
    {
        PHOTO_IDLE,         ///< 空闲状态
        PHOTO_WAIT_84H_ACK, ///< 等待 84H ACK
        PHOTO_SENDING,      ///< 正在发送
        PHOTO_WAIT_END,     ///< 等待照片结束
        PHOTO_ENDING        // 照片结束
    };

    /// ----- 成员变量 -----
    UdpComm &udp_;
    /** @brief 本处理器管理的单路语音广播会话。 */
    AudioBroadcast audio_broadcast_;
    /**
     * @brief 处理 A2H 广播请求，先回显原命令再启动接收。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     */
    void onStartAudioPacket(const uint8_t *data, size_t size);
    /**
     * @brief 校验 A3H 数据长度和会话标识并返回停止结果。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     */
    void onStopAudioPacket(const uint8_t *data, size_t size);
    /**
     * @brief 按通道、两字节结果码和 SSRC 构造 A2H/A3H 应答。
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param channel 协议通道号，从 1 开始计数。
     * @param result 操作状态、结果码或错误类别，具体取值见返回/应答约定。
     * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
     * @note 数据域固定 7 字节：通道 1 字节、结果码 2 字节、SSRC 4 字节；多字节字段为大端。
     */
    void sendAudioResult(uint8_t ctrl, uint8_t channel, uint16_t result, uint32_t ssrc);

    std::atomic<bool> hello_confirmed_; ///< 是否已收到 HELLO
    std::atomic<bool> time_synced_;     ///< 是否已收到时间同步响应
    bool time_sync_request_pending_;    ///< 是否已发送时间同步请求

    std::chrono::steady_clock::time_point last_hello_send_time_;        ///< 最后一次发送 HELLO
    std::chrono::steady_clock::time_point last_time_sync_request_time_; ///< 最后一次发送时间同步请求
    std::chrono::steady_clock::time_point last_heartbeat_send_time_;    ///< 最后一次发送心跳
    std::chrono::steady_clock::time_point last_periodic_photo_time_;    ///< 最后一次发送拍照请求
    pthread_mutex_t time_sync_mutex_;                                   ///< 时间同步锁
    pthread_mutex_t heartbeat_mutex_;                                   ///< 心跳锁
    pthread_mutex_t protocol_mutex_;                                    ///< HELLO 发送锁
    std::atomic<uint8_t> signal_strength_;                              ///< 信号强度
    std::atomic<uint8_t> battery_voltage_;                              ///< 电池电压，0.1V单位
    std::atomic<uint16_t> battery_voltage_centivolts_;                  ///< 电池电压，0.01V单位
    std::atomic<uint8_t> heartbeat_interval_minutes_;                   ///< 心跳周期（分钟）
    std::atomic<bool> signal_valid_;                                    ///< AT+CSQ 是否有效
    std::atomic<bool> signal_monitor_stop_;                             ///< 4G 监测线程停止标志
    pthread_t signal_monitor_thread_;                                   ///< 4G 监测线程
    /** @brief 4G 信号监测 pthread 是否已创建并需要 join。 */
    bool signal_monitor_started_;
    std::atomic<bool> voltage_valid_;                                   ///< ADS1115 最近采集状态
    std::atomic<bool> voltage_monitor_stop_;                            ///< 电压监测线程停止标志
    std::atomic<bool> voltage_initial_ready_;                           ///< 首次有效值或连续失败结果已就绪
    pthread_t voltage_monitor_thread_;                                  ///< ADS1115 电压监测线程
    /** @brief ADS1115 监测 pthread 是否已创建并需要 join。 */
    bool voltage_monitor_started_;
    /** @brief 电池采样使用的 I2C 设备路径。 */
    std::string voltage_i2c_device_;
    /** @brief ADS1115 的 7 位 I2C 从地址。 */
    uint8_t voltage_i2c_address_;
    std::atomic<bool> protocol_timer_stop_; ///< 协议定时线程停止标志
    pthread_t protocol_timer_thread_;       ///< 协议定时线程
    /** @brief 协议定时 pthread 是否已创建并需要 join。 */
    bool protocol_timer_started_;
    bool iccid_query_completed_; ///< 本次程序运行是否已查询 SIM ICCID
    /** @brief AT+CSQ 与 ICCID 查询所用串口路径。 */
    std::string signal_serial_device_;
    uint8_t last_heartbeat_data_[8];  ///< 最后一次发送的 HEARTBEAT 数据
    bool heartbeat_response_pending_; ///< 是否已发送心跳

    IncomingFileState incoming_file_; ///< F0H-F3H 文件接收状态
    /** @brief 是否存在可供重复结束请求复用的文件状态。 */
    bool last_file_status_valid_;
    /** @brief 最近一次文件处理结果码。 */
    uint16_t last_file_status_;
    /** @brief 最近一次文件结果记录的单调时刻。 */
    std::chrono::steady_clock::time_point last_file_status_time_;
    /** @brief 保护文件接收会话和最终结果缓存的互斥量。 */
    pthread_mutex_t file_transfer_mutex_;
    /** @brief 完整发布文件后执行的业务回调。 */
    FileReceivedHandler file_received_handler_;

    DeviceConfig config_;          ///< 设备配置
    std::string config_file_path_; ///< 配置文件路径

    /// 拍照时间表
    uint8_t photo_channel_;                          ///< 拍照通道
    std::vector<PhotoScheduleEntry> photo_schedule_; ///< 拍照时间表

    /// 照片传输状态
    PhotoSendState photo_state_;                                     ///< 照片传输状态
    uint8_t photo_upload_channel_;                                   ///< 拍照通道
    uint8_t photo_upload_preset_;                                    ///< 拍照预置位
    uint8_t photo_time_[6];                                          ///< 拍照时间
    uint8_t photo_84h_payload_[10];                                  ///< 84H 数据
    std::vector<uint8_t> photo_data_;                                ///< 照片数据
    uint16_t total_packets_;                                         ///< 总包数
    uint16_t current_packet_index_;                                  ///< 当前包索引
    std::vector<bool> packet_sent_;                                  ///< 包是否已发送
    std::chrono::steady_clock::time_point photo_send_start_time_;    ///< 照片发送开始时间
    std::chrono::steady_clock::time_point photo_last_packet_time_;   ///< 最后一次发送照片数据包时间
    int photo_retry_count_;                                          ///< 照片发送重试次数
    int photo_84h_retry_count_;                                      ///< 84H 发送重试次数
    std::chrono::steady_clock::time_point photo_84h_last_send_time_; ///< 最后一次发送 84H
    pthread_mutex_t ai_alarm_mutex_;                                 ///< A7H 状态锁
    bool ai_alarm_pending_;                                          ///< 是否等待 AAH
    std::vector<uint8_t> ai_alarm_payload_;                          ///< A7H 数据域
    std::string ai_alarm_image_path_;                                ///< 与告警配套的本地 JPEG
    uint8_t ai_alarm_ack_key_[8];                                    ///< AAH 匹配字段：通道、预置位、时间
    std::chrono::steady_clock::time_point ai_alarm_last_send_time_;  ///< 最近一次发送 A7H
    int ai_alarm_retry_count_;                                       ///< A7H 已发送次数
    static const size_t PACKET_SIZE = 1024;                          ///< 数据包大小

    /// 视频传输状态
    VideoState video_state_;              ///< 视频传输状态
    mutable pthread_mutex_t video_mutex_; ///< 保护 video_state_（除 active 外）
    /** @brief 注入的视频网络启动实现。 */
    VideoTransportStartHandler video_transport_start_handler_;
    /** @brief 注入的视频网络停止实现。 */
    VideoTransportStopHandler video_transport_stop_handler_;

    // ----- 私有函数 -----
    // 配置管理
    /**
     * @brief 配置管理
     */
    void setDefaultConfig();                        ///< 设置默认配置
    /**
     * @brief 加载配置
     * @param path 文件或目录路径；具体用途见函数说明。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool loadConfig(const std::string &path);       ///< 加载配置
    /**
     * @brief 保存配置
     * @param path 文件或目录路径；具体用途见函数说明。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     * @note 当前仅检查文件是否成功打开；返回 true 不保证后续写入或关闭阶段成功。
     */
    bool saveConfig(const std::string &path) const; ///< 保存配置
    /**
     * @brief 更新配置
     * @param new_cfg 待应用的设备配置或解析后的选项集合。
     */
    void updateConfig(const DeviceConfig &new_cfg); ///< 更新配置

    // 发送函数
    /**
     * @brief 发送函数
     */
    void sendHello();                                                                             ///< 发送 HELLO
    /**
     * @brief 发送时间同步请求
     * @param force true 时绕过通常的请求间隔检查。
     */
    void sendTimeSyncRequest(bool force = false);                                                 ///< 发送时间同步请求
    /**
     * @brief 发送心跳
     * @param signal_strength 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     * @param battery_voltage 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     */
    void sendHeartbeat(uint8_t signal_strength, uint8_t battery_voltage);                          ///< 发送心跳
    /**
     * @brief 兼容旧回调，不延迟周期心跳
     * @param received_ctrl 控制字，用于识别协议操作或对应应答。
     */
    void deferHeartbeat(uint8_t received_ctrl);                                                   ///< 兼容旧回调，不延迟周期心跳
    /**
     * @brief 是否已到心跳间隔
     * @param now 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
     * @param interval_sec 等待、超时或调度间隔，单位为秒。
     * @return 条件表达式 due 的布尔结果。
     */
    bool isHeartbeatDue(const std::chrono::steady_clock::time_point &now, uint64_t interval_sec); ///< 是否已到心跳间隔
    /**
     * @brief 4G 信号监测线程入口
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    static void *signalMonitorThreadEntry(void *arg);                                             ///< 4G 信号监测线程入口
    /**
     * @brief 4G 信号监测循环
     */
    void signalMonitorLoop();                                                                     ///< 4G 信号监测循环
    /**
     * @brief 等待 4G 信号监测线程停止
     * @param seconds 等待、超时或调度间隔，单位为秒。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool waitSignalMonitorStop(int seconds) const;                                                ///< 等待 4G 信号监测线程停止
    /**
     * @brief ADS1115 监测线程入口
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    static void *voltageMonitorThreadEntry(void *arg);                                            ///< ADS1115 监测线程入口
    /**
     * @brief ADS1115 电压监测循环
     */
    void voltageMonitorLoop();                                                                    ///< ADS1115 电压监测循环
    /**
     * @brief 可中断的电压采样等待
     * @param milliseconds 超时或等待间隔，单位为毫秒。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool waitVoltageMonitorStop(int milliseconds) const;                                         ///< 可中断的电压采样等待
    /**
     * @brief 协议定时线程入口
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    static void *protocolTimerThreadEntry(void *arg);                                             ///< 协议定时线程入口
    /**
     * @brief 协议定时循环
     */
    void protocolTimerLoop();                                                                     ///< 协议定时循环
    /**
     * @brief 停止协议定时线程
     */
    void stopProtocolTimer();                                                                     ///< 停止协议定时线程
    /**
     * @brief 清理超时文件传输
     * @param now 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
     */
    void checkFileTransferTimeout(const std::chrono::steady_clock::time_point &now);              ///< 清理超时文件传输
    /**
     * @brief 重置文件状态（需持锁）
     * @param remove_temporary_file true 时同时删除尚未发布的临时文件。
     * @note 调用者必须持有 file_transfer_mutex_。
     */
    void resetIncomingFileLocked(bool remove_temporary_file);                                     ///< 重置文件状态（需持锁）
    /**
     * @brief 发送 F0H-F3H 数据帧
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     * @note 虽然沿用文件传输命名，此通用封包函数也用于 A2H/A3H 等控制应答。
     */
    bool sendFileProtocolPacket(uint8_t ctrl, const uint8_t *data, size_t data_len);              ///< 发送 F0H-F3H 数据帧
    /**
     * @brief F0H 错误响应
     */
    void sendFileErrorResponse();                                                                 ///< F0H 错误响应
    /**
     * @brief F2H 状态响应
     * @param status_code 操作状态、结果码或错误类别，具体取值见返回/应答约定。
     */
    void sendFileEndResponse(uint16_t status_code);                                               ///< F2H 状态响应
    /**
     * @brief F3H 缺包请求
     * @param missing_packets 需要向主站请求补发的数据包序号集合。
     */
    void sendMissingPacketRequests(const std::vector<uint16_t> &missing_packets);                 ///< F3H 缺包请求
    /**
     * @brief 发送重启错误响应
     */
    void sendRestartErrorResponse();                                                              ///< 发送重启错误响应
    /**
     * @brief 发送密码错误响应
     */
    void sendPasswordErrorResponse();                                                             ///< 发送密码错误响应
    /**
     * @brief 发送配置错误响应
     */
    void sendConfigErrorResponse();                                                               ///< 发送配置错误响应
    /**
     * @brief 发送拍照时间表错误响应
     */
    void sendPhotoScheduleErrorResponse();                                                        ///< 发送拍照时间表错误响应
    /**
     * @brief 构建开始视频错误包
     * @param channel 协议通道号，从 1 开始计数。
     * @param error_code 操作状态、结果码或错误类别，具体取值见返回/应答约定。
     * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
     */
    void sendStartVideoError(uint8_t channel, uint16_t error_code, uint32_t ssrc);                ///< 构建开始视频错误包
    /**
     * @brief 构建停止视频响应包
     * @param channel 协议通道号，从 1 开始计数。
     * @param result_code 操作状态、结果码或错误类别，具体取值见返回/应答约定。
     * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
     */
    void sendStopVideoResponse(uint8_t channel, uint16_t result_code, uint32_t ssrc);             ///< 构建停止视频响应包

    // 包构建
    /**
     * @brief 构建开机联络包
     * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param len 对应数据区的有效长度，单位为字节。
     */
    void buildHelloPacket(uint8_t *buf, size_t *len);                                                       ///< 构建开机联络包
    /**
     * @brief 构建时间同步请求包
     * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param len 对应数据区的有效长度，单位为字节。
     */
    void buildTimeSyncRequestPacket(uint8_t *buf, size_t *len);                                             ///< 构建时间同步请求包
    /**
     * @brief 构建心跳包
     * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param len 对应数据区的有效长度，单位为字节。
     * @param signal_strength 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     * @param battery_voltage 心跳信号强度或电池电压字段；无效值与单位见接口约定。
     */
    void buildHeartbeatPacket(uint8_t *buf, size_t *len, uint8_t signal_strength, uint8_t battery_voltage); ///< 构建心跳包

    // 原有协议回调
    /**
     * @brief 开机联络 协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onHelloPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);         ///< 开机联络 协议回调
    /**
     * @brief 时间同步协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onTimeSyncPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);      ///< 时间同步协议回调
    /**
     * @brief 设置密码协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onSetPasswordPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);   ///< 设置密码协议回调
    /**
     * @brief 配置协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onConfigPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);        ///< 配置协议回调
    /**
     * @brief 心跳协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onHeartbeatPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);     ///< 心跳协议回调
    /**
     * @brief 重启协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onRestartPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);       ///< 重启协议回调
    /**
     * @brief 拍照时间表协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onPhotoSchedulePacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src); ///< 拍照时间表协议回调

    // 拍照协议回调
    /**
     * @brief 拍照协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onPhotoRequestPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);       ///< 拍照请求协议回调
    /**
     * @brief 拍照上传请求协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onPhotoUploadRequestPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src); ///< 拍照上传请求协议回调
    /**
     * @brief 拍照结束确认协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onPhotoEndAckPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);        ///< 拍照结束确认协议回调
    /**
     * @brief 重传协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onRetransmitPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);         ///< 重传协议回调
    /**
     * @brief A7H 入站查询/异常报文
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onAiAlarmReportPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);     ///< A7H 入站查询/异常报文
    /**
     * @brief AAH 智能分析告警应答
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onAiAlarmAckPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);       ///< AAH 智能分析告警应答

    // 新协议回调
    /**
     * @brief 开始视频协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onStartVideoPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);    ///< 开始视频协议回调
    /**
     * @brief 停止视频协议回调
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onStopVideoPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);     ///< 停止视频协议回调
    /**
     * @brief D4H HTTP 文件下发
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onHttpFileDownloadPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src); ///< D4H HTTP 文件下发
    /**
     * @brief F0H 文件开始
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onFileStartPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);     ///< F0H 文件开始
    /**
     * @brief F1H 文件数据
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onFileDataPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);      ///< F1H 文件数据
    /**
     * @brief F2H 文件结束
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param data_len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     */
    void onFileEndPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src);       ///< F2H 文件结束

    // 照片传输内部函数
    /**
     * @brief 照片传输内部函数
     */
    void send_84h_request(); ///< 发送 84H 请求
    /**
     * @brief 发送下一包照片数据
     */
    void send_next_packet(); ///< 发送下一包照片数据
    /**
     * @brief 发送照片结束包
     */
    void send_photo_end();   ///< 发送照片结束包
    /**
     * @brief 发送 A7H 智能分析告警
     */
    void send_ai_alarm();     ///< 发送 A7H 智能分析告警
    /**
     * @brief A7H 重发耗尽后保存告警数据域
     * @param payload 输入数据；可访问范围由对应长度参数限定。
     * @param image_path 配套图像路径，用于告警关联或结果落盘。
     */
    void save_pending_ai_alarm(const std::vector<uint8_t> &payload,
                               const std::string &image_path); ///< A7H 重发耗尽后保存告警数据域

    // 系统时间
    /**
     * @brief 系统时间
     * @param year 2000 年起算的年份偏移，例如 26 表示 2026 年。
     * @param month 协议日期时间分量；年份偏移规则见时间设置实现。
     * @param day 协议日期时间分量；年份偏移规则见时间设置实现。
     * @param hour 协议日期时间分量；年份偏移规则见时间设置实现。
     * @param minute 协议日期时间分量；年份偏移规则见时间设置实现。
     * @param second 协议日期时间分量；年份偏移规则见时间设置实现。
     * @return 日期通过校验且系统时间设置成功时返回 true，否则返回 false。
     */
    bool setSystemTime(uint8_t year, uint8_t month, uint8_t day,
                       uint8_t hour, uint8_t minute, uint8_t second); ///< 设置系统时间
};

#endif
