/**
 * @file nanoradar_sdk_probe.cpp
 * @brief Nanoradar 配置、RS485 半双工桥接和雷视融合生命周期。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "nanoradar_sdk_probe.h"
#include "default_config.h"

#include <cmath>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <mutex>
#include <termios.h>
#include <unistd.h>
#include <vector>

#include "NanoradarSDK.hpp"

namespace
{
/// SDK 配置文件由程序在首次启动时自动生成，后续由 NanoradarSDK 读取并校验。
const char *const NANORADAR_CONFIG_PATH = default_config::path(default_config::File::Nanoradar);
/** @brief 是否启用 RS485 方向 GPIO 控制。 */
#define NANORADAR_RS485_GPIO_ENABLE 1       // 填入 GPIO 后改为 1
/** @brief RS485 DE/RE 方向脚的 Linux GPIO 编号。 */
#define NANORADAR_RS485_GPIO_NUMBER (73)    // 板卡 RS485_DE/RE 方向脚对应的 Linux GPIO 编号
/** @brief RS485 发送态有效电平，0 为低有效。 */
#define NANORADAR_RS485_GPIO_ACTIVE_HIGH 0  // 1：高电平发送；0：低电平发送
/** @brief 发送完成后保持发送态的微秒数。 */
#define NANORADAR_RS485_TURNAROUND_US 0     // 发送完成后保持发送态的微秒数
bool g_fusion_start_attempted = false;          ///< 标记是否尝试过启动融合服务
bool g_fusion_started = false;                  ///< 标记融合服务是否已启动
bool g_nanoradar_config_loaded = false;         ///< 标记配置是否已在程序初始化阶段加载
/// 雷达目标新鲜度窗口：串口断流后 SDK 缓存不再更新，超过该时长即视为旧数据。
constexpr int RADAR_TARGET_FRESH_MS = 3000;
std::mutex g_radar_fresh_mutex;                                  ///< 保护最近一次雷达目标快照
std::vector<RadarTarget> g_last_radar_targets;                   ///< 最近一次采样到的雷达目标
std::chrono::steady_clock::time_point g_last_radar_change{};     ///< 目标快照最后一次变化的时间
bool g_radar_stale_logged = false;                               ///< 避免旧数据告警反复刷屏

/**
 * @brief 判断两次雷达目标快照是否不同。
 * @return 数量或任一字段变化时返回 true。
 */
bool radar_targets_changed(const std::vector<RadarTarget> &lhs,
                           const std::vector<RadarTarget> &rhs)
{
    if (lhs.size() != rhs.size())
        return true;
    for (size_t i = 0; i < lhs.size(); ++i)
    {
        if (std::fabs(lhs[i].range - rhs[i].range) > 1e-3f ||
            std::fabs(lhs[i].azimuthAngle - rhs[i].azimuthAngle) > 1e-3f ||
            std::fabs(lhs[i].elevationAngle - rhs[i].elevationAngle) > 1e-3f ||
            std::fabs(lhs[i].velocity - rhs[i].velocity) > 1e-3f)
            return true;
    }
    return false;
}

/**
 * @brief 读取雷达目标，并过滤长时间未更新的旧数据。
 * @note SDK 不提供目标时间戳，这里以“快照是否变化”作为数据仍在更新的依据；
 *       雷达断流后缓存内容保持不变，超过新鲜度窗口即返回空，避免在抓拍图上标注过期测距。
 * @return 新鲜的目标列表；无目标或数据过期时为空。
 */
