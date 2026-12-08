/**
 * @file audio_alarm.cpp
 * @brief 本地告警音频、配置热加载、播放限频及广播共享音频硬件。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "audio_alarm.h"
#include "default_config.h"
#include "gpio_control.h"

#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <sstream>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "ot_audio_aac_adp.h"
#include "ot_audio_mp3_adp.h"
#include "ot_common_adec.h"
#include "ot_common_aio.h"
#include "ot_acodec.h"
#include "ss_audio_aac_adp.h"
#include "ss_audio_mp3_adp.h"
#include "ss_mpi_audio.h"
#include "ss_mpi_sys_mem.h"
#include "ss_mpi_sys_bind.h"
}
}
namespace {
const uint32_t kDefaultAlarmWindowMinutes = 20;
const uint32_t kDefaultAlarmMaxCount = 10;
const uint32_t kDefaultTargetClearSeconds = 60;
const uint32_t kMaxAlarmWindowMinutes = 24U * 60U;
const uint32_t kMaxAlarmCount = 1000;
const uint32_t kMaxTargetClearSeconds = 24U * 60U * 60U;
const int kAdecChannel = 0;
const int kAoDevice = 0;
const int kAoChannel = 0;
const int kAudioPowerGpio = 70;
const int kMinVolumeDb = -121;
const int kMaxVolumeDb = 6;
const uint32_t kAdtsSampleRates[] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025, 8000, 7350
};

const char *kAacPath = "/opt/sample/svp/data/audio/alarm_audio.aac";
const char *kMp3Path = "/opt/sample/svp/data/audio/alarm_audio.mp3";
const char *kConfigPath = default_config::path(default_config::File::Alarm);

/**
 * @brief 配置板载 DAC 时钟和输出；仅启用 AO 不会替代模拟 Codec 初始化。
 * @param rate 采样率，单位为 Hz。
 * @return Codec 配置成功时返回 true；设备打开或 ioctl 失败时返回 false。
 */
bool configure_output_codec(uint32_t rate)
{
#ifdef OT_ACODEC_TYPE_INNER
    const uint32_t rates[] = {8000, 11025, 12000, 16000, 22050, 24000,
                              32000, 44100, 48000, 64000, 96000};
    const ot_acodec_fs selectors[] = {OT_ACODEC_FS_8000, OT_ACODEC_FS_11025,
        OT_ACODEC_FS_12000, OT_ACODEC_FS_16000, OT_ACODEC_FS_22050,
        OT_ACODEC_FS_24000, OT_ACODEC_FS_32000, OT_ACODEC_FS_44100,
        OT_ACODEC_FS_48000, OT_ACODEC_FS_64000, OT_ACODEC_FS_96000};
    uint32_t fs = 0;
    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i)
        if (rates[i] == rate)
            fs = selectors[i];
    if (!fs)
        return false;
    const int fd = open("/dev/acodec", O_RDWR | O_CLOEXEC);
    if (fd < 0)
    {
        std::fprintf(stderr, "[audio-output] open /dev/acodec failed: %s\n", std::strerror(errno));
        return false;
    }
    uint32_t unmute = 0;
    int output_db = 0; // 模拟输出使用 0 dB，音量仍由 AO/alarm.conf 控制。
    const char *stage = "reset";
    bool ok = false;
    do
    {
        if (ioctl(fd, OT_ACODEC_SOFT_RESET_CTRL) < 0)
            break;
        stage = "sample-rate";
        if (ioctl(fd, OT_ACODEC_SET_I2S1_FS, &fs) < 0)
            break;
        stage = "output-volume";
        if (ioctl(fd, OT_ACODEC_SET_OUTPUT_VOLUME, &output_db) < 0)
            break;
        stage = "DAC-left-unmute";
        if (ioctl(fd, OT_ACODEC_SET_DACL_MUTE, &unmute) < 0)
            break;
        stage = "DAC-right-unmute";
        if (ioctl(fd, OT_ACODEC_SET_DACR_MUTE, &unmute) < 0)
            break;
        ok = true;
    } while (false);
    const int saved_errno = errno;
    close(fd);
    std::fprintf(stderr, "[audio-output] codec rate=%u output=0dB %s stage=%s errno=%d\n",
                 rate, ok ? "ready" : "FAILED", stage, ok ? 0 : saved_errno);
    return ok;
#else
    (void)rate;
    return true;
#endif
}

/**
 * @brief 保留具体 SDK 操作名与返回码，便于区分设备初始化和收包故障。
 * @param result SDK 操作结果。
 * @param stage 失败时打印的操作名称。
 * @return result 为 TD_SUCCESS 时返回 true，否则返回 false。
 */
bool audio_step(td_s32 result, const char *stage)
{
    if (result == TD_SUCCESS)
        return true;
    std::fprintf(stderr, "[audio-output] %s failed ret=%#x\n", stage, result);
    return false;
}

/**
 * @brief 使用单调时钟记录告警时间，避免系统校时导致限频窗口倒退或突然跳变。
 * @return 用于当前超时或调度流程的毫秒时间值。
 */
