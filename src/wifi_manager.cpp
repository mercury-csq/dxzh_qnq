/**
 * @file wifi_manager.cpp
 * @brief WiFi 供电、启动重试、调试连接保活与空闲关闭策略。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "wifi_manager.h"

#include "gpio_control.h"
#include "network_utils.h"

#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
/// WiFi 管理的固定参数集中定义，便于统一调整启动等待、重试和空闲关机策略。
const char *const kInterfaceName = "wlan0";
const unsigned int kIdleTimeoutSec = 10U * 60U;
const unsigned int kMonitorIntervalSec = 5U;
const unsigned int kInterfaceWaitSec = 60U;
const unsigned int kIpv4WaitSec = 30U;
const unsigned int kMaxStartAttempts = 3U;
const int kPowerGpio = 58;
const bool kPowerActiveHigh = false;
const unsigned int kFirstStartPowerOffMs = 1000U;
const unsigned int kShutdownSettleMs = 800U;

/**
 * @brief 未注册连接状态回调时默认返回 false，表示当前没有活跃业务连接。
 * @return 条件表达式 false 的布尔结果。
 */
bool defaultFalse()
{
    // 未注册连接状态回调时默认返回 false，表示当前没有活跃业务连接。
    return false;
}
}

/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
WifiManager &WifiManager::instance()
{
    // 使用函数内静态对象实现单例，确保整个程序只管理一个 wlan0 监控线程。
    static WifiManager manager;
    return manager;
}

/*
 * @brief 私有构造函数，配合 instance() 实现单例。
 */