std::vector<RadarTarget> acquire_fresh_radar_targets()
{
    std::vector<RadarTarget> targets = NanoradarSDK::getInstance().getRadarTargets();
    std::lock_guard<std::mutex> lock(g_radar_fresh_mutex);
    if (targets.empty())
    {
        g_last_radar_targets.clear();
        g_last_radar_change = std::chrono::steady_clock::time_point{};
        g_radar_stale_logged = false;
        return targets;
    }
    const auto now = std::chrono::steady_clock::now();
    if (g_last_radar_change.time_since_epoch().count() == 0 ||
        radar_targets_changed(targets, g_last_radar_targets))
    {
        // 首次采样或数据确有更新，刷新基准时间。
        g_last_radar_targets = targets;
        g_last_radar_change = now;
        g_radar_stale_logged = false;
        return targets;
    }
    const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - g_last_radar_change).count();
    if (age_ms > RADAR_TARGET_FRESH_MS)
    {
        if (!g_radar_stale_logged)
        {
            std::fprintf(stderr,
                         "[NanoradarSDK] radar targets unchanged for %lld ms, treated as stale\n",
                         static_cast<long long>(age_ms));
            g_radar_stale_logged = true;
        }
        return {};
    }
    return targets;
}


/**
 * @brief 配置加载是一次性操作，避免每次启动融合或每帧融合时重复解析文件。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool load_nanoradar_config()
{
    // 配置加载是一次性操作，避免每次启动融合或每帧融合时重复解析文件。
    if (g_nanoradar_config_loaded)
        return true;

    // 配置文件不存在时先生成默认配置，再交给 SDK 解析。
    if (!default_config::ensure(default_config::File::Nanoradar, NANORADAR_CONFIG_PATH))
        return false;

    try
    {
        NanoradarSDK &sdk = NanoradarSDK::getInstance();
        // config() 会读取 JSON 并填充 SDK 内部的安装参数、相机参数和虚拟串口配置。
        const int config_result = sdk.config(NANORADAR_CONFIG_PATH);
        if (config_result != 0)
        {
            std::fprintf(stderr,
                         "[NanoradarSDK] config failed: result=%d path=%s\n",
                         config_result, NANORADAR_CONFIG_PATH);
            return false;
        }
        g_nanoradar_config_loaded = true;
        std::fprintf(stderr, "[NanoradarSDK] configuration loaded: %s\n", NANORADAR_CONFIG_PATH);
        return true;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[NanoradarSDK] config exception: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[NanoradarSDK] config failed with an unknown exception\n");
    }
    return false;
}

/** @brief 通过伪终端连接 SDK 与真实 RS485 串口并管理收发方向。 */
class Rs485Bridge
{
public:
    /**
     * @brief 初始化 Rs485Bridge 的状态和资源句柄；实际资源申请由后续初始化接口完成。
     */
    Rs485Bridge() : master_fd_(-1), serial_fd_(-1), gpio_value_fd_(-1),
                    sdk_fd_(-1), stop_(false), active_high_(true), turnaround_us_(0) {}

    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~Rs485Bridge() { stop(); }