uint64_t monotonic_ms()
{
    // 使用单调时钟记录告警时间，避免系统校时导致限频窗口倒退或突然跳变。
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/**
 * @brief 解析 AAC ADTS 帧头，提取完整帧长度、采样率和声道数，供校验及 ADEC 配置使用。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param size 对应数据区的有效长度，单位为字节。
 * @param frame_size 输出当前压缩音频帧长度，单位为字节。
 * @param sample_rate 音频采样率，单位为 Hz。
 * @param channels 输出解析得到的音频声道数量。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool parse_adts_header(const uint8_t *data, size_t size, size_t *frame_size,
                       uint32_t *sample_rate, uint16_t *channels)
{
    // 解析 AAC ADTS 帧头，提取完整帧长度、采样率和声道数，供校验及 ADEC 配置使用。
    if (!data || size < 7 || data[0] != 0xff || (data[1] & 0xf6) != 0xf0)
        return false;
    const uint8_t rate_index = static_cast<uint8_t>((data[2] >> 2) & 0x0f);
    if (rate_index >= sizeof(kAdtsSampleRates) / sizeof(kAdtsSampleRates[0]))
        return false;
    const uint16_t channel_config = static_cast<uint16_t>(((data[2] & 0x01) << 2) |
                                                           ((data[3] >> 6) & 0x03));
    if (channel_config == 0 || channel_config > 2)
        return false;
    const size_t header_size = (data[1] & 0x01) ? 7U : 9U;
    const size_t frame = (static_cast<size_t>(data[3] & 0x03) << 11) |
                         (static_cast<size_t>(data[4]) << 3) |
                         ((data[5] >> 5) & 0x07);
    if (frame < header_size || frame > size)
        return false;
    *frame_size = frame;
    *sample_rate = kAdtsSampleRates[rate_index];
    *channels = channel_config;
    return true;
}

/**
 * @brief 解析 MP3 帧头并根据 MPEG 版本、码率和采样率计算当前帧长度。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param size 对应数据区的有效长度，单位为字节。
 * @param frame_size 输出当前压缩音频帧长度，单位为字节。
 * @param sample_rate 音频采样率，单位为 Hz。
 * @param channels 输出解析得到的音频声道数量。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool parse_mp3_header(const uint8_t *data, size_t size, size_t *frame_size,
                      uint32_t *sample_rate, uint16_t *channels)
{
    // 解析 MP3 帧头并根据 MPEG 版本、码率和采样率计算当前帧长度。
    if (!data || size < 4 || data[0] != 0xff || (data[1] & 0xe0) != 0xe0)
        return false;
    const uint32_t version = (data[1] >> 3) & 0x03;
    const uint32_t layer = (data[1] >> 1) & 0x03;
    const uint32_t bitrate_index = (data[2] >> 4) & 0x0f;
    const uint32_t sample_index = (data[2] >> 2) & 0x03;
    const uint32_t padding = (data[2] >> 1) & 0x01;
    if (version == 1 || layer != 1 || bitrate_index == 0 || bitrate_index == 15 ||
        sample_index == 3)
        return false;
    static const uint32_t mpeg1_bitrates[] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint32_t mpeg2_bitrates[] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const uint32_t base_rates[] = {44100, 48000, 32000};
    const bool mpeg1 = version == 3;
    const uint32_t divisor = mpeg1 ? 1 : (version == 2 ? 2 : 4);
    const uint32_t rate = base_rates[sample_index] / divisor;
    const uint32_t bitrate = (mpeg1 ? mpeg1_bitrates : mpeg2_bitrates)[bitrate_index] * 1000;
    const uint32_t frame = (mpeg1 ? 144000 : 72000) * bitrate / rate + padding;
    if (frame < 4 || frame > size)
        return false;
    *frame_size = frame;
    *sample_rate = rate;
    *channels = ((data[3] >> 6) & 0x03) == 3 ? 1 : 2;
    return true;
}

}

/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
AudioAlarm &AudioAlarm::instance()
{
    // 返回进程内唯一的音频告警管理器实例。
    static AudioAlarm alarm;
    return alarm;
}

/*
 * @brief 私有构造和析构配合单例使用，禁止外部复制管理器状态。
 */
AudioAlarm::AudioAlarm()
    : running_(false), pending_(false), audio_initialized_(false), aac_initialized_(false),
      adec_started_(false), mp3_initialized_(false), bound_(false), ao_started_(false),
      ao_dev_(kAoDevice), ao_chn_(kAoChannel), sample_rate_(0), channels_(0),
      enabled_(true), volume_db_(0), alarm_window_minutes_(kDefaultAlarmWindowMinutes),
      alarm_max_count_(kDefaultAlarmMaxCount),
      target_clear_seconds_(kDefaultTargetClearSeconds), config_mtime_(0), config_size_(-1),
      config_inode_(0), config_error_reported_(false), format_(Format::AAC), audio_()
{
    // 初始化播放线程状态、告警限频参数和底层音频资源状态。
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
AudioAlarm::~AudioAlarm()
{
    // 析构前停止工作线程并释放 AO/ADEC 资源。
    stop();
}

// 加载音频文件，初始化音频输出设备，并启动播放线程
/*
 * @brief 加载音频文件并启动后台播放线程。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::start()
{
    // 读取配置并选择唯一的 AAC/MP3 文件，加载音频后启动后台告警播放线程。
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_)
        return true;
    refresh_config_locked();
    std::string path;
    Format format = Format::AAC;
    if (access(kAacPath, R_OK) == 0 && access(kMp3Path, R_OK) == 0)
    {
        std::fprintf(stderr, "[audio-alarm] ambiguous files: both %s and %s exist\n",
                     kAacPath, kMp3Path);
        return false;
    }
    if (access(kAacPath, R_OK) == 0)
    {
        path = kAacPath;
        format = Format::AAC;
    }
    else if (access(kMp3Path, R_OK) == 0)
    {
        path = kMp3Path;
        format = Format::MP3;
    }
    else
    {
        std::fprintf(stderr, "[audio-alarm] no audio file found: %s or %s\n", kAacPath, kMp3Path);
        return false;
    }
    if (!load_audio(path, format))
    {
        std::fprintf(stderr, "[audio-alarm] cannot load audio: %s\n", path.c_str());
        return false;
    }
    // 先标记线程运行，再启动 worker；worker 会等待 trigger() 设置 pending_。
    running_ = true;
    pending_ = false;
    worker_ = std::thread(&AudioAlarm::worker_main, this);
    std::fprintf(stderr, "[audio-alarm] ready: %s (%u Hz, %u channel(s), %s)\n",
                 path.c_str(), sample_rate_, channels_, enabled_ ? "enabled" : "disabled");
    return true;
}

/*
 * @brief 停止后台播放线程并释放 AO/ADEC 音频资源。
 */
void AudioAlarm::stop()
{
    // 设置停止状态并唤醒 worker，等待线程退出后再销毁硬件音频链路。
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_)
            return;
        running_ = false;
        condition_.notify_all();
    }
    if (worker_.joinable())
        worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!broadcast_reserved_)
        deinit_ao();
    pending_ = false;
}

