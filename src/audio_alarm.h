/**
 * @file audio_alarm.h
 * @brief 本地告警音频、配置热加载、播放限频及广播共享音频硬件。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_AUDIO_ALARM_H
#define ONVIF_AUDIO_ALARM_H

#include "audio_broadcast_g711.h"

#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/types.h>

// 音频告警管理器：负责音频文件校验、ADEC 解码、AO 播放、告警限频和配置热加载。
/** @brief 本地告警播放器及广播共享 ADEC/AO 资源的仲裁器。 */
class AudioAlarm
{
public:
    // 当前告警音频文件格式；格式决定帧解析方式和 ADEC 初始化参数。
    /** @brief 本地告警文件格式，决定帧解析和 ADEC 适配器。 */
    enum class Format
    {
        AAC,
        MP3
    };

    // 获取进程内唯一的音频告警管理器实例。
    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static AudioAlarm &instance();

    // 加载音频文件并启动后台播放线程。
    /**
     * @brief 加载音频文件并启动后台播放线程。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool start();

    // 停止后台播放线程并释放 AO/ADEC 音频资源。
    /**
     * @brief 停止后台播放线程并释放 AO/ADEC 音频资源。
     */
    void stop();

    // 重新读取配置和音频文件，使更新后的告警音频立即生效。
    /**
     * @brief 重新读取配置和音频文件，使更新后的告警音频立即生效。
     * @return 条件表达式 start() 的布尔结果。
     */
    bool reload();

    // 提交一次告警播放请求；内部会按配置的时间窗口和次数限制进行限频。
    /**
     * @brief 提交一次告警播放请求；内部会按配置的时间窗口和次数限制进行限频。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool trigger();

    // 设置输出音量，范围由底层 AO 支持的 dB 区间决定。
    /**
     * @brief 设置输出音量，范围由底层 AO 支持的 dB 区间决定。
     * @param volume_db 音频输出音量，单位为 dB，允许范围为 -121 至 6。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool set_volume_db(int volume_db);

    // 广播独占共用的 AO/ADEC，直到调用 end_broadcast() 释放。
    /**
     * @brief 独占并初始化 G.711 ADEC、AO、MPP 绑定和 MMZ 流缓冲区。
     * @param sample_rate 音频采样率，单位为 Hz。
     * @param codec G.711 编码类型，0 为 A-law，1 为 μ-law。
     * @return 0 表示成功；1 表示广播、本地播放或待播请求占用输出；3 表示音频初始化失败。
     * @note 与本地告警互斥；锁内完成设备切换，成功后直到 end_broadcast 前独占 ADEC/AO。
     * @note G.711 负载交给 SDK 解码，AO 使用 16 位 PCM；本接口不读取本地告警文件。
     */
    uint16_t begin_broadcast(uint32_t sample_rate, uint8_t codec);
    /**
     * @brief 将 RTP 裸 G.711 字节重组为 SDK 帧后阻塞提交广播 ADEC。
     * @param data G.711 压缩字节，不包含 RTP 头。
     * @param size 压缩数据字节数，允许范围为 1~4096。
     * @return 所有完整帧提交成功时返回 true；不足一帧的样本暂存至后续调用。
     * @note 仅由广播接收线程调用；该线程退出后才能 end_broadcast，避免 MMZ 释放与写入竞争。
     */
    bool write_broadcast(const uint8_t *data, size_t size);
    /**
     * @brief 回收广播解码输出链路与共享 MMZ，恢复本地告警供电状态。
     */
    void end_broadcast();
    /**
     * @brief 合并本地告警和广播的供电需求并设置低有效 GPIO70。
     * @param enabled 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool set_output_power(bool enabled);

    // 返回检测目标状态需要保持的时间间隔，单位为毫秒。
    /**
     * @brief 返回检测目标状态需要保持的时间间隔，单位为毫秒。
     * @return 检测目标持续消失后允许再次触发告警的间隔，单位为毫秒。
     */
    uint64_t target_clear_interval_ms();