    /**
     * @brief sdk_port 用于返回伪终端路径，SDK 将通过该路径读写，而不是直接访问物理串口。
     * @param serial_path Linux 设备节点路径。
     * @param sdk_port 供 NanoradarSDK 打开的伪终端路径输出。
     * @param gpio Linux GPIO 编号；负值的支持情况取决于对应设备接口。
     * @param active_high 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
     * @param turnaround_us RS485 发送完成后保持发送态的时间，单位为微秒。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool start(const std::string &serial_path, std::string *sdk_port,
               int gpio, bool active_high, unsigned int turnaround_us)
    {
        // sdk_port 用于返回伪终端路径，SDK 将通过该路径读写，而不是直接访问物理串口。
        if (!sdk_port || serial_path.empty())
            return false;

        // 限制 GPIO 编号，防止配置错误导致拼接出异常的 sysfs 路径。
        if (gpio < 0 || gpio > 1000000)
        {
            std::fprintf(stderr, "[NanoradarRS485] invalid GPIO number: %d\n", gpio);
            return false;
        }
        active_high_ = active_high;
        turnaround_us_ = turnaround_us;

        // 物理 RS485 收发方向由 GPIO 控制，启动时先打开 GPIO value 文件并切到接收态。
        if (!setup_gpio(static_cast<int>(gpio)))
            return false;
        // O_NOCTTY 防止物理串口成为进程控制终端，O_CLOEXEC 防止 fd 泄漏给后续子进程。
        serial_fd_ = open(serial_path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (serial_fd_ < 0)
        {
            std::fprintf(stderr, "[NanoradarRS485] cannot open %s: %s\n",
                         serial_path.c_str(), std::strerror(errno));
            cleanup_gpio();
            return false;
        }
        if (!configure_serial(serial_fd_))
        {
            std::fprintf(stderr, "[NanoradarRS485] cannot configure %s: %s\n",
                         serial_path.c_str(), std::strerror(errno));
            stop();
            return false;
        }

        char slave_name[128];
        // 创建 PTY 主端；主端由桥接线程读取 SDK 发出的数据并转发到物理 RS485。
        master_fd_ = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master_fd_ < 0 || grantpt(master_fd_) != 0 || unlockpt(master_fd_) != 0)
        {
            std::fprintf(stderr, "[NanoradarRS485] cannot create SDK pseudo-terminal: %s\n",
                         std::strerror(errno));
            stop();
            return false;
        }
        if (ptsname_r(master_fd_, slave_name, sizeof(slave_name)) != 0)
        {
            std::fprintf(stderr, "[NanoradarRS485] cannot resolve SDK pseudo-terminal: %s\n",
                         std::strerror(errno));
            stop();
            return false;
        }
        // 打开 PTY 从端并配置为与物理串口一致的 115200/8N1 原始模式，作为 SDK 虚拟串口。
        const int sdk_fd = open(slave_name, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (sdk_fd < 0 || !configure_serial(sdk_fd))
        {
            std::fprintf(stderr, "[NanoradarRS485] cannot configure SDK pseudo-terminal %s: %s\n",
                         slave_name, std::strerror(errno));
            if (sdk_fd >= 0)
                close(sdk_fd);
            stop();
            return false;
        }
        sdk_fd_ = sdk_fd;

        // 资源均准备完成后再启动转发线程，避免线程读写尚未初始化的文件描述符。
        stop_.store(false);
        bridge_thread_ = std::thread(&Rs485Bridge::run, this);
        *sdk_port = slave_name;
        std::fprintf(stderr,
                     "[NanoradarRS485] bridge enabled: SDK=%s physical=%s gpio=%ld tx_level=%d\n",
                     sdk_port->c_str(), serial_path.c_str(), gpio,
                     active_high_ ? 1 : 0);
        return true;
    }

    /*
     * @brief 先通知线程退出并 join，确保后续关闭 fd 时没有并发 read/write。
     */
    void stop()
    {
        // 先通知线程退出并 join，确保后续关闭 fd 时没有并发 read/write。
        stop_.store(true);
        if (bridge_thread_.joinable())
            bridge_thread_.join();
        if (master_fd_ >= 0)
        {
            close(master_fd_);
            master_fd_ = -1;
        }
        if (serial_fd_ >= 0)
        {
            close(serial_fd_);
            serial_fd_ = -1;
        }
        if (sdk_fd_ >= 0)
        {
            close(sdk_fd_);
            sdk_fd_ = -1;
        }
        // 最后关闭 GPIO 文件描述符，避免停止过程中仍有线程尝试切换收发方向。
        cleanup_gpio();
    }

private:
    /**
     * @brief 启动脚本应提前完成 GPIO export 和 direction 配置；这里仅打开 value 文件并控制电平。
     * @param gpio Linux GPIO 编号；负值的支持情况取决于对应设备接口。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool setup_gpio(int gpio)
    {
        // 启动脚本应提前完成 GPIO export 和 direction 配置；这里仅打开 value 文件并控制电平。
        const std::string value_path = std::string("/sys/class/gpio/gpio") +
                                       std::to_string(gpio) + "/value";
        gpio_value_fd_ = open(value_path.c_str(), O_WRONLY | O_CLOEXEC);
        if (gpio_value_fd_ < 0 || !set_receive_mode())
        {
            std::fprintf(stderr,
                         "[NanoradarRS485] cannot write GPIO %d value (configure export/direction in startup): %s\n",
                         gpio, std::strerror(errno));
            cleanup_gpio();
            return false;
        }
        return true;
    }

    /**
     * @brief 只关闭本类打开的 value fd，不负责 unexport GPIO，避免影响系统其他使用者。
     */
    void cleanup_gpio()
    {
        // 只关闭本类打开的 value fd，不负责 unexport GPIO，避免影响系统其他使用者。
        if (gpio_value_fd_ >= 0)
        {
            close(gpio_value_fd_);
            gpio_value_fd_ = -1;
        }
    }