/*
 * @brief 重新读取配置和音频文件，使更新后的告警音频立即生效。
 * @return 条件表达式 start() 的布尔结果。
 */
bool AudioAlarm::reload()
{
    // 重新加载配置和音频文件；通过 stop/start 保证旧解码器不会继续使用旧数据。
    stop();
    return start();
}

/*
 * @brief 校验文件是否由完整且连续的 AAC ADTS 或 MP3 帧组成。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::validate_file(const std::string &path, Format format)
{
    // 将整个文件按连续 ADTS/MP3 帧解析，确保文件没有截断、非法头或尾部脏数据。
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file)
        return false;
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                                    std::istreambuf_iterator<char>());
    if (data.empty())
        return false;
    if (format == Format::AAC)
    {
        // AAC 必须由一个或多个完整 ADTS 帧组成，并逐帧推进 offset。
        size_t offset = 0;
        while (offset < data.size())
        {
            size_t frame_size = 0;
            uint32_t sample_rate = 0;
            uint16_t channels = 0;
            if (!parse_adts_header(data.data() + offset, data.size() - offset, &frame_size,
                                   &sample_rate, &channels))
                return false;
            offset += frame_size;
        }
        return offset == data.size();
    }
    size_t offset = 0;
    bool frame_found = false;
    // MP3 至少要解析出一帧有效数据，且最终 offset 必须正好到达文件末尾。
    while (offset < data.size())
    {
        size_t frame_length = 0;
        uint32_t sample_rate = 0;
        uint16_t channels = 0;
        if (!parse_mp3_header(data.data() + offset, data.size() - offset, &frame_length,
                              &sample_rate, &channels))
            return false;
        frame_found = true;
        offset += frame_length;
    }
    return frame_found && offset == data.size();
}

/*
 * @brief 在 mutex_ 保护下读取 alarm.conf，并在文件变化时应用新配置。
 */
