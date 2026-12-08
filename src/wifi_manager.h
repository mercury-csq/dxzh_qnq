/**
 * @file wifi_manager.h
 * @brief WiFi 供电、启动重试、调试连接保活与空闲关闭策略。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_WIFI_MANAGER_H
#define ONVIF_WIFI_MANAGER_H

#include <atomic>
#include <functional>
#include <string>
#include <thread>

/** @brief 负责 WiFi 启动、监控与空闲关闭的单例。 */
class WifiManager
{
public:
    /// 返回某项业务连接是否仍然存在，例如 SSH 或 Web 会话。
    using BoolCallback = std::function<bool()>;
    /// WiFi 因空闲超时关闭前，用于通知 RTSP 释放网络相关资源。
    using StopRtspCallback = std::function<void(const char *)>;
    /// 返回主程序是否仍在运行；主程序结束时监控线程也应同步退出。
    using RunningCallback = std::function<bool()>;

    // 获取全局唯一的 WiFi 管理器实例。
    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static WifiManager &instance();

    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    WifiManager(const WifiManager &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    WifiManager &operator=(const WifiManager &) = delete;

    // 注册 SSH/Web 连接状态回调以及 WiFi 关闭前的 RTSP 停止回调。
    /**
     * @brief 注册 SSH/Web 连接状态回调以及 WiFi 关闭前的 RTSP 停止回调。
     * @param ssh_connected 外部连接查询或停止本地 RTSP 的回调。
     * @param web_connected 外部连接查询或停止本地 RTSP 的回调。
     * @param stop_rtsp 外部连接查询或停止本地 RTSP 的回调。
     */
    void setCallbacks(BoolCallback ssh_connected,
                      BoolCallback web_connected,
                      StopRtspCallback stop_rtsp);
    // 设置主程序运行状态回调，用于结束后台监控线程。
    /**
     * @brief 设置主程序运行状态回调，用于结束后台监控线程。
     * @param callback 业务回调；调用时机与生命周期见接口说明。
     */
    void setRunningCallback(RunningCallback callback);

    // 启动 WiFi 状态监控线程，负责网卡启动、IPv4 检查和空闲超时处理。
    /**
     * @brief 启动 WiFi 状态监控线程，负责网卡启动、IPv4 检查和空闲超时处理。
     */
    void startMonitor();
    // 请求监控线程退出，并等待线程完成清理。
    /**
     * @brief 请求监控线程退出，并等待线程完成清理。
     */
    void stopMonitor();
    // 等待 WiFi 获得 IPv4 或进入启动失败/停止状态。
    /**
     * @brief 等待 WiFi 获得 IPv4 或进入启动失败/停止状态。
     * @return 条件表达式 ready_.load() 的布尔结果。
     */
    bool waitStartupResult();
    // 返回当前 WiFi 是否已获得可用 IPv4 地址。
    /**
     * @brief 返回当前 WiFi 是否已获得可用 IPv4 地址。
     * @return 条件表达式 ready_.load() 的布尔结果。
     */
    bool isReady() const { return ready_.load(); }
    // 返回当前被管理的网卡名称，默认是 wlan0。
    /**
     * @brief 返回当前被管理的网卡名称，默认是 wlan0。
     * @return 返回 interface_name_。
     */
    const std::string &interfaceName() const { return interface_name_; }
    // 返回单次 WiFi 自动启动允许的最大尝试次数。
    /**
     * @brief 返回 WiFi 启动流程允许的最大尝试次数。
     * @return 返回 kMaxStartAttempts。
     */
    static unsigned int maxStartAttempts();

    // 析构时停止并回收监控线程。
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~WifiManager();

private:
    // 私有构造函数，配合 instance() 实现单例。
    /**
     * @brief 私有构造函数，配合 instance() 实现单例。
     */
    WifiManager();

    // 调用外部运行状态回调，判断是否继续执行监控。
    /**
     * @brief 调用外部运行状态回调，判断是否继续执行监控。
     * @return 条件表达式 running_callback_ ? running_callback_() : true 的布尔结果。
     */
    bool running() const;
    // 检查网卡是否已经获得 IPv4 地址。
    /**
     * @brief 检查网卡是否已经获得 IPv4 地址。
     * @return 条件表达式 network_interface_has_ipv4(interface_name_.c_str()) 的布尔结果。
     */
    bool interfaceHasIpv4() const;
    // 检查网卡设备是否已经被系统创建。
    /**
     * @brief 检查网卡设备是否已经被系统创建。
     * @return 条件表达式 network_interface_exists(interface_name_.c_str()) 的布尔结果。
     */
    bool interfaceExists() const;
    // 执行一次 WiFi 启动/恢复流程，并等待 IPv4 地址。
    /**
     * @brief 执行一次 WiFi 启动/恢复流程，并等待 IPv4 地址。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool retryIpv4();
    // 在驱动启动后等待网卡设备出现。
    /**
     * @brief 在驱动启动后等待网卡设备出现。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool waitForInterface();
    // 执行平台提供的 WiFi 启动脚本。
    /**
     * @brief 执行平台提供的 WiFi 启动脚本。
     * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
     */
    int runStartScript() const;
    // 第一次启动前对 WiFi 模块进行 GPIO 断电复位。
    /**
     * @brief 第一次启动前对 WiFi 模块进行 GPIO 断电复位。
     */
    void resetPowerBeforeFirstStart() const;
    // 空闲超时后停止网络进程、关闭网卡并切断模块电源。
    /**
     * @brief 空闲超时后停止网络进程、关闭网卡并切断模块电源。
     */
    void stopAfterIdleTimeout();
    // 后台监控主循环，维护网卡、IPv4 和业务活跃状态。
    /**
     * @brief 后台监控主循环，维护网卡、IPv4 和业务活跃状态。
     */
    void monitorLoop();

    /// 被监控的网络接口名称。
    std::string interface_name_;
    /// SSH 和 Web 活跃连接状态回调。
    BoolCallback ssh_connected_;
    /** @brief 检查是否存在 Web 调试连接的回调。 */
    BoolCallback web_connected_;
    /// 空闲关机前通知 RTSP 停止的回调。
    StopRtspCallback stop_rtsp_;
    /// 主程序运行状态回调。
    RunningCallback running_callback_;
    /// 请求监控线程停止的原子标志。
    std::atomic<bool> monitor_stop_;
    /// 标记是否因空闲超时关闭过 WiFi，防止再次自动启动。
    std::atomic<bool> monitor_disabled_by_idle_;
    /// 防止多个路径重复执行 WiFi 关机流程。
    std::atomic<bool> shutdown_started_;
    /// 当前累计的 WiFi 启动尝试次数。
    std::atomic<unsigned int> start_attempts_;
    /// WiFi 已获得 IPv4、可以进行网络通信的状态。
    std::atomic<bool> ready_;
    /// WiFi 启动已达到失败条件的状态。
    std::atomic<bool> start_failed_;
    /// 执行网卡监控和恢复工作的后台线程。
    std::thread monitor_thread_;
};

#endif