    /**
     * @brief 根据有效电平配置，将逻辑上的发送/接收状态转换为 GPIO 实际电平。
     * @param tx SPI 发送、接收或待格式化的字节序列。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool set_gpio(bool tx)
    {
        if (gpio_value_fd_ < 0)
            return false;
        // 根据有效电平配置，将逻辑上的发送/接收状态转换为 GPIO 实际电平。
        const bool high = tx ? active_high_ : !active_high_;
        const char value = high ? '1' : '0';
        if (lseek(gpio_value_fd_, 0, SEEK_SET) < 0)
            return false;
        // sysfs value 文件需要回到偏移 0 后再写入新的单字符电平。
        return write(gpio_value_fd_, &value, 1) == 1;
    }

    /**
     * @brief 将 RS485 方向脚切换到接收电平。
     * @return 条件表达式 set_gpio(false) 的布尔结果。
     */
    bool set_receive_mode() { return set_gpio(false); }

    /**
     * @brief 读取现有串口属性后再改写，失败时不继续使用未配置的 fd。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool configure_serial(int fd)
    {
        struct termios tty;
        // 读取现有串口属性后再改写，失败时不继续使用未配置的 fd。
        if (tcgetattr(fd, &tty) != 0)
            return false;
        // 原始模式关闭行缓冲、回显和特殊字符处理，保证 SDK 收到的是原始协议字节流。
        cfmakeraw(&tty);
        // 雷达协议固定使用 115200 波特率、8 数据位、无校验、1 停止位。
        cfsetispeed(&tty, B115200);
        cfsetospeed(&tty, B115200);
        tty.c_cflag &= ~(CSIZE | CSTOPB | PARENB | CRTSCTS);
        tty.c_cflag |= CS8 | CLOCAL | CREAD;
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;
        // TCSANOW 立即应用串口配置，不等待当前输入输出排空。
        return tcsetattr(fd, TCSANOW, &tty) == 0;
    }

    /**
     * @brief RS485 发送前切换为发送态，避免收发方向仍处于接收导致数据无法上总线。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool forward_to_serial(const char *data, size_t size)
    {
        // RS485 发送前切换为发送态，避免收发方向仍处于接收导致数据无法上总线。
        if (!set_gpio(true))
            return false;
        size_t written = 0;
        // 串口 write 同样可能只写入部分数据，因此循环直到整帧发送完成。
        while (written < size)
        {
            const ssize_t count = write(serial_fd_, data + written, size - written);
            if (count > 0)
                written += static_cast<size_t>(count);
            else if (count < 0 && errno == EINTR)
                continue;
            else
            {
                // 发送失败时立即恢复接收态，防止总线长时间被本机占用。
                set_receive_mode();
                return false;
            }
        }
        // tcdrain 等待驱动把数据真正发送到硬件，再允许切回接收态。
        const bool drained = tcdrain(serial_fd_) == 0;
        if (turnaround_us_ != 0)
            // 某些收发器需要额外保持发送态，避免最后一个停止位尚未稳定就切换方向。
            usleep(turnaround_us_);
        const bool receive = set_receive_mode();
        return drained && receive;
    }

    /**
     * @brief 单个 poll 同时监听 SDK PTY 主端和物理串口，避免分别阻塞造成双向转发停顿。
     */
    void run()
    {
        char buffer[4096];
        // 单个 poll 同时监听 SDK PTY 主端和物理串口，避免分别阻塞造成双向转发停顿。
        while (!stop_.load())
        {
            struct pollfd fds[2];
            fds[0].fd = master_fd_;
            fds[0].events = POLLIN;
            fds[1].fd = serial_fd_;
            fds[1].events = POLLIN;
            const int result = poll(fds, 2, 100);
            // 100ms 超时用于周期性检查 stop_，否则线程可能永久阻塞在 poll 上。
            if (result <= 0)
                continue;

            if (fds[0].revents & POLLIN)
            {
                // SDK 写入 PTY 从端的数据从主端读出，并转发到物理 RS485。
                const ssize_t count = read(master_fd_, buffer, sizeof(buffer));
                if (count > 0 && !forward_to_serial(buffer, static_cast<size_t>(count)))
                    std::fprintf(stderr, "[NanoradarRS485] serial transmit failed: %s\n", std::strerror(errno));
            }
            if (fds[1].revents & POLLIN)
            {
                // 物理雷达返回的数据读入后，再通过 PTY 主端送回 SDK 从端。
                const ssize_t count = read(serial_fd_, buffer, sizeof(buffer));
                if (count > 0)
                {
                    size_t sent = 0;
                    // PTY write 也可能部分写入，因此循环保证 SDK 收到完整返回数据。
                    while (sent < static_cast<size_t>(count) && !stop_.load())
                    {
                        const ssize_t written = write(master_fd_, buffer + sent,
                                                      static_cast<size_t>(count) - sent);
                        if (written > 0)
                            sent += static_cast<size_t>(written);
                        else if (written < 0 && errno == EINTR)
                            continue;
                        else
                            break;
                    }
                }
            }
        }
        // 线程退出前恢复接收态，保证 RS485 总线不会停留在发送方向。
        (void)set_receive_mode();
    }