void AudioAlarm::refresh_config_locked()
{
    // 根据配置文件的 mtime、大小和 inode 判断是否需要重新解析；调用方必须持有 mutex_。
    struct stat stat_buf = {};
    const int stat_result = stat(kConfigPath, &stat_buf);
    if (stat_result != 0 || stat_buf.st_size == 0)
    {
        // 已存在的零字节文件也需要修复，不能将空内容缓存为有效配置。
        if ((stat_result != 0 && errno != ENOENT) ||
            !default_config::ensure(default_config::File::Alarm, kConfigPath) ||
            stat(kConfigPath, &stat_buf) != 0 || stat_buf.st_size == 0)
        {
            if (!config_error_reported_)
            {
                std::fprintf(stderr, "[audio-alarm] cannot create or access %s\n", kConfigPath);
                config_error_reported_ = true;
            }
            return;
        }
    }
    config_error_reported_ = false;
    if (config_mtime_ == stat_buf.st_mtime && config_size_ == stat_buf.st_size &&
        config_inode_ == stat_buf.st_ino)
        return;

    bool enabled = true;
    int volume_db = 0;
    uint32_t window_minutes = kDefaultAlarmWindowMinutes;
    uint32_t max_count = kDefaultAlarmMaxCount;
    uint32_t clear_seconds = kDefaultTargetClearSeconds;
    std::ifstream file(kConfigPath);
    std::string line;
    while (std::getline(file, line))
    {
        // 配置采用 key value 格式，忽略空行、注释行和越界/无法解析的单项。
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream stream(line);
        std::string key;
        std::string value;
        if (!(stream >> key >> value))
            continue;
        try
        {
            if (key == "audio_enabled")
            {
                if (value == "true" || value == "1") enabled = true;
                else if (value == "false" || value == "0") enabled = false;
                else continue;
            }
            else if (key == "volume_db")
            {
                const int parsed = std::stoi(value);
                if (parsed < kMinVolumeDb || parsed > kMaxVolumeDb) continue;
                volume_db = parsed;
            }
            else if (key == "alarm_window_minutes")
            {
                const int parsed = std::stoi(value);
                if (parsed < 1 || parsed > static_cast<int>(kMaxAlarmWindowMinutes)) continue;
                window_minutes = static_cast<uint32_t>(parsed);
            }
            else if (key == "alarm_max_count")
            {
                const int parsed = std::stoi(value);
                if (parsed < 1 || parsed > static_cast<int>(kMaxAlarmCount)) continue;
                max_count = static_cast<uint32_t>(parsed);
            }
            else if (key == "target_clear_seconds")
            {
                const int parsed = std::stoi(value);
                if (parsed < 1 || parsed > static_cast<int>(kMaxTargetClearSeconds)) continue;
                clear_seconds = static_cast<uint32_t>(parsed);
            }
        }
        catch (const std::exception &)
        {
            continue;
        }
    }
    if (!file.eof())
    {
        std::fprintf(stderr, "[audio-alarm] cannot read %s; retaining current settings\n", kConfigPath);
        return;
    }

    enabled_ = enabled;
    volume_db_ = volume_db;
    alarm_window_minutes_ = window_minutes;
    alarm_max_count_ = max_count;
    target_clear_seconds_ = clear_seconds;
    config_mtime_ = stat_buf.st_mtime;
    config_size_ = stat_buf.st_size;
    config_inode_ = stat_buf.st_ino;
    // 音频设备已经启动时立即应用新音量，其余配置在下一次 trigger 时生效。
    if (ao_started_ && ss_mpi_ao_set_volume(kAoDevice, volume_db_) != TD_SUCCESS)
        std::fprintf(stderr, "[audio-alarm] failed to apply configured volume %d dB\n", volume_db_);
    std::fprintf(stderr, "[audio-alarm] config: enabled=%s volume=%d dB window=%u min max=%u clear=%u s\n",
                 enabled_ ? "true" : "false", volume_db_, alarm_window_minutes_,
                 alarm_max_count_, target_clear_seconds_);
}

/*
 * @brief 提交一次告警播放请求；内部会按配置的时间窗口和次数限制进行限频。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::trigger()
{
    // 提交一次告警播放请求，并按时间窗口限制告警次数，防止检测抖动持续占用音频通道。
    const uint64_t now = monotonic_ms();
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_config_locked();
    if (!running_ || !enabled_ || broadcast_reserved_)
        return false;
    const uint64_t window_ms = static_cast<uint64_t>(alarm_window_minutes_) * 60ULL * 1000ULL;
    while (!alarm_times_ms_.empty() && now - alarm_times_ms_.front() >= window_ms)
        alarm_times_ms_.pop_front();
    if (alarm_times_ms_.size() >= alarm_max_count_)
    {
        std::fprintf(stderr, "[audio-alarm] rate limit reached (%u alarms/%u minutes)\n",
                     alarm_max_count_, alarm_window_minutes_);
        return false;
    }
    alarm_times_ms_.push_back(now);
    pending_ = true;
    // 只保留一个待播放标志；多个同时到来的告警合并为一次播放，避免队列无限增长。
    condition_.notify_one();
    return true;
}

/*
 * @brief 返回检测目标状态需要保持的时间间隔，单位为毫秒。
 * @return 检测目标持续消失后允许再次触发告警的间隔，单位为毫秒。
 */
uint64_t AudioAlarm::target_clear_interval_ms()
{
    // 返回检测目标状态需要保持的时间，配置变化会在读取时热更新。
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_config_locked();
    return static_cast<uint64_t>(target_clear_seconds_) * 1000ULL;
}