WifiManager::WifiManager()
    : interface_name_(kInterfaceName),
      ssh_connected_(defaultFalse),
      web_connected_(defaultFalse),
      running_callback_([]() { return true; }),
      monitor_stop_(false),
      monitor_disabled_by_idle_(false),
      shutdown_started_(false),
      start_attempts_(0),
      ready_(false),
      start_failed_(false)
{
        // 构造阶段只初始化状态，不在这里启动线程或访问硬件；实际启动由 startMonitor() 控制。
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
WifiManager::~WifiManager()
{
        // 析构前设置停止标志并等待监控线程退出，避免线程继续访问已析构的对象。
    stopMonitor();
}

/*
 * @brief 注册 SSH/Web 连接状态回调以及 WiFi 关闭前的 RTSP 停止回调。
 */
void WifiManager::setCallbacks(BoolCallback ssh_connected,
                               BoolCallback web_connected,
                               StopRtspCallback stop_rtsp)
{
    // 空回调替换成默认实现，避免监控线程执行空 std::function 导致异常。
    ssh_connected_ = ssh_connected ? ssh_connected : BoolCallback(defaultFalse);
    web_connected_ = web_connected ? web_connected : BoolCallback(defaultFalse);
    stop_rtsp_ = stop_rtsp;
}

/*
 * @brief 设置主程序运行状态回调，用于结束后台监控线程。
 */
void WifiManager::setRunningCallback(RunningCallback callback)
{
    // 运行状态回调用于让外部主循环停止时同步结束 WiFi 监控。
    running_callback_ = callback ? callback : RunningCallback([]() { return true; });
}

/*
 * @brief 返回 WiFi 启动流程允许的最大尝试次数。
 * @return 返回 kMaxStartAttempts。
 */
unsigned int WifiManager::maxStartAttempts()
{
    return kMaxStartAttempts;
}

/*
 * @brief 调用外部运行状态回调，判断是否继续执行监控。
 * @return 条件表达式 running_callback_ ? running_callback_() : true 的布尔结果。
 */
bool WifiManager::running() const
{
    // 没有提供运行状态回调时按“仍在运行”处理，保证 WiFi 管理不会被意外中断。
    return running_callback_ ? running_callback_() : true;
}

/*
 * @brief 检查网卡是否已经获得 IPv4 地址。
 * @return 条件表达式 network_interface_has_ipv4(interface_name_.c_str()) 的布尔结果。
 */
bool WifiManager::interfaceHasIpv4() const
{
    // 只有网卡存在并且获得 IPv4 地址后，才认为 WiFi 真正可用于网络通信。
    return network_interface_has_ipv4(interface_name_.c_str());
}

/*
 * @brief 检查网卡设备是否已经被系统创建。
 * @return 条件表达式 network_interface_exists(interface_name_.c_str()) 的布尔结果。
 */
bool WifiManager::interfaceExists() const
{
    // 判断内核是否已经创建 wlan0，区分“驱动未加载”和“网卡已创建但尚未联网”。
    return network_interface_exists(interface_name_.c_str());
}

/*
 * @brief 第一次启动前对 WiFi 模块进行 GPIO 断电复位。
 */
void WifiManager::resetPowerBeforeFirstStart() const
{
    // 首次启动前先给 WiFi 模块做一次硬件电源复位，清除模块可能残留的异常状态。
    fprintf(stderr, "[wifi] reset power before first startup; GPIO%d high for %u ms, then low\n",
            kPowerGpio, kFirstStartPowerOffMs);
    if (!gpio_set_output(kPowerGpio, false, kPowerActiveHigh, "wifi-power"))
        return;
    // 保持断电一段时间，给模块内部电容放电和芯片复位留下足够时间。
    usleep(kFirstStartPowerOffMs * 1000U);
    // 恢复模块供电；失败时由后续网卡创建和 IPv4 检查报告启动失败。
    if (gpio_set_output(kPowerGpio, true, kPowerActiveHigh, "wifi-power"))
        fprintf(stderr, "[wifi] GPIO%d restored low; starting WiFi\n", kPowerGpio);
}

/*
 * @brief 在驱动启动后等待网卡设备出现。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool WifiManager::waitForInterface()
{
    // 驱动加载和 wlan0 创建设备节点可能需要数秒，因此按秒轮询而不是立即判定失败。
    for (unsigned int elapsed = 0; elapsed < kInterfaceWaitSec &&
         !monitor_stop_.load() && running(); ++elapsed)
    {
        if (interfaceExists())
        {
            fprintf(stderr, "[wifi] %s created after %u seconds\n",
                    interface_name_.c_str(), elapsed);
            return true;
        }
        // 每次等待前检查停止标志，避免 stopMonitor() 时继续阻塞整个退出流程。
        sleep(1);
    }
    // 循环可能因超时、外部停止或运行回调变为 false 而结束，最后再检查一次实际状态。
    return interfaceExists();
}

/*
 * @brief 执行平台提供的 WiFi 启动脚本。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int WifiManager::runStartScript() const
{
    // 启动脚本负责加载驱动、拉起 wlan0、启动 wpa_supplicant 及 DHCP 等平台相关操作。
    const int status = system("export PATH=/opt/sample/ws73:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH; cd /opt/sample/ws73 && /bin/sh ./wifi_sta.sh 0");
    if (status == -1)
    {
        fprintf(stderr, "[wifi] failed to execute startup script: %s\n", strerror(errno));
        return -1;
    }
    // system() 返回的是 waitpid 风格状态值，必须先判断是否被信号终止，再读取退出码。
    if (WIFSIGNALED(status))
    {
        fprintf(stderr, "[wifi] startup script terminated by signal %d\n", WTERMSIG(status));
        return -1;
    }
    if (!WIFEXITED(status))
    {
        fprintf(stderr, "[wifi] startup script ended unexpectedly, status=%d\n", status);
        return -1;
    }

    // 脚本退出码只表示脚本执行结果；最终是否联网仍由后面的网卡和 IPv4 检查决定。
    const int exit_code = WEXITSTATUS(status);
    if (exit_code != 0)
        fprintf(stderr, "[wifi] startup script exit code=%d; continue checking device state\n", exit_code);
    return exit_code;
}

/*
 * @brief 执行一次 WiFi 启动/恢复流程，并等待 IPv4 地址。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool WifiManager::retryIpv4()
{
    // 原子递增启动次数，避免监控状态变化时无限重复启动脚本；次数超过上限后进入失败状态。
    const unsigned int attempt = start_attempts_.fetch_add(1) + 1;
    if (attempt > kMaxStartAttempts)
    {
        start_attempts_.store(kMaxStartAttempts);
        start_failed_.store(true);
        fprintf(stderr, "[wifi] startup retry limit reached (%u attempts), keep application running\n",
                kMaxStartAttempts);
        return false;
    }

    const bool existed = interfaceExists();
    // 网卡存在但处于 down 状态时仍需要执行启动脚本；网卡已 up 则只等待关联和 DHCP。
    const bool interface_up = existed && network_interface_is_up(interface_name_.c_str());
    fprintf(stderr, "[wifi] startup attempt %u/%u: %s %s\n",
            attempt, kMaxStartAttempts, interface_name_.c_str(),
            existed ? "has no IPv4" : "does not exist");

    if (attempt == 1U)
        resetPowerBeforeFirstStart();

    if (!existed || !interface_up)
    {
        fprintf(stderr, "[wifi] %s %s; run WiFi startup script\n",
                interface_name_.c_str(), existed ? "is down" : "is absent");
        (void)runStartScript();
    }
    else
    {
        fprintf(stderr, "[wifi] %s is already up; wait for association/DHCP without restarting\n",
                interface_name_.c_str());
    }

    // 脚本可能已经返回，但驱动创建设备仍未完成，因此再次等待 wlan0 出现。
    if (!interfaceExists() && !waitForInterface())
    {
        if (attempt >= kMaxStartAttempts)
            start_failed_.store(true);
        fprintf(stderr, "[wifi] %s was not created, retry on next monitor cycle\n",
                interface_name_.c_str());
        return false;
    }

    if (!existed && !interfaceHasIpv4())
        fprintf(stderr, "[wifi] %s is now available; wait for association and DHCP\n",
                interface_name_.c_str());

    for (unsigned int elapsed = 0; elapsed < kIpv4WaitSec &&
         !monitor_stop_.load() && running(); ++elapsed)
    {
        if (interfaceHasIpv4())
        {
            // 成功获得 IPv4 后清零失败计数，后续掉线可按新的启动周期重新尝试。
            start_attempts_.store(0);
            ready_.store(true);
            start_failed_.store(false);
            fprintf(stderr, "[wifi] %s IPv4 acquired after %u seconds\n",
                    interface_name_.c_str(), elapsed);
            return true;
        }
        // 网卡关联和 DHCP 都是异步过程，每秒检查一次，避免高频查询网络状态。
        sleep(1);
    }

    // 循环可能在最后一次检查前结束，补一次即时状态确认，减少边界时刻的误判。
    if (interfaceHasIpv4())
    {
        start_attempts_.store(0);
        ready_.store(true);
        start_failed_.store(false);
        return true;
    }

    if (attempt >= kMaxStartAttempts)
        start_failed_.store(true);
    fprintf(stderr, "[wifi] %s still has no IPv4 after attempt %u/%u\n",
            interface_name_.c_str(), attempt, kMaxStartAttempts);
    return false;
}

/*
 * @brief 空闲超时后停止网络进程、关闭网卡并切断模块电源。
 */
void WifiManager::stopAfterIdleTimeout()
{
    // exchange 保证多个退出路径只有一个线程真正执行关机动作。
    if (shutdown_started_.exchange(true))
    {
        fprintf(stderr, "[wifi] shutdown already in progress or completed\n");
        return;
    }

    // 先停止 wpa_supplicant 和 DHCP 客户端，并删除控制 socket，避免下次启动复用旧会话。
    (void)system("for pid in $(ps | grep '[w]pa_supplicant' | grep 'wlan0' | awk '{print $1}'); do kill $pid 2>/dev/null; done; for pid in $(ps | grep '[u]dhcpc -i wlan0' | awk '{print $1}'); do kill $pid 2>/dev/null; done; rm -f /var/run/wpa_supplicant/wlan0");
    // 等待用户态网络进程退出后再关闭网卡，降低资源仍被占用的概率。
    usleep(200000);

    char command[256];
    // 优先使用 ip 命令，旧系统没有 ip 时回退到 ifconfig；snprintf 同时防止命令缓冲区溢出。
    const int written = snprintf(command, sizeof(command),
                                 "ip link set %s down >/dev/null 2>&1 || ifconfig %s down >/dev/null 2>&1",
                                 interface_name_.c_str(), interface_name_.c_str());
    const int status = written > 0 && (size_t)written < sizeof(command) ? system(command) : -1;
    if (status != 0)
        fprintf(stderr, "[wifi] stop failed for %s, ret=%d\n", interface_name_.c_str(), status);
    else
        fprintf(stderr, "[wifi] %s is down (no SSH/WEB within %u seconds)\n",
                interface_name_.c_str(), kIdleTimeoutSec);

    // 网卡 down 后再等待一小段时间，确保状态稳定后才切断 WiFi 模块电源。
    usleep(kShutdownSettleMs * 1000U);
    (void)gpio_set_output(kPowerGpio, false, kPowerActiveHigh, "wifi-power");
    fprintf(stderr, "[wifi] module power disabled after idle timeout\n");
}

/*
 * @brief 后台监控主循环，维护网卡、IPv4 和业务活跃状态。
 */
void WifiManager::monitorLoop()
{
    // last_active_time 仅在 IPv4 已就绪后使用；掉线期间清空，避免把断网时间计入空闲时间。
    std::chrono::steady_clock::time_point last_active_time;
    bool ipv4_ready = false;
    bool had_ipv4 = false;
    while (!monitor_stop_.load() && running())
    {
        if (!interfaceHasIpv4())
        {
            // IPv4 丢失时先暂停空闲关机计时，优先尝试恢复网络。
            ready_.store(false);
            if (ipv4_ready)
                fprintf(stderr, "[wifi] %s IPv4 lost, pause idle timer\n", interface_name_.c_str());
            ipv4_ready = false;
            last_active_time = std::chrono::steady_clock::time_point();

            if (had_ipv4 && interfaceExists() && !network_interface_is_up(interface_name_.c_str()))
            {
                // 如果外部明确把网卡置为 admin-down，则不主动反复拉起，避免和其他控制逻辑互相抢状态。
                start_failed_.store(true);
                fprintf(stderr, "[wifi] %s is admin-down; not attempting to restart monitor\n",
                        interface_name_.c_str());
                return;
            }

            if (!retryIpv4())
            {
                // 达到最大次数后退出自动重试，但不影响主应用继续运行。
                if (start_attempts_.load() >= kMaxStartAttempts)
                {
                    fprintf(stderr, "[wifi] startup failed after %u attempts; disable automatic retries and keep application running\n",
                            kMaxStartAttempts);
                    return;
                }
                // 本轮恢复失败，等待下一个监控周期再尝试，避免连续执行启动脚本。
                std::this_thread::sleep_for(std::chrono::seconds(kMonitorIntervalSec));
                continue;
            }
        }

        if (!ipv4_ready)
        {
            // 从未就绪切换到就绪时只初始化一次空闲计时起点。
            ipv4_ready = true;
            had_ipv4 = true;
            ready_.store(true);
            start_failed_.store(false);
            last_active_time = std::chrono::steady_clock::now();
            fprintf(stderr, "[wifi] %s IPv4 ready, start %u-second idle timer\n",
                    interface_name_.c_str(), kIdleTimeoutSec);
        }

        const bool connected = ssh_connected_() || web_connected_();
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (connected)
        {
            // SSH 或 Web 任一业务连接存在，都视为活跃状态并刷新空闲计时器。
            last_active_time = now;
        }
        else
        {
            // 没有活跃连接时计算连续空闲时长，只有超过阈值才执行关机。
            const std::chrono::seconds idle_time =
                std::chrono::duration_cast<std::chrono::seconds>(now - last_active_time);
            if (idle_time >= std::chrono::seconds(kIdleTimeoutSec))
            {
                fprintf(stderr, "[wifi] idle timeout reached, shutting down %s and stop monitor thread\n",
                        interface_name_.c_str());
                monitor_disabled_by_idle_.store(true);
                ready_.store(false);
                // 先通知 RTSP 释放网络和媒体资源，再停止 WiFi，避免业务线程继续使用已关闭的网卡。
                if (stop_rtsp_)
                    stop_rtsp_("WiFi idle timeout");
                stopAfterIdleTimeout();
                return;
            }
        }
        // 周期性检查连接、网卡和停止状态；线程停止时最多等待一个监控周期。
        std::this_thread::sleep_for(std::chrono::seconds(kMonitorIntervalSec));
    }
}

/*
 * @brief 启动 WiFi 状态监控线程，负责网卡启动、IPv4 检查和空闲超时处理。
 */
void WifiManager::startMonitor()
{
    // WiFi 因空闲超时主动关闭后禁止自动重新创建监控线程，防止反复上电和关机。
    if (monitor_disabled_by_idle_.load())
        return;
    monitor_stop_.store(false);
    // 如果旧线程仍然可 join，先等待其结束，再创建新的监控线程。
    if (monitor_thread_.joinable())
        monitor_thread_.join();
    monitor_thread_ = std::thread(&WifiManager::monitorLoop, this);
}

/*
 * @brief 请求监控线程退出，并等待线程完成清理。
 */
void WifiManager::stopMonitor()
{
    // 设置原子停止标志；monitorLoop 会在网络等待和周期循环中检查它。
    monitor_stop_.store(true);
    // join 保证调用返回时后台线程已经不再访问 WifiManager 成员。
    if (monitor_thread_.joinable())
        monitor_thread_.join();
}

/*
 * @brief 等待 WiFi 获得 IPv4 或进入启动失败/停止状态。
 * @return 条件表达式 ready_.load() 的布尔结果。
 */
bool WifiManager::waitStartupResult()
{
    // 启动调用方等待“成功、失败、外部停止”三种终态，避免无限等待 DHCP 结果。
    while (running() && !ready_.load() && !start_failed_.load() && !monitor_stop_.load())
        // 使用短周期等待，让启动结果能够及时反馈，同时避免忙等占满 CPU。
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // 只有 ready_ 为 true 才表示已获得可用 IPv4；失败或停止都返回 false。
    return ready_.load();
}