    int master_fd_;
    int serial_fd_;
    int gpio_value_fd_;
    int sdk_fd_;
    std::thread bridge_thread_;
    std::atomic<bool> stop_;
    bool active_high_;
    unsigned int turnaround_us_;
};

Rs485Bridge g_rs485_bridge;
bool g_rs485_bridge_enabled = false;

/**
 * @brief 如果已经启动，则直接返回 true
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool ensure_nanoradar_fusion_started()
{
    // 如果已经启动，则直接返回 true
    if (g_fusion_started)
    {
        return true;
    }
    // 如果已经尝试过启动但失败，则不再尝试
    if (g_fusion_start_attempted)
    {
        return false;
    }

    // 尝试启动融合服务
    g_fusion_start_attempted = true;
    try
    {
        // 启动前确保 JSON 配置已加载，SDK 后续需要从其中取得虚拟串口路径等参数。
        if (!load_nanoradar_config())
            return false;
        // 配置并启动 NanoradarSDK 融合服务
        NanoradarSDK &sdk = NanoradarSDK::getInstance();
        // 设置算法类型为 FUSION_ALGORITHM 并启动服务
        sdk.setAlgorithmType(AlgorithmType::FUSION_ALGORITHM);
        // 从配置中读取 SDK 原本要使用的物理串口；启用 RS485 桥接后会替换为 PTY 路径。
        std::string sdk_port;
        const std::string configured_port = sdk.m_config.getSDKParam().virtualPort;
#if NANORADAR_RS485_GPIO_ENABLE
        if (NANORADAR_RS485_GPIO_NUMBER < 0)
        {
            std::fprintf(stderr, "[NanoradarSDK] RS485 GPIO is enabled but NANORADAR_RS485_GPIO_NUMBER is not configured\n");
            return false;
        }
        if (!g_rs485_bridge.start(configured_port, &sdk_port,
                                  NANORADAR_RS485_GPIO_NUMBER,
                                  NANORADAR_RS485_GPIO_ACTIVE_HIGH != 0,
                                  NANORADAR_RS485_TURNAROUND_US))
        {
            std::fprintf(stderr,
                         "[NanoradarSDK] RS485 GPIO bridge requested but could not start; fusion disabled\n");
            return false;
        }
        g_rs485_bridge_enabled = true;
        // 将伪终端传给 SDK，桥接线程负责 PTY 与物理 RS485 之间的双向转发。
        sdk.start(sdk_port);
#else
        {
            // 未启用 GPIO 桥接时沿用 SDK 配置中的默认串口启动方式。
            sdk.start();
        }
#endif
        g_fusion_started = true;
        std::fprintf(stderr, "[NanoradarSDK] fusion service started%s\n",
                     g_rs485_bridge_enabled ? " with RS485 GPIO bridge" : "");
        return true;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[NanoradarSDK] start exception: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[NanoradarSDK] start failed with an unknown exception\n");
    }
    if (g_rs485_bridge_enabled)
    {
        // SDK 启动异常时回收已经建立的桥接线程和文件描述符。
        g_rs485_bridge.stop();
        g_rs485_bridge_enabled = false;
    }
    return false;
}
} // namespace

/*
 * @brief 验证NanoradarSDK是否可用
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool verify_nanoradar_sdk()
{
    // 使用一组固定环境参数调用 SDK 写接口，再读回内部值完成最小可用性自检。
    const EnvironmentParams expected = {25.0f, 0.5f, 3.0f};

    try
    {
        NanoradarSDK &sdk = NanoradarSDK::getInstance();
        // setEnvironmentParams 验证 SDK 的环境参数设置接口是否可调用。
        const int result = sdk.setEnvironmentParams(expected);
        const EnvironmentParams &actual = sdk.m_environmentParams;
        const bool values_match =
            std::fabs(actual.airTemperature - expected.airTemperature) < 0.0001f &&
            std::fabs(actual.icingThickness - expected.icingThickness) < 0.0001f &&
            std::fabs(actual.windSpeed - expected.windSpeed) < 0.0001f;

        if (result != 0 || !values_match)
        {
            std::fprintf(stderr,
                         "[NanoradarSDK] self-test failed: result=%d, values_match=%s\n",
                         result, values_match ? "yes" : "no");
            return false;
        }

        // 如果没有抛出异常并且值匹配，则自检通过
        std::fprintf(stderr,
                     "[NanoradarSDK] self-test passed: environment API is available\n");
        return true;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[NanoradarSDK] self-test exception: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[NanoradarSDK] self-test failed with an unknown exception\n");
    }
    return false;
}

/*
 * @brief 程序启动时加载 NanoradarSDK 配置
 * @return 条件表达式 load_nanoradar_config() 的布尔结果。
 */