/*
 * @brief 设置输出音量，范围由底层 AO 支持的 dB 区间决定。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::set_volume_db(int volume_db)
{
    // 修改软件音量配置；AO 已启动时同步调用底层 API 立即调整硬件音量。
    if (volume_db < kMinVolumeDb || volume_db > kMaxVolumeDb)
    {
        std::fprintf(stderr, "[audio-alarm] volume must be between %d and %d dB\n",
                     kMinVolumeDb, kMaxVolumeDb);
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    volume_db_ = volume_db;
    if (ao_started_ && ss_mpi_ao_set_volume(kAoDevice, volume_db_) != TD_SUCCESS)
    {
        std::fprintf(stderr, "[audio-alarm] failed to set volume to %d dB\n", volume_db_);
        return false;
    }
    std::fprintf(stderr, "[audio-alarm] volume set to %d dB\n", volume_db_);
    return true;
}

/*
 * @brief 读取音频文件、校验帧格式并提取采样率和声道数。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::load_audio(const std::string &path, Format format)
{
    // 读取音频文件并解析第一帧，确定格式、采样率和声道数供 ADEC/AO 初始化。
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file)
        return false;
    audio_.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (audio_.empty() || !validate_file(path, format))
        return false;
    format_ = format;
    if (format == Format::AAC)
    {
        size_t frame_size = 0;
        if (!parse_adts_header(audio_.data(), audio_.size(), &frame_size, &sample_rate_, &channels_))
            return false;
    }
    else
    {
        size_t frame_size = 0;
        if (!parse_mp3_header(audio_.data(), audio_.size(), &frame_size, &sample_rate_, &channels_))
            return false;
    }
    return true;
}

/*
 * @brief 为当前告警文件格式初始化 ADEC/AO 并建立解码输出绑定。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::init_ao()
{
    // 初始化音频系统、对应格式的 ADEC、AO 设备和通道，并绑定 ADEC 输出到 AO 输入。
    ot_aio_attr aio_attr = {};
    aio_attr.sample_rate = static_cast<ot_audio_sample_rate>(sample_rate_);
    aio_attr.bit_width = OT_AUDIO_BIT_WIDTH_16;
    aio_attr.work_mode = OT_AIO_MODE_I2S_MASTER;
    aio_attr.snd_mode = channels_ == 1 ? OT_AUDIO_SOUND_MODE_MONO : OT_AUDIO_SOUND_MODE_STEREO;
    aio_attr.frame_num = 5;
    aio_attr.point_num_per_frame = format_ == Format::MP3 ? OT_MP3_POINT_NUM_PER_FRAME
                                                           : OT_AACLC_SAMPLES_PER_FRAME;
    aio_attr.chn_cnt = channels_;
    aio_attr.clk_share = 1;
#ifdef OT_ACODEC_TYPE_INNER
    aio_attr.i2s_type = OT_AIO_I2STYPE_INNERCODEC;
#else
    aio_attr.i2s_type = OT_AIO_I2STYPE_EXTERN;
#endif
    if (ss_mpi_audio_init() != TD_SUCCESS)
        return false;
    audio_initialized_ = true;
    // 根据文件格式只初始化一种解码器适配层，AAC 使用 ADTS 传输格式。
    ot_adec_chn_attr adec_attr = {};
    ot_adec_attr_aac aac_attr = {};
    ot_adec_attr_mp3 mp3_attr = {};
    if (format_ == Format::AAC)
    {
        if (ss_mpi_adec_aac_init() != TD_SUCCESS)
            goto fail;
        aac_initialized_ = true;
        aac_attr.transport_type = OT_AAC_TRANSPORT_TYPE_ADTS;
        adec_attr.type = OT_PT_AAC;
        adec_attr.value = &aac_attr;
    }
    else
    {
        if (ss_mpi_adec_mp3_init() != TD_SUCCESS)
            goto fail;
        mp3_initialized_ = true;
        adec_attr.type = OT_PT_MP3;
        adec_attr.value = &mp3_attr;
    }
    adec_attr.buf_size = 20;
    adec_attr.mode = OT_ADEC_MODE_STREAM;
    if (ss_mpi_adec_create_chn(kAdecChannel, &adec_attr) != TD_SUCCESS)
        goto fail;
    adec_started_ = true;
    // 配置并启动 AO 公共属性和输出通道；之后解码出的 PCM 才有硬件播放出口。
    if (ss_mpi_ao_set_pub_attr(kAoDevice, &aio_attr) != TD_SUCCESS ||
        ss_mpi_ao_enable(kAoDevice) != TD_SUCCESS ||
        ss_mpi_ao_enable_chn(kAoDevice, kAoChannel) != TD_SUCCESS)
        goto fail;
    ao_started_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ss_mpi_ao_set_volume(kAoDevice, volume_db_) != TD_SUCCESS)
            goto fail;
    }
    {
        ot_mpp_chn src = {OT_ID_ADEC, 0, kAdecChannel};
        ot_mpp_chn dst = {OT_ID_AO, kAoDevice, kAoChannel};
        // 绑定 ADEC->AO 后，MPP 会自动把解码后的音频帧送入声卡输出。
        if (ss_mpi_sys_bind(&src, &dst) != TD_SUCCESS)
            goto fail;
        bound_ = true;
    }
    return true;
fail:
    deinit_ao();
    return false;
}

/*
 * @brief 按绑定关系逆序关闭 AO/ADEC 并释放音频系统资源。
 */
void AudioAlarm::deinit_ao()
{
    // 按 ADEC->AO 依赖关系逆序解绑、停通道、销毁解码器并退出音频系统。
    if (bound_)
    {
        ot_mpp_chn src = {OT_ID_ADEC, 0, kAdecChannel};
        ot_mpp_chn dst = {OT_ID_AO, kAoDevice, kAoChannel};
        (void)ss_mpi_sys_unbind(&src, &dst);
        bound_ = false;
    }
    if (ao_started_)
    {
        (void)ss_mpi_ao_disable_chn(kAoDevice, kAoChannel);
        (void)ss_mpi_ao_disable(kAoDevice);
        ao_started_ = false;
    }
    if (adec_started_)
    {
        (void)ss_mpi_adec_destroy_chn(kAdecChannel);
        adec_started_ = false;
    }
    if (aac_initialized_)
    {
        (void)ss_mpi_adec_aac_deinit();
        aac_initialized_ = false;
    }
    if (mp3_initialized_)
    {
        (void)ss_mpi_adec_mp3_deinit();
        mp3_initialized_ = false;
    }
    if (audio_initialized_)
    {
        (void)ss_mpi_audio_exit();
        audio_initialized_ = false;
    }
}