    // 校验文件是否由完整且连续的 AAC ADTS 或 MP3 帧组成。
    /**
     * @brief 校验文件是否由完整且连续的 AAC ADTS 或 MP3 帧组成。
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param format AAC ADTS 或 MP3 文件格式。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool validate_file(const std::string &path, Format format);

private:
    // 私有构造和析构配合单例使用，禁止外部复制管理器状态。
    /**
     * @brief 私有构造和析构配合单例使用，禁止外部复制管理器状态。
     */
    AudioAlarm();
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~AudioAlarm();
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    AudioAlarm(const AudioAlarm &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    AudioAlarm &operator=(const AudioAlarm &) = delete;

    // 后台工作线程入口，等待 pending_ 后执行一次完整音频播放。
    /**
     * @brief 后台工作线程入口，等待 pending_ 后执行一次完整音频播放。
     */
    void worker_main();

    // 读取音频文件、校验帧格式并提取采样率和声道数。
    /**
     * @brief 读取音频文件、校验帧格式并提取采样率和声道数。
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param format AAC ADTS 或 MP3 文件格式。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool load_audio(const std::string &path, Format format);

    // 在 mutex_ 保护下读取 alarm.conf，并在文件变化时应用新配置。
    /**
     * @brief 在 mutex_ 保护下读取 alarm.conf，并在文件变化时应用新配置。
     */
    void refresh_config_locked();

    // 初始化音频系统、ADEC、AO，并建立 ADEC 到 AO 的 MPP 绑定。
    /**
     * @brief 为当前告警文件格式初始化 ADEC/AO 并建立解码输出绑定。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool init_ao();

    // 按绑定关系逆序关闭 AO/ADEC 并释放音频系统资源。
    /**
     * @brief 按绑定关系逆序关闭 AO/ADEC 并释放音频系统资源。
     */
    void deinit_ao();

    // 将内存中的压缩音频逐帧送入 ADEC，等待 AO 播放完成。
    /**
     * @brief 将内存中的压缩音频逐帧送入 ADEC，等待 AO 播放完成。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool play_once();

    /// 保护播放状态、配置参数和告警时间队列。
    std::mutex mutex_;

    /// 用于唤醒或停止后台播放线程。
    std::condition_variable condition_;

    /// 执行实际音频解码和播放的后台线程。
    std::thread worker_;

    /// 最近一段时间内的告警时间戳，用于滑动窗口限频。
    std::deque<uint64_t> alarm_times_ms_;

    /// 后台线程运行状态和是否存在待播放告警。
    bool running_;
    /** @brief 本地告警是否还有一次等待播放的请求。 */
    bool pending_;
    /** @brief 本地告警工作线程是否正在访问播放链路。 */
    bool playing_ = false;
    /** @brief 广播是否独占共享 ADEC/AO 资源。 */
    bool broadcast_reserved_ = false;
    /** @brief 本地告警最近一次要求的功放供电状态。 */
    bool output_power_requested_ = false;
    /** @brief 广播 MMZ 流缓冲区的物理地址。 */
    uint64_t broadcast_phys_ = 0;
    /** @brief 广播 MMZ 流缓冲区的虚拟映射，容量为 4096 字节。 */
    uint8_t *broadcast_buffer_ = nullptr;
    /** @brief 仅供广播使用的 SDK G.711 帧重组器，不参与 AAC/MP3 告警。 */
    BroadcastG711Framer broadcast_framer_;
    /** @brief 当前广播成功提交的 SDK 音频帧数，不等同于 RTP 包数。 */
    uint64_t broadcast_frames_ = 0;
    /** @brief 当前广播下一次队列/封装统计时间，使用单调时钟毫秒数。 */
    uint64_t broadcast_report_ms_ = 0;

    /// 音频系统、AAC/MP3 解码器、ADEC 通道和 AO 通道的初始化状态。
    bool audio_initialized_;
    /** @brief AAC 解码适配器是否已成功初始化。 */
    bool aac_initialized_;
    /** @brief MP3 解码适配器是否已成功初始化。 */
    bool mp3_initialized_;
    /** @brief ADEC 通道是否已创建。 */
    bool adec_started_;
    /** @brief ADEC 到 AO 的 MPP 绑定是否已建立。 */
    bool bound_;
    /** @brief AO 输出设备是否已启用。 */
    bool ao_started_;

    /// AO 设备和通道编号。
    int ao_dev_;
    /** @brief 音频输出通道编号。 */
    int ao_chn_;

    /// 当前音频流的采样率和声道数，用于配置 AIO 属性。
    uint32_t sample_rate_;
    /** @brief 当前本地告警文件的声道数量。 */
    uint16_t channels_;

    /// 配置文件中的开关、音量和告警限频参数。
    bool enabled_;
    /** @brief AO 输出音量，单位为 dB。 */
    int volume_db_;
    /** @brief 本地告警限频窗口长度，单位为分钟。 */
    uint32_t alarm_window_minutes_;
    /** @brief 限频窗口内允许的最大告警次数。 */
    uint32_t alarm_max_count_;
    /** @brief 目标消失后解除告警锁定的间隔，单位为秒。 */
    uint32_t target_clear_seconds_;

    /// 配置文件身份信息，用于检测文件是否发生变化。
    time_t config_mtime_;
    /** @brief 上次已应用配置文件的大小。 */
    off_t config_size_;
    /** @brief 上次已应用配置文件的 inode，用于识别原子替换。 */
    ino_t config_inode_;
    /** @brief 是否已报告当前配置读取错误，避免重复刷日志。 */
    bool config_error_reported_;

    /// 当前加载的音频格式和完整压缩音频数据。
    Format format_;
    /** @brief 内存中完整的 AAC/MP3 压缩文件数据。 */
    std::vector<uint8_t> audio_;
};

#endif