bool initialize_nanoradar_sdk()
{
    return load_nanoradar_config();
}

/*
 * @brief 启动 NanoradarSDK 串口接收服务
 * @return 条件表达式 ensure_nanoradar_fusion_started() 的布尔结果。
 */
bool nanoradar_fusion_start()
{
    return ensure_nanoradar_fusion_started();
}

/*
 * @brief 合并雷达和AI结果
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool nanoradar_fusion_merge(const std::vector<AIInformation> &ai_list,
                            const std::string &input_image_path,
                            const std::string &result_image_path,
                            RadarAndAIMergeResult *fusion_result)
{
    // 融合至少需要 AI 目标、原始图像和输出路径；缺少任一项都无法生成有效结果。
    if (ai_list.empty() || input_image_path.empty() || result_image_path.empty())
    {
        std::fprintf(stderr, "[NanoradarSDK] fusion skipped: invalid input\n");
        return false;
    }
    // 确保 SDK 已启动
    if (!ensure_nanoradar_fusion_started())
    {
        return false;
    }

    try
    {
        NanoradarSDK &sdk = NanoradarSDK::getInstance();
        // 从 SDK 当前串口接收缓存中获取真实雷达目标，再与当前 AI 结果融合。
        std::vector<RadarTarget> radar_targets;
        // 首次启动时雷达接收线程可能尚未收到数据，短暂重试避免把启动时序误判为无目标。
        // 启动后给雷达接收线程一个短暂填充缓存的窗口，避免首次抓拍误判为空。
        for (int attempt = 0; attempt < 5 && radar_targets.empty(); ++attempt)
        {
            radar_targets = acquire_fresh_radar_targets();
            if (radar_targets.empty())
                usleep(10000);
        }
        if (radar_targets.empty())
        {
            std::fprintf(stderr, "[NanoradarSDK] no live radar targets available for fusion\n");
            // SDK 在空雷达目标时仍可能依据 AI/配置生成可视化线条；该结果不能作为真实雷达融合使用。
            // 删除本次输出，避免调用方误用上一帧遗留的 PPM 结果。
            (void)unlink(result_image_path.c_str());
            if (fusion_result)
            {
                // 明确返回“雷达数据不足”，让调用方区分输入错误、SDK 异常和暂时无雷达数据。
                fusion_result->status = RadarAndAIMergeResult::MERGE_RADAR_DATA_LESS;
                fusion_result->resultList.clear();
            }
            return false;
        }
        const RadarTarget &first_target = radar_targets.front();
        std::fprintf(stderr,
                     "[NanoradarSDK] live radar targets=%zu first(r=%.2f,a=%.2f,e=%.2f,v=%.2f)\n",
                     radar_targets.size(), first_target.range, first_target.azimuthAngle,
                     first_target.elevationAngle, first_target.velocity);

        // 防止 SDK 本次未写出结果时误用上一张融合图。
        (void)unlink(result_image_path.c_str());
        // 将实时雷达目标、AI 检测框和输入图像交给 SDK 生成最终融合图及结果列表。
        const RadarAndAIMergeResult result = sdk.radarAndAIMerge(
            radar_targets, ai_list, input_image_path, result_image_path);
        if (fusion_result)
            // 输出结构体由调用方提供时复制完整结果，便于上层读取状态和融合目标。
            *fusion_result = result;
        std::fprintf(stderr,
                     "[NanoradarSDK] fusion status=%d results=%zu radar_targets=%zu input=%s\n",
                     result.status, result.resultList.size(), radar_targets.size(),
                     input_image_path.c_str());
        return result.status == RadarAndAIMergeResult::MERGE_SUCCESS;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[NanoradarSDK] fusion exception: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[NanoradarSDK] fusion failed with an unknown exception\n");
    }
    return false;
}

/*
 * @brief 停止雷达和AI融合服务
 */
void nanoradar_fusion_stop()
{
    // 未成功启动时无需调用 SDK stop，避免访问未初始化的融合线程。
    if (!g_fusion_started)
    {
        return;
    }

    try
    {
        // 先停止 SDK 内部接收/融合线程，再释放外层 RS485 桥接资源。
        NanoradarSDK::getInstance().stop();
        std::fprintf(stderr, "[NanoradarSDK] fusion service stopped\n");
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[NanoradarSDK] stop exception: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[NanoradarSDK] stop failed with an unknown exception\n");
    }

    if (g_rs485_bridge_enabled)
    {
        // 桥接停止后关闭 PTY、物理串口和 GPIO 文件描述符。
        g_rs485_bridge.stop();
        g_rs485_bridge_enabled = false;
    }

    // 清理状态，使下一次显式启动可以重新执行完整初始化流程。
    g_fusion_started = false;
    g_fusion_start_attempted = false;
}