/*
 * @brief 将内存中的压缩音频逐帧送入 ADEC，等待 AO 播放完成。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::play_once()
{
    // 将内存中的 AAC/MP3 文件逐帧复制到 MMZ 共享缓冲，再送入 ADEC 解码播放。
    if (!ao_started_ && !init_ao())
        return false;

    td_phys_addr_t stream_phys = 0;
    td_u8 *stream_virt = TD_NULL;
    size_t stream_capacity = 0;
    bool stream_shared = false;
    const auto release_stream_buffer = [&]() {
        // 统一释放当前 MMZ 映射及跨模块共享引用，覆盖正常结束和中途错误路径。
        if (stream_virt != TD_NULL)
        {
            if (stream_shared)
            {
                ot_sys_mem_info mem_info = {};
                if (ss_mpi_sys_get_mem_info_by_virt(stream_virt, &mem_info) == TD_SUCCESS)
                    (void)ss_mpi_sys_mem_unshare_all(mem_info.mem_handle);
                stream_shared = false;
            }
            (void)ss_mpi_sys_mmz_free(stream_phys, stream_virt);
            stream_phys = 0;
            stream_virt = TD_NULL;
            stream_capacity = 0;
        }
    };

    size_t offset = 0;
    uint32_t sequence = 0;
    while (offset < audio_.size())
    {
        // 每次只向 ADEC 发送一个完整压缩帧，避免跨帧提交导致解码器边界错误。
        size_t frame_size = 0;
        uint32_t sample_rate = 0;
        uint16_t channels = 0;
        const bool parsed = format_ == Format::AAC
                                ? parse_adts_header(audio_.data() + offset, audio_.size() - offset,
                                                    &frame_size, &sample_rate, &channels)
                                : parse_mp3_header(audio_.data() + offset, audio_.size() - offset,
                                                   &frame_size, &sample_rate, &channels);
        if (!parsed)
        {
            release_stream_buffer();
            return false;
        }
        if (frame_size > UINT32_MAX)
        {
            release_stream_buffer();
            return false;
        }
        if (frame_size > stream_capacity)
        {
            // 根据当前最大帧大小复用或扩展 MMZ 缓冲，减少每帧分配。
            release_stream_buffer();
            if (ss_mpi_sys_mmz_alloc(&stream_phys, reinterpret_cast<td_void **>(&stream_virt),
                                     TD_NULL, TD_NULL, static_cast<td_u32>(frame_size)) != TD_SUCCESS)
            {
                std::fprintf(stderr, "[audio-alarm] MMZ stream buffer allocation failed (%zu bytes)\n",
                             frame_size);
                release_stream_buffer();
                return false;
            }
            ot_sys_mem_info mem_info = {};
            if (ss_mpi_sys_get_mem_info_by_virt(stream_virt, &mem_info) != TD_SUCCESS ||
                mem_info.mem_handle == TD_NULL ||
                ss_mpi_sys_mem_share_all(mem_info.mem_handle) != TD_SUCCESS)
            {
                std::fprintf(stderr, "[audio-alarm] MMZ stream buffer sharing failed\n");
                release_stream_buffer();
                return false;
            }
            stream_shared = true;
            stream_capacity = frame_size;
        }
        std::memcpy(stream_virt, audio_.data() + offset, frame_size);
        ot_audio_stream stream = {};
        stream.stream = stream_virt;
        stream.phys_addr = stream_phys;
        stream.len = static_cast<td_u32>(frame_size);
        stream.seq = sequence++;
        stream.time_stamp = monotonic_ms();
        // ADEC 需要同时接收虚拟地址、物理地址、长度和序号，随后异步消费该共享缓冲。
        if (ss_mpi_adec_send_stream(kAdecChannel, &stream, TD_TRUE) != TD_SUCCESS)
        {
            release_stream_buffer();
            return false;
        }
        offset += frame_size;
    }
    // 发送结束标志，通知解码器音频流已经发送完毕。
    const bool end_ok = ss_mpi_adec_send_end_of_stream(kAdecChannel, TD_FALSE) == TD_SUCCESS;
    release_stream_buffer();
    // 打印日志，显示AAC播放完成，并输出发送的字节数
    printf("[audio-alarm] %s playback finished, %zu bytes sent\n",
           format_ == Format::AAC ? "AAC" : "MP3", offset);
    return end_ok;
}

/*
 * @brief 后台工作线程入口，等待 pending_ 后执行一次完整音频播放。
 */
void AudioAlarm::worker_main()
{
    // 后台播放线程只在收到 pending_ 后工作；配置和播放耗时不会阻塞触发告警的业务线程。
    for (;;)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return !running_ || pending_; });
        if (!running_)
            break;
        pending_ = false;
        // 在锁内刷新配置并清除待处理标志，解锁后执行实际播放，避免长时间占用 mutex_。
        refresh_config_locked();
        if (!enabled_ || broadcast_reserved_)
            continue;
        playing_ = true;
        lock.unlock();
        if (!play_once())
            std::fprintf(stderr, "[audio-alarm] audio playback failed\n");
        lock.lock();
        playing_ = false;
    }
}

/*
 * @brief 独占并初始化 G.711 ADEC、AO、MPP 绑定和 MMZ 流缓冲区。
 * @param rate 音频采样率，单位为 Hz。
 * @return 0 表示成功；1 表示广播、本地播放或待播请求占用输出；3 表示音频初始化失败。
 * @note 与本地告警互斥；锁内完成设备切换，成功后直到 end_broadcast 前独占 ADEC/AO。
 * @note G.711 负载交给 SDK 解码，AO 使用 16 位 PCM；本接口不读取本地告警文件。
 */
uint16_t AudioAlarm::begin_broadcast(uint32_t rate, uint8_t codec)
{
    // 锁内检查广播、本地播放和待播标志；
    // 确认空闲后拆除旧告警链路，再按音频系统、ADEC、AO、绑定、MMZ 的顺序建立广播输出。
    // 任一步失败都回滚已成功的阶段。
    std::lock_guard<std::mutex> lock(mutex_);
    if (broadcast_reserved_ || playing_ || pending_)
        return 1;
    // A2H 可能是首次启用的音频路径；此处读取共用的 alarm.conf 配置，
    // 确保广播采用当前配置音量，而不是仅使用内存中的默认值。
    refresh_config_locked();
    deinit_ao();
    broadcast_reserved_ = true;
    broadcast_framer_.reset();
    broadcast_frames_ = broadcast_report_ms_ = 0;
    ot_aio_attr aio = {};
    aio.sample_rate = static_cast<ot_audio_sample_rate>(rate);
    aio.bit_width = OT_AUDIO_BIT_WIDTH_16;
    aio.work_mode = OT_AIO_MODE_I2S_MASTER;
    aio.snd_mode = OT_AUDIO_SOUND_MODE_MONO;
    aio.frame_num = 20;
    aio.point_num_per_frame = rate / 50;
    aio.chn_cnt = 1;
    aio.clk_share = 1;
#ifdef OT_ACODEC_TYPE_INNER
    aio.i2s_type = OT_AIO_I2STYPE_INNERCODEC;
#else
    aio.i2s_type = OT_AIO_I2STYPE_EXTERN;
#endif
    ot_adec_attr_g711 g711 = {};
    ot_adec_chn_attr adec = {};
    adec.type = codec == 0 ? OT_PT_G711A : OT_PT_G711U;
    adec.buf_size = 20;
    // 每次提交一个带 SDK 私有头的完整 G.711 帧，避免裸 RTP 被误读为帧头。
    adec.mode = OT_ADEC_MODE_PACK;
    adec.value = &g711;
    bool ok = false;
    do
    {
        if (!audio_step(ss_mpi_audio_init(), "audio_init"))
            break;
        audio_initialized_ = true;
        if (!audio_step(ss_mpi_adec_create_chn(kAdecChannel, &adec), "adec_create_g711"))
            break;
        adec_started_ = true;
        if (!audio_step(ss_mpi_ao_set_pub_attr(kAoDevice, &aio), "ao_set_attr") ||
            !audio_step(ss_mpi_ao_enable(kAoDevice), "ao_enable"))
            break;
        ao_started_ = true;
        if (!audio_step(ss_mpi_ao_enable_chn(kAoDevice, kAoChannel), "ao_enable_channel") ||
            !audio_step(ss_mpi_ao_set_volume(kAoDevice, volume_db_), "ao_set_volume"))
            break;
        if (!configure_output_codec(rate))
            break;
        ot_mpp_chn src = {OT_ID_ADEC, 0, kAdecChannel};
        ot_mpp_chn dst = {OT_ID_AO, kAoDevice, kAoChannel};
        if (!audio_step(ss_mpi_sys_bind(&src, &dst), "bind_adec_ao"))
            break;
        bound_ = true;
        td_phys_addr_t phys = 0;
        if (!audio_step(ss_mpi_sys_mmz_alloc(&phys, reinterpret_cast<void **>(&broadcast_buffer_),
                                 "broadcast", nullptr, 4096), "mmz_alloc"))
            break;
        broadcast_phys_ = phys;
        ot_sys_mem_info info = {};
        if (!audio_step(ss_mpi_sys_get_mem_info_by_virt(broadcast_buffer_, &info), "mmz_get_info") ||
            !audio_step(ss_mpi_sys_mem_share_all(info.mem_handle), "mmz_share"))
            break;
        ok = true;
    } while (false);
    if (ok)
    {
        const bool power_ok = gpio_set_output(kAudioPowerGpio, true, false, "audio-gpio");
        std::fprintf(stderr, "[audio-output] G711%s -> ADEC%d -> AO%d/%d rate=%u volume=%ddB power=%s\n",
                     codec == 0 ? "A" : "U", kAdecChannel, kAoDevice, kAoChannel,
                     rate, volume_db_, power_ok ? "on" : "FAILED");
        return 0;
    }
    if (broadcast_buffer_)
    {
        (void)ss_mpi_sys_mmz_free(broadcast_phys_, broadcast_buffer_);
        broadcast_buffer_ = nullptr;
    }
    deinit_ao();
    broadcast_reserved_ = false;
    return 3;
}

/*
 * @brief 将 RTP 裸 G.711 字节重组为 SDK 帧后阻塞提交广播 ADEC。
 * @return 所有完整帧提交成功时返回 true；不足一帧的样本暂存至后续调用。
 * @note 仅由广播接收线程调用；该线程退出后才能 end_broadcast，避免 MMZ 释放与写入竞争。
 */
bool AudioAlarm::write_broadcast(const uint8_t *data, size_t size)
{
    // 仅广播接收线程写入；等待该线程退出后才能调用 end_broadcast 释放资源。
    if (!broadcast_buffer_ || !data || size == 0 || size > 4096)
        return false;
    const auto report_output = [] {
        ot_adec_chn_state adec_status = {};
        ot_ao_chn_state ao_status = {};
        const td_s32 ar = ss_mpi_adec_query_chn_status(kAdecChannel, &adec_status);
        const td_s32 out = ss_mpi_ao_query_chn_status(kAoDevice, kAoChannel, &ao_status);
        std::fprintf(stderr, "[audio-output] queue adec{ret=%#x busy=%u free=%u} ao{ret=%#x busy=%u free=%u}\n",
                     ar, adec_status.buf_busy_num, adec_status.buf_free_num,
                     out, ao_status.chn_busy_num, ao_status.chn_free_num);
    };
    // G.711 的网络负载不含 SDK 的 00 01 <字数> 00 私有头。
    // 跨 RTP 包保留残留样本，按 160 样本重组；800 字节包对应 5 个 SDK 帧。
    const auto started = std::chrono::steady_clock::now();
    const uint64_t frames_before = broadcast_frames_;
    const bool ok = broadcast_framer_.push(data, size, [this](const uint8_t *frame, size_t frame_size) {
        std::memcpy(broadcast_buffer_, frame, frame_size);
        ot_audio_stream stream = {};
        stream.stream = broadcast_buffer_;
        stream.phys_addr = broadcast_phys_;
        stream.len = frame_size;
        stream.seq = static_cast<td_u32>(broadcast_frames_ + 1);
        const td_s32 ret = ss_mpi_adec_send_stream(kAdecChannel, &stream, TD_TRUE);
        if (ret != TD_SUCCESS)
        {
            std::fprintf(stderr, "[broadcast-audio] adec_send_stream failed ret=%#x raw_samples=160 sdk_bytes=%zu\n",
                         ret, frame_size);
            return false;
        }
        ++broadcast_frames_;
        return true;
    });
    const auto now = std::chrono::steady_clock::now();
    const uint64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    if (!ok || now_ms >= broadcast_report_ms_)
    {
        std::fprintf(stderr, "[broadcast-audio] raw_bytes=%zu sdk_frames=%llu total_frames=%llu header=00:01:50:00 pending_samples=%zu send_ms=%.1f mode=PACK\n",
                     size, (unsigned long long)(broadcast_frames_ - frames_before),
                     (unsigned long long)broadcast_frames_, broadcast_framer_.pending_bytes(),
                     std::chrono::duration<double, std::milli>(now - started).count());
        report_output();
        broadcast_report_ms_ = now_ms + 5000;
    }
    return ok;
}

/*
 * @brief 回收广播解码输出链路与共享 MMZ，恢复本地告警供电状态。
 */
void AudioAlarm::end_broadcast()
{
    // 在控制线程已等待广播接收结束的前提下，拆除绑定和音频设备，再撤销 MMZ 跨模块共享并释放缓冲，最后恢复本地告警要求的供电。
    std::lock_guard<std::mutex> lock(mutex_);
    if (!broadcast_reserved_)
        return;
    std::fprintf(stderr, "[broadcast-audio] end sdk_frames=%llu discarded_tail_samples=%zu\n",
                 (unsigned long long)broadcast_frames_, broadcast_framer_.pending_bytes());
    broadcast_framer_.reset();
    deinit_ao();
    if (broadcast_buffer_)
    {
        ot_sys_mem_info info = {};
        if (ss_mpi_sys_get_mem_info_by_virt(broadcast_buffer_, &info) == TD_SUCCESS)
            (void)ss_mpi_sys_mem_unshare_all(info.mem_handle);
        (void)ss_mpi_sys_mmz_free(broadcast_phys_, broadcast_buffer_);
        broadcast_buffer_ = nullptr;
    }
    broadcast_reserved_ = false;
    (void)gpio_set_output(kAudioPowerGpio, output_power_requested_, false, "audio-gpio");
}

/*
 * @brief 合并本地告警和广播的供电需求并设置低有效 GPIO70。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool AudioAlarm::set_output_power(bool enabled)
{
    // 锁内保存本地告警要求的电源状态；
    // 实际输出为本地请求与广播占用的逻辑或，防止视频检测消失时切断正在广播的功放。
    std::lock_guard<std::mutex> lock(mutex_);
    output_power_requested_ = enabled;
    return gpio_set_output(kAudioPowerGpio, enabled || broadcast_reserved_, false, "audio-gpio");
}
