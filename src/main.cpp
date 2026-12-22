/**
 * @file main.cpp
 * @brief 终端程序入口、硬件平台适配、AI 告警与雷视融合叠加。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <openssl/md5.h>
#include <pthread.h>
#include <sys/select.h>
#include <fcntl.h>
#include <sys/time.h>
#include <stdarg.h>
#include <algorithm>
#include <deque>
#include <chrono>
#include <vector>
#include <utility>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>
#include "udp_comm.h"
#include "message_handler.h"
#include "video_pipeline.h"
#include "video_pipeline_internal.h"
#include "file_processor.h"
#include "photo_manager.h"
#include "onvif_manager.h"
#include "nanoradar_sdk_probe.h"
#include "audio_alarm.h"
#include "gpio_control.h"
#include "ptz_control.h"
#include "wifi_manager.h"
#include "cellular_manager.h"

/* ---------- FFmpeg 头文件 ---------- */
extern "C"
{
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include "ot_buffer.h"
#include "ss_mpi_sys.h"
#include "ss_mpi_sys_bind.h"
#include "ss_mpi_vb.h"
#include "ss_mpi_vdec.h"
#include "ss_mpi_vpss.h"
#include "ss_mpi_venc.h"
#include "sample_common_svp_npu.h"
#include "sample_common_svp_npu_model.h"
}

/* ---------- RtspServer API ---------- */
#include "rtsp_server_api.h"
#include "default_config.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ---------- 默认配置 ---------- */
/// 本文件是设备侧 ONVIF + RTSP + AI 报警 + 远端 UDP 控制的核心入口。
/// 它负责：
/// 1) ONVIF 设备发现与 RTSP 地址获取；
/// 2) 本地 RTSP 和远端视频输出；
/// 3) YOLO/AI 推理与报警确认；
/// 4) 雷达与 AI 融合绘制；
/// 5) 照片抓拍与上传；
/// 6) WiFi/4G 网络状态与设备运行状态管理。
/// 由于它是整个样例工程的总入口，代码中同时混合了设备驱动调用、AI 处理、网络通信和协议栈抽象，
/// 因此要特别注意线程同步、状态切换和资源释放顺序。
/** @brief 摄像机 RTSP 认证配置文件路径。 */
#define RTSP_AUTH_CONFIG_FILE default_config::path(default_config::File::RtspAuth)
/** @brief 主站通信地址、网卡和设备号配置文件路径。 */
#define UDP_ONLINE_CONFIG_FILE default_config::path(default_config::File::UdpOnline)
/** @brief ONVIF 服务发现和 Profile 上下文缓存文件路径。 */
#define CACHE_FILE "/tmp/onvif_device_context.cache"

/* ---------- 宏定义 ---------- */
/** @brief ONVIF 多播地址 */
#define ONVIF_MCAST_ADDR "239.255.255.250"          // ONVIF 多播地址
/** @brief ONVIF 多播端口 */
#define ONVIF_MCAST_PORT 3702                       // ONVIF 多播端口
/** @brief ONVIF 接收超时时间（秒） */
#define ONVIF_RECV_TIMEOUT_SEC 8                    // ONVIF 接收超时时间（秒）
/** @brief 默认 HTTP 端口 */
#define DEFAULT_HTTP_PORT 80                        // 默认 HTTP 端口
/** @brief 最大响应缓冲区大小 */
#define MAX_RESPONSE 32768                          // 最大响应缓冲区大小
/** @brief 最大 URL 长度 */
#define MAX_URL 512                                 // 最大 URL 长度
/** @brief 最大令牌长度 */
#define MAX_TOKEN 256                               // 最大令牌长度
/** @brief 工具构建标记 */
#define TOOL_BUILD_TAG "2026-09-11-wifi-power-reset-before-start-v32" // 工具构建标记
/** @brief SOAP 调用硬超时时间（秒） */
#define SOAP_CALL_HARD_TIMEOUT_SEC 6                // SOAP 调用硬超时时间（秒）
/** @brief RTSP 包队列削减阈值 */
#define RTSP_PACKET_QUEUE_SHED_THRESHOLD 128        // RTSP 包队列削减阈值
/** @brief RTSP 包队列追赶高水位线 */
#define RTSP_PACKET_QUEUE_CATCHUP_HIGH 96           // RTSP 包队列追赶高水位线
/** @brief VENC 本地错误码：空帧 */
#define VENC_LOCAL_ERR_NULL_FRAME (-1001)           // VENC 本地错误码：空帧
/** @brief VENC 本地错误码：初始化失败 */
#define VENC_LOCAL_ERR_INIT (-1002)                 // VENC 本地错误码：初始化失败
/** @brief VENC 本地错误码：格式错误 */
#define VENC_LOCAL_ERR_FORMAT (-1003)               // VENC 本地错误码：格式错误
/** @brief VENC 本地错误码：无视频缓冲区 */
#define VENC_LOCAL_ERR_NO_VB (-1004)                // VENC 本地错误码：无视频缓冲区
/** @brief VENC 本地错误码：内存映射失败 */
#define VENC_LOCAL_ERR_MMAP (-1005)                 // VENC 本地错误码：内存映射失败
/** @brief 程序启动后等待系统设备与驱动稳定 */
#define SYSTEM_STARTUP_SETTLE_SEC 15U                 // 程序启动后等待系统设备与驱动稳定
/** @brief AI 抓拍解锁所需连续无检测框时长（毫秒） */
#define AI_CAPTURE_COOLDOWN_NO_DETECTION_MS (60ULL * 1000ULL) // AI 抓拍解锁所需连续无检测框时长（毫秒）
/** @brief 报警确认时间窗口（毫秒） */
#define AI_ALARM_CONFIRM_WINDOW_MS (1ULL * 1000ULL)           // 报警确认时间窗口（毫秒）
/** @brief 窗口内最少独立推理结果数 */
#define AI_ALARM_CONFIRM_MIN_RESULTS 8U                       // 窗口内最少独立推理结果数
/** @brief 报警确认命中率分子：3/5 */
#define AI_ALARM_CONFIRM_RATIO_NUM 3U                        // 报警确认命中率分子：3/5
/** @brief 报警确认命中率分母：3/5 */
#define AI_ALARM_CONFIRM_RATIO_DEN 5U                        // 报警确认命中率分母：3/5
/** @brief 每隔两个解码帧提交一次推理 */
#define AI_INFERENCE_FRAME_STRIDE 2U                          // 每隔两个解码帧提交一次推理
/** @brief 雷视融合输入 PPM 文件的命名前缀。 */
#define AI_CAPTURE_PPM_PREFIX "ai_capture"
/** @brief 报警灯 GPIO，低电平打开 */
#define ALARM_LIGHT_GPIO (72)                  // 报警灯 GPIO，低电平打开
/** @brief 报警灯有效电平选择，0 表示低有效。 */
#define ALARM_LIGHT_ACTIVE_HIGH 0

/// ===================== 全局状态与业务控制 =====================
/// 这些变量在多个线程之间共享：
/// 1) message_handler 侧用于接收外部拍照/预置位命令；
/// 2) 视频处理主循环用于抓拍与定时拍照；
/// 3) 监控线程/后台任务可能读取这些状态做条件判断。
/// 由于采用的是原子/volatile 结合的方式，后续如果继续扩展，建议统一使用 std::atomic<uint32_t>
/// 或单独的状态对象封装，减少跨线程共享的裸变量对可维护性的影响。
volatile int g_photo_trigger_upload = 0; ///< 拍照触发标志：外部请求一张照片后置 1，消费后清零。
volatile int g_photo_upload_channel = 1; ///< 拍照通道，默认使用通道 1
volatile int g_photo_upload_preset = 0;  ///< 拍照预置位，0 表示默认预置
uint64_t g_last_photo_time_ms = 0;       ///< 上次拍照时间（毫秒），用于自动拍照间隔控制
int g_photo_interval_ms = 0;             ///< 自动拍照间隔（毫秒），0 表示不启用自动拍照
/** @brief 主站控制和媒体传输优先使用的网卡名称。 */
static std::string g_platform_iface_name = "eth1";

/**
 * @brief 按低有效 GPIO72 设置报警灯状态。
 * @param enabled 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool set_alarm_light(bool enabled)
{
    return gpio_set_output(ALARM_LIGHT_GPIO, enabled,
                           ALARM_LIGHT_ACTIVE_HIGH != 0, "alarm-gpio");
}

// AudioAlarm arbitrates GPIO70 power between local alarms and broadcasts.
/**
 * @brief AudioAlarm arbitrates GPIO70 power between local alarms and broadcasts.
 * @param enabled 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 条件表达式 AudioAlarm::instance().set_output_power(enabled) 的布尔结果。
 */
static bool set_audio_power(bool enabled)
{
    return AudioAlarm::instance().set_output_power(enabled);
}

/** @brief 已加载的摄像机认证用户名。 */
static char g_user[64] = {};
/** @brief 已加载的摄像机认证密码。 */
static char g_pass[64] = {};


// 加载 RTSP 认证配置文件
/**
 * @brief 加载 RTSP 认证配置文件
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int load_rtsp_auth_config(void)
{
    // 配置缺失时先创建默认文件再重读；
    // 解析到临时用户名和密码缓冲区，要求两项非空且未超长，全部有效后才提交到全局凭据。
    const char *config_path = RTSP_AUTH_CONFIG_FILE;

    if (!default_config::ensure(default_config::File::RtspAuth, config_path))
        return -1;
    FILE *file = fopen(config_path, "r");
    if (!file)
    {
        fprintf(stderr, "[auth] cannot open %s: %s\n", config_path, strerror(errno));
        return -1;
    }

    char loaded_user[sizeof(g_user)] = {0};
    char loaded_pass[sizeof(g_pass)] = {0};
    char line[256];
    bool invalid_value = false;
    while (fgets(line, sizeof(line), file))
    {
        char *line_end = strpbrk(line, "\r\n");
        if (line_end)
            *line_end = '\0';
        if (strncmp(line, "user=", 5) == 0)
        {
            if (strlen(line + 5) >= sizeof(loaded_user))
                invalid_value = true;
            else
                strcpy(loaded_user, line + 5);
        }
        else if (strncmp(line, "pass=", 5) == 0)
        {
            if (strlen(line + 5) >= sizeof(loaded_pass))
                invalid_value = true;
            else
                strcpy(loaded_pass, line + 5);
        }
    }
    fclose(file);

    if (invalid_value || loaded_user[0] == '\0' || loaded_pass[0] == '\0')
    {
        fprintf(stderr, "[auth] invalid %s: both user and pass are required\n", config_path);
        return -1;
    }
    strncpy(g_user, loaded_user, sizeof(g_user) - 1);
    g_user[sizeof(g_user) - 1] = '\0';
    strncpy(g_pass, loaded_pass, sizeof(g_pass) - 1);
    g_pass[sizeof(g_pass) - 1] = '\0';
    fprintf(stderr, "[auth] loaded RTSP credentials from %s (user=%s)\n",
            config_path, g_user);
    return 0;
}

/* ---------- YOLOv8 推理上下文 ---------- */

/** @brief 进程信号处理与主循环共享的运行标志。 */
volatile sig_atomic_t g_running = 1;
/** @brief 当前是否允许本地 RTSP 输出媒体。 */
static std::atomic<bool> g_local_rtsp_streaming{false};
/** @brief 本地 RTSP 服务是否已启动。 */
static std::atomic<bool> g_local_rtsp_server_started{false};
/// 主站视频请求后保持关闭本地 RTSP，直到进程重新启动。
static std::atomic<bool> g_local_rtsp_disabled_by_master{false};
/** @brief 保护本地 RTSP 服务与输出状态的互斥量。 */
static std::mutex g_local_rtsp_mutex;

/*
 * @brief 停止本地 RTSP 输出并记录触发原因。
 */
static void stop_local_rtsp_stream(const char *reason);

#ifdef DEBUG
#define DEBUG_PRINT(...) fprintf(stderr, __VA_ARGS__)
#else
/** @brief 按当前构建开关输出调试文本。 */
#define DEBUG_PRINT(...) ((void)0)
#endif

/* ---------- 保留的辅助函数 ---------- */
// 为 RTSP URL 注入用户名和密码，以便 ONVIF / 设备流地址在访问时使用鉴权信息。
// 设计目标是：
// 1) 保留原始 URL 的 scheme 和 path；
// 2) 仅在 g_user / g_pass 已配置时插入认证信息；
// 3) 避免通过字符串拼接破坏已有的 authority、host 或 query 部分。
// 该函数主要用于把“裸地址”转换成带鉴权的实际访问地址，方便后续的 RTSP 拉流和报警流转发。
/*
 * @brief 将 RTSP 地址中的用户名和密码应用到输出地址，供 FFmpeg 建立认证连接。
 * @param in_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param out_url 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param out_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示输出 URL 可用；非 0 表示输入或输出缓冲区不满足要求。
 * @note 无 scheme 或空用户名分支使用截断复制并返回 0；重写认证 URL 的分支会检查输出长度。
 */
int apply_rtsp_credentials(const char *in_url, char *out_url, size_t out_len)
{
    // 解析 URL 的 scheme、authority 和路径，按当前凭据重写认证段并检查 snprintf 长度；
    // 无 scheme 或未设置用户名的复制分支只保证 NUL 终止。
    if (!in_url || !out_url || out_len == 0)
        return -1;
    const char *scheme = strstr(in_url, "://");
    if (!scheme)
    {
        strncpy(out_url, in_url, out_len - 1);
        out_url[out_len - 1] = '\0';
        return 0;
    }
    const char *authority = scheme + 3;
    const char *path = strchr(authority, '/');
    const char *authority_end = path ? path : (in_url + strlen(in_url));
    const char *host = authority;
    const char *at_sign = (const char *)memchr(authority, '@', (size_t)(authority_end - authority));
    if (at_sign)
        host = at_sign + 1;
    if (g_user[0] == '\0')
    {
        strncpy(out_url, in_url, out_len - 1);
        out_url[out_len - 1] = '\0';
        return 0;
    }
    size_t prefix_len = (size_t)(scheme - in_url + 3);
    int written = snprintf(out_url, out_len,
                           "%.*s%s:%s@%.*s%s",
                           (int)prefix_len, in_url, g_user, g_pass,
                           (int)(authority_end - host), host,
                           path ? path : "");
    if (written < 0 || (size_t)written >= out_len)
        return -1;
    return 0;
}

// 获取当前时间的毫秒数
/*
 * @brief 返回系统时钟的毫秒时间，用于现有视频统计和调度。
 * @return gettimeofday 返回的系统时间毫秒值；系统校时可能改变该值。
 */
uint64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
}

// 检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 SSH 连接（本地或远程端口为 22，状态为 ESTABLISHED）
/**
 * @brief 检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 SSH 连接（本地或远程端口为 22，状态为 ESTABLISHED）
 * @param proc_file 待扫描的 /proc/net/tcp 或 tcp6 状态文件路径。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool has_established_ssh_connection_in_proc(const char *proc_file)
{
    // 逐行读取内核 TCP 表，跳过表头并解析本地端口与连接状态；
    // 只把 SSH 端口的 ESTABLISHED 连接视为调试保活。
    FILE *fp = fopen(proc_file, "r");
    if (!fp)
        return false;

    char line[512];
    if (!fgets(line, sizeof(line), fp))
    {
        fclose(fp);
        return false;
    }

    while (fgets(line, sizeof(line), fp))
    {
        char local_addr[80] = {0};
        char remote_addr[80] = {0};
        unsigned int local_port = 0;
        unsigned int remote_port = 0;
        unsigned int state = 0;
        int parsed = sscanf(line,
                            " %*d: %79[0-9A-Fa-f]:%x %79[0-9A-Fa-f]:%x %x",
                            local_addr, &local_port, remote_addr, &remote_port, &state);
        if (parsed == 5 && state == 0x01 && (local_port == 22 || remote_port == 22))
        {
            fclose(fp);
            return true;
        }
    }

    fclose(fp);
    return false;
}

// 检查端口是否为常见的 Web 调试端口（80, 443, 8080, 9222）
/**
 * @brief 检查端口是否为常见的 Web 调试端口（80, 443, 8080, 9222）
 * @param port 端口号，或接收解析结果的输出指针。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool is_web_debug_port(unsigned int port)
{
    static const unsigned int k_web_debug_ports[] = {80, 443, 8080, 9222};
    for (size_t i = 0; i < sizeof(k_web_debug_ports) / sizeof(k_web_debug_ports[0]); ++i)
    {
        if (port == k_web_debug_ports[i])
            return true;
    }
    return false;
}

// SSH 连接检查函数，检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 SSH 连接（本地或远程端口为 22，状态为 ESTABLISHED）
/**
 * @brief SSH 连接检查函数，检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 SSH 连接（本地或远程端口为 22，状态为 ESTABLISHED）
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool has_established_ssh_connection(void)
{
    return has_established_ssh_connection_in_proc("/proc/net/tcp") ||
           has_established_ssh_connection_in_proc("/proc/net/tcp6");
}

// web 连接检查函数，检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 Web 连接（本地或远程端口为常见的 Web 调试端口，状态为 ESTABLISHED）
/**
 * @brief web 连接检查函数，检查 /proc/net/tcp 或 /proc/net/tcp6 中是否存在已建立的 Web 连接（本地或远程端口为常见的 Web 调试端口，状态为 ESTABLISHED）
 * @param proc_file 待扫描的 /proc/net/tcp 或 tcp6 状态文件路径。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool has_established_web_connection_in_proc(const char *proc_file)
{
    // 解析内核 TCP/TCP6 表的连接状态和本地端口；
    // 只匹配已建立的 Web 调试端口，监听 socket 不算活动连接。
    FILE *fp = fopen(proc_file, "r");
    if (!fp)
        return false;

    char line[512];
    if (!fgets(line, sizeof(line), fp))
    {
        fclose(fp);
        return false;
    }

    while (fgets(line, sizeof(line), fp))
    {
        char local_addr[80] = {0};
        char remote_addr[80] = {0};
        unsigned int local_port = 0;
        unsigned int remote_port = 0;
        unsigned int state = 0;
        int parsed = sscanf(line,
                            " %*d: %79[0-9A-Fa-f]:%x %79[0-9A-Fa-f]:%x %x",
                            local_addr, &local_port, remote_addr, &remote_port, &state);
        if (parsed == 5 && state == 0x01 &&
            (is_web_debug_port(local_port) || is_web_debug_port(remote_port)))
        {
            fclose(fp);
            return true;
        }
    }

    fclose(fp);
    return false;
}

/**
 * @brief 检查 IPv4/IPv6 TCP 表中是否存在已建立的 Web 调试连接。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool has_established_web_connection(void)
{
    return has_established_web_connection_in_proc("/proc/net/tcp") ||
           has_established_web_connection_in_proc("/proc/net/tcp6");
}

// 停止本地 RTSP 服务；与编码线程的帧推送通过同一把锁串行化。
// 设计意图是：RTSP 服务器启动/停止与视频帧推送共享同一互斥锁，避免在重启/关闭过程中发生
// 帧推送时序错误，导致本地流断开时仍有残留帧写入造成异常。
/**
 * @brief 停止本地 RTSP 输出并记录触发原因。
 * @param reason 诊断信息文本或接收错误说明的输出指针。
 */
static void stop_local_rtsp_stream(const char *reason)
{
    std::lock_guard<std::mutex> lock(g_local_rtsp_mutex);
    const bool was_streaming = g_local_rtsp_streaming.exchange(false);
    const bool server_started = g_local_rtsp_server_started.exchange(false);
    if (!was_streaming && !server_started)
        return;
    rtsp_server_stop();
    fprintf(stderr, "[rtsp] local stream stopped: %s\n", reason ? reason : "unspecified");
}

// 通用坐标范围限制，供业务叠加层使用。
// 这里使用了手写 clamp，能够避免 AI 检测框、雷达融合结果等坐标越界，减少绘制和上传时的重复判断。
/**
 * @brief 通用坐标范围限制，供业务叠加层使用。
 * @param v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param lo 数值限制的下界或上界。
 * @param hi 数值限制的下界或上界。
 * @return 限制到闭区间 [lo, hi] 的输入值。
 */
static inline int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
// =================== 绘制设备状态水印到 YUV 帧 ====================
/*
 * @brief 绘制设备联网、报警等运行状态水印。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param message_handler 共享协议处理器，供查询状态、告警上报或照片上传使用。
 */
void draw_device_status_watermark(AVFrame *frame, const MessageHandler &message_handler)
{
    if (!frame)
        return;
    uint8_t signal_strength = 0;
    const bool signal_valid = message_handler.getSignalStrength(&signal_strength);
    const uint16_t battery_voltage_centivolts = message_handler.getBatteryVoltageCentivolts();
    char status[64];
    if (battery_voltage_centivolts == 0xFFFF && signal_valid)
    {
        (void)snprintf(status, sizeof(status), "\xB5\xE7\xC1\xBF:\xCE\xDE  \xD0\xC5\xBA\xC5:%u%%",
                       signal_strength);
    }
    else if (battery_voltage_centivolts == 0xFFFF)
    {
        (void)snprintf(status, sizeof(status), "\xB5\xE7\xC1\xBF:\xCE\xDE  \xD0\xC5\xBA\xC5:\xCE\xDE");
    }
    else if (signal_valid)
    {
        // HZK16 使用 GB2312 编码；水印内容为“电量 x.xxV 信号 xx%”。
        (void)snprintf(status, sizeof(status), "\xB5\xE7\xC1\xBF:%u.%02uV  \xD0\xC5\xBA\xC5:%u%%",
                       static_cast<unsigned int>(battery_voltage_centivolts / 100),
                       static_cast<unsigned int>(battery_voltage_centivolts % 100),
                       signal_strength);
    }
    else
    {
        (void)snprintf(status, sizeof(status), "\xB5\xE7\xC1\xBF:%u.%02uV  \xD0\xC5\xBA\xC5:\xCE\xDE",
                       static_cast<unsigned int>(battery_voltage_centivolts / 100),
                       static_cast<unsigned int>(battery_voltage_centivolts % 100));
    }

    // 中文 1 倍、英文数字 2 倍，使两者视觉高度接近。
    yolov8_draw_text(frame, 55, 80, status, 235, 128, 128, 2, 4);
}

/** @brief 保护雷视融合叠加缓存的互斥量。 */
static pthread_mutex_t g_fusion_overlay_mutex = PTHREAD_MUTEX_INITIALIZER;
/** @brief 供视频绘制使用的最近一次融合目标快照。 */
static std::vector<Result> g_fusion_overlay_results;
/// 当前帧是否已经完成融合叠加绘制，避免在抓拍处理和主循环中重复写入相同图层。
/// 该状态本身是一个瞬时标志，若后续扩展更复杂的多线程同步，建议改为 std::atomic<bool>。
bool g_fusion_overlay_drawn_on_current_frame = false;

/**
 * @brief 清除缓存的雷视融合结果并复位当前帧叠加状态。
 */
static void clear_fusion_overlay_results()
{
    pthread_mutex_lock(&g_fusion_overlay_mutex);
    g_fusion_overlay_results.clear();
    pthread_mutex_unlock(&g_fusion_overlay_mutex);
}

/**
 * @brief 更新后续视频叠加使用的雷视融合结果缓存。
 * @param fusion_result AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 */
static void set_fusion_overlay_results(const RadarAndAIMergeResult &fusion_result)
{
    pthread_mutex_lock(&g_fusion_overlay_mutex);
    if (fusion_result.status == RadarAndAIMergeResult::MERGE_SUCCESS)
        g_fusion_overlay_results = fusion_result.resultList;
    else
        g_fusion_overlay_results.clear();
    pthread_mutex_unlock(&g_fusion_overlay_mutex);
}

/**
 * @brief 跳过 PPM 头部的空白和注释并读取一个字段。
 * @param file 已打开的 PPM 文件流，读取后由调用方关闭。
 * @param token ONVIF Profile 令牌或解析后的文本字段。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool read_ppm_header_token(FILE *file, std::string *token)
{
    // 先跳过空白及 # 注释，再累积到下一个分隔符；
    // EOF 和缺失字段返回失败，调用方据此拒绝残缺 PPM。
    if (!file || !token)
        return false;
    token->clear();
    int ch = EOF;
    for (;;)
    {
        ch = fgetc(file);
        if (ch == '#')
        {
            while ((ch = fgetc(file)) != EOF && ch != '\n')
            {
            }
            continue;
        }
        if (ch == EOF)
            return false;
        if (!isspace(static_cast<unsigned char>(ch)))
            break;
    }
    do
    {
        if (token->size() >= 31)
            return false;
        token->push_back(static_cast<char>(ch));
        ch = fgetc(file);
    } while (ch != EOF && !isspace(static_cast<unsigned char>(ch)));
    if (ch != EOF)
        ungetc(ch, file);
    return !token->empty();
}

// 将 SDK 写入的 P6 PPM 合成回当前帧，确保上传 JPEG 与 SDK 融合图的线条和标记一致。
// 这一步的意义在于：雷达融合结果本身已经在 PPM 图中绘制好了，直接复用可以避免再次手工绘制时
// 出现坐标偏差、线宽不一致或缺失标记的问题。只有在 PPM 解析/合成失败时，才退回到 draw_fusion_overlay_results()。
/**
 * @brief 将 SDK 写入的 P6 PPM 合成回当前帧，确保上传 JPEG 与 SDK 融合图的线条和标记一致。
 * @param ppm_path 文件或目录路径；具体用途见函数说明。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool apply_fusion_ppm_to_frame(const std::string &ppm_path, AVFrame *frame)
{
    // 检查 P6 头、尺寸和最大像素值，完整读入 RGB 数据后再按目标帧格式转换；
    // 尺寸不符或分配/读取失败不覆盖当前帧。
    if (ppm_path.empty() || !frame || !frame->data[0] || frame->width <= 0 || frame->height <= 0)
        return false;

    FILE *file = fopen(ppm_path.c_str(), "rb");
    std::string magic;
    std::string width_token;
    std::string height_token;
    std::string max_value_token;
    const bool header_ok = file && read_ppm_header_token(file, &magic) &&
                           read_ppm_header_token(file, &width_token) &&
                           read_ppm_header_token(file, &height_token) &&
                           read_ppm_header_token(file, &max_value_token);
    char *end = NULL;
    const long width = header_ok ? strtol(width_token.c_str(), &end, 10) : 0;
    const bool width_ok = end && *end == '\0';
    const long height = header_ok ? strtol(height_token.c_str(), &end, 10) : 0;
    const bool height_ok = end && *end == '\0';
    const long max_value = header_ok ? strtol(max_value_token.c_str(), &end, 10) : 0;
    const bool max_value_ok = end && *end == '\0';
    int separator = file ? fgetc(file) : EOF;
    if (separator == '\r' && file)
    {
        const int next = fgetc(file);
        if (next != '\n' && next != EOF)
            ungetc(next, file);
    }

    const bool dimensions_ok = magic == "P6" && width_ok && height_ok && max_value_ok &&
                               width == frame->width && height == frame->height && max_value == 255 &&
                               separator != EOF && isspace(static_cast<unsigned char>(separator));
    if (!dimensions_ok)
    {
        if (file)
            fclose(file);
        fprintf(stderr, "[ai-capture] invalid fusion PPM header: %s\n", ppm_path.c_str());
        return false;
    }

    const size_t rgb_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 3U;
    std::vector<uint8_t> rgb(rgb_size);
    const bool read_ok = fread(rgb.data(), 1, rgb.size(), file) == rgb.size();
    fclose(file);
    if (!read_ok)
    {
        fprintf(stderr, "[ai-capture] incomplete fusion PPM: %s\n", ppm_path.c_str());
        return false;
    }

    const uint8_t *source_data[4] = {rgb.data(), NULL, NULL, NULL};
    const int source_linesize[4] = {static_cast<int>(width * 3), 0, 0, 0};
    struct SwsContext *sws = sws_getContext(static_cast<int>(width), static_cast<int>(height), AV_PIX_FMT_RGB24,
                                            frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                            SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws)
        return false;
    const int scaled = sws_scale(sws, source_data, source_linesize, 0, frame->height,
                                 frame->data, frame->linesize);
    sws_freeContext(sws);
    if (scaled != frame->height)
    {
        fprintf(stderr, "[ai-capture] cannot apply fusion PPM to JPEG frame\n");
        return false;
    }
    return true;
}

// 使用雷达与 AI 融合后的结果在当前帧上叠加文本说明。
// 这里不直接依赖外部图像缓存，而是从共享结果列表中读取状态，保证同一帧内的绘制和上传保持一致。
// 这种方式适合在抓拍前后进行“显示层绘制”，但需要注意：如果绘制逻辑过重，可能会影响编码和实时性能。
/*
 * @brief 绘制融合后的检测结果、状态信息或其他业务叠加层。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void draw_fusion_overlay_results(AVFrame *frame)
{
    // 锁内复制融合结果后立即解锁，随后按目标框选择标注位置；
    // 根据文字长度选择缩放，超出底部时移到框上方，并限制 y 到图像范围。
    if (!frame)
        return;
    std::vector<Result> results;
    pthread_mutex_lock(&g_fusion_overlay_mutex);
    results = g_fusion_overlay_results;
    pthread_mutex_unlock(&g_fusion_overlay_mutex);

    for (size_t i = 0; i < results.size(); ++i)
    {
        const Result &result = results[i];
        const AIInformation &ai = result.aiInformation;
        const int x = clamp_int(ai.topLeftX, 0, frame->width - 1);
        char line1[96];
        char line2[96];
        if (result.status == Result::STATUS_NO_DETECTION_BY_RADAR)
        {
            (void)snprintf(line1, sizeof(line1), "RADAR:NO MATCH");
            line2[0] = '\0';
        }
        else
        {
            (void)snprintf(line1, sizeof(line1), "DC:%.1f DL:%.1f V:%.1f",
                           result.distanceToChannel, result.distanceToLine,
                           result.speed);
            (void)snprintf(line2, sizeof(line2), "X:%.1f Y:%.1f Z:%.1f",
                           result.targetPosition3D.x, result.targetPosition3D.y,
                           result.targetPosition3D.z);
        }

        const size_t max_chars = std::max(strlen(line1), strlen(line2));
        const int text_scale = max_chars * 12U <= (size_t)frame->width ? 2 : 1;
        const int line_step = text_scale == 2 ? 18 : 10;
        const int block_height = line2[0] != '\0' ? line_step * 2 : line_step;
        int y = ai.bottomRightY + 4;
        if (y + block_height >= frame->height)
            y = ai.topLeftY - block_height - 4;
        y = clamp_int(y, 0, std::max(0, frame->height - block_height - 1));

        yolov8_draw_text(frame, x, y, line1, 50, 128, 50, text_scale, text_scale);
        if (line2[0] != '\0')
            yolov8_draw_text(frame, x, y + line_step, line2,
                             50, 128, 50, text_scale, text_scale);
    }
}

// 从共享的 YOLO 检测结果中生成业务层可用的 AIInformation 列表。
// 这里的关键点是：
// 1) 读取时使用 g_yolov8_rect_mutex 保护全局检测结果，避免主线程和推理线程读写冲突；
// 2) 对坐标做 clamp，确保检测框不会越界；
// 3) 过滤无效框（例如宽或高 <=0 的非法框）；
// 4) 将 SDK 原始检测结构转换成业务统一的 AIInformation，后续报警/抓拍/融合都依赖它。
/**
 * @brief 从共享的 YOLO 检测结果中生成业务层可用的 AIInformation 列表。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param ai_list AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 * @param detection_generation 推理结果的递增代次，用于避免重复计算同一结果。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool build_ai_information(const AVFrame *frame, std::vector<AIInformation> *ai_list,
                                 uint64_t *detection_generation)
{
    // 在检测结果锁内复制最新矩形与类别元数据，并按帧尺寸转换为 SDK 的 AIInformation；
    // 返回结果代次用于抑制同一次推理的重复命中。
    if (!frame || !ai_list || !detection_generation || frame->width <= 0 || frame->height <= 0)
        return false;

    ot_sample_svp_rect_info rect_info;
    YoloV8DetectionMeta detection_meta[OT_SVP_RECT_NUM];
    pthread_mutex_lock(&g_yolov8_rect_mutex);
    rect_info = g_yolov8_ctx.rect_info;
    memcpy(detection_meta, g_yolov8_ctx.detection_meta, sizeof(detection_meta));
    *detection_generation = g_yolov8_ctx.detection_generation;
    pthread_mutex_unlock(&g_yolov8_rect_mutex);

    ai_list->clear();
    for (td_u16 i = 0; i < rect_info.num && i < OT_SVP_RECT_NUM; ++i)
    {
        AIInformation ai = {};
        ai.topLeftX = clamp_int(rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_LEFT_TOP].x,
                                0, frame->width - 1);
        ai.topLeftY = clamp_int(rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_LEFT_TOP].y,
                                0, frame->height - 1);
        ai.bottomRightX = clamp_int(rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_RIGHT_BOTTOM].x,
                                    0, frame->width - 1);
        ai.bottomRightY = clamp_int(rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_RIGHT_BOTTOM].y,
                                    0, frame->height - 1);
        if (ai.bottomRightX <= ai.topLeftX || ai.bottomRightY <= ai.topLeftY)
            continue;

        ai.labelType = (int)detection_meta[i].class_id;
        ai.confidence = detection_meta[i].score_valid ? detection_meta[i].score : 0.0f;
        ai.osdName = yolov8_get_class_label(ai.labelType);
        ai.osdShowConfidence = true;
        ai.osdShowName = true;
        ai.osdShowDistanceToChannel = false;
        ai.osdShowDistanceToLine = false;
        ai.deleteIllegalAI = false;
        ai.forceShowDistance = false;
        ai_list->push_back(ai);
    }
    return true;
}

/**
 * @brief 把图像坐标映射到 A7H 使用的 0~255 坐标范围。
 * @param coordinate 图像坐标，单位为像素。
 * @param dimension 对应图像维度，用于映射到 0~255。
 * @return 映射到 0~255 的坐标；维度无效时为 0。
 */
static uint8_t scale_ai_alarm_coordinate(int coordinate, int dimension)
{
    if (dimension <= 0)
        return 0;
    coordinate = clamp_int(coordinate, 0, dimension - 1);
    return (uint8_t)((coordinate * 255) / dimension);
}

// 把 AI 检测框转换成上报给主站的统一告警目标结构。
// 这里会做两件事：
// 1) 将图像坐标归一化到 0~255 区间，方便主站/协议栈直接传输；
// 2) 将检测置信度压缩成 0~100 的整数形式，减少带宽占用并便于采集端排版。
// 由于主站可能有自己的告警类型编码表，当前先简单使用 YOLO 分类 ID 作为 target.type，
// 后续可在此处自行映射为设备专用的告警类型编码。
/**
 * @brief 把 AI 检测框转换成上报给主站的统一告警目标结构。
 * @param ai_list AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param targets AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 */
static void build_ai_alarm_targets(const std::vector<AIInformation> &ai_list,
                                   const AVFrame *frame,
                                   std::vector<MessageHandler::AiAlarmTarget> *targets)
{
    if (!frame || !targets)
        return;

    targets->clear();
    targets->reserve(std::min<size_t>(ai_list.size(), 255));
    for (size_t i = 0; i < ai_list.size() && i < 255; ++i)
    {
        const AIInformation &ai = ai_list[i];
        MessageHandler::AiAlarmTarget target = {};
        // 告警类型暂使用 YOLO 类别编号；主站有专用编码表时可在此处替换映射。
        target.type = (uint8_t)clamp_int(ai.labelType, 0, 255);
        const float confidence = ai.confidence < 0.01f ? 0.01f :
                                 (ai.confidence > 1.0f ? 1.0f : ai.confidence);
        target.confidence = (uint8_t)(confidence * 100.0f + 0.5f);
        target.left = scale_ai_alarm_coordinate(ai.topLeftX, frame->width);
        target.top = scale_ai_alarm_coordinate(ai.topLeftY, frame->height);
        target.right = scale_ai_alarm_coordinate(ai.bottomRightX, frame->width);
        target.bottom = scale_ai_alarm_coordinate(ai.bottomRightY, frame->height);
        targets->push_back(target);
    }
}

/**
 * @brief 返回检测确认、告警冷却和抓拍调度使用的单调时钟毫秒值。
 * @return 用于当前超时或调度流程的毫秒时间值。
 */
static uint64_t ai_capture_monotonic_ms()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 只按实际完成的 YOLO 结果统计，避免视频帧复用缓存结果时重复计数。
// 设计思路：
// 1) 每个检测生成版本（detection_generation）对应一段连续推理结果；
// 2) 仅在新 generation 到来时才推进确认窗口，避免重复使用上一段视频的旧样本；
// 3) 使用滑动窗口统计在 AI_ALARM_CONFIRM_WINDOW_MS 内的命中率，最终以 3/5 作为报警确认阈值。
// 这样可以避免因编码器重启、解码器复用帧缓冲区、重推流等场景导致历史结果被误判为当前报警。
/**
 * @brief 只按实际完成的 YOLO 结果统计，避免视频帧复用缓存结果时重复计数。
 * @param detection_generation 推理结果的递增代次，用于避免重复计算同一结果。
 * @param detected 检测类别、矩形元数据、推理结果代次或命中标志。
 * @param current_ms 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool update_ai_alarm_confirmation(uint64_t detection_generation, bool detected,
                                         uint64_t current_ms)
{
    // 确认窗口内的检测结果缓存，存储每次结果对应的时间戳和是否检测到目标。
    // 样本格式：<时间戳, 是否命中目标>，例如 <123456, true> 表示在该时刻检测到了目标。
    static std::deque<std::pair<uint64_t, bool>> samples;
    // 记录上一次已处理的检测生成序号，确保同一批推理结果不会重复计数。
    static uint64_t last_generation = 0;

    // detection_generation == 0 表示当前帧无有效 YOLO 输出，直接忽略，不参与报警确认。
    if (detection_generation == 0)
        return false;

    // 如果新的 generation 小于上次记录，说明发生了推流重启、解码上下文重置或检测器重建。
    // 此时应丢弃旧的确认窗口，防止上一段视频的检测样本污染当前告警判定。
    if (detection_generation < last_generation)
        samples.clear();

    // 同一 generation 只允许采样一次，避免同一批推理结果在主循环中重复执行确认逻辑。
    // 若当前 generation 与 last_generation 相同，说明本次调用属于同一批检测结果的再次刷新，
    // 仅需清理超出窗口的旧样本并直接返回 false，等待真正的新 generation 到来。
    if (detection_generation == last_generation)
    {
        while (!samples.empty() && current_ms >= samples.front().first &&
               current_ms - samples.front().first >= AI_ALARM_CONFIRM_WINDOW_MS)
        {
            samples.pop_front();
        }
        return false;
    }

    // 进入新一轮检测周期后，更新 generation，并把当前结果写入缓存。
    last_generation = detection_generation;
    samples.emplace_back(current_ms, detected);

    // 维护滑动窗口：删除窗口外的历史结果，保证后续命中率统计只覆盖最近 AI_ALARM_CONFIRM_WINDOW_MS 毫秒。
    while (!samples.empty() && current_ms >= samples.front().first &&
           current_ms - samples.front().first >= AI_ALARM_CONFIRM_WINDOW_MS)
    {
        samples.pop_front();
    }

    // 计算确认窗口内的命中率：
    // - samples.size() 表示当前窗口内总共出现了多少次有效检测样本；
    // - detection_count 表示命中目标的样本数；
    // - 该逻辑要求窗口内至少有 AI_ALARM_CONFIRM_MIN_RESULTS 个样本，且 命中数/总数 > 3/5。
    // 也就是只在高稳定度的目标持续检测中才判定为有效报警，减少误报和抖动带来的重复触发。
    size_t detection_count = 0;
    for (const auto &sample : samples)
    {
        // 统计确认窗口内的检测命中次数。
        if (sample.second)
            ++detection_count;
    }
    return samples.size() >= AI_ALARM_CONFIRM_MIN_RESULTS &&
           detection_count * AI_ALARM_CONFIRM_RATIO_DEN >
               samples.size() * AI_ALARM_CONFIRM_RATIO_NUM;
}

// ================== AI 检测抓拍处理 ====================
// 该函数是整个设备 AI 报警业务的核心状态机：
// 1) 读取当前帧的 YOLO 检测框；
// 2) 按时间窗口统计检测命中率，避免误触发；
// 3) 达到确认条件后触发报警灯、音频播报和图片抓拍；
// 4) 连续无检测一段时间后释放冷却锁，避免“报警后持续处于抓拍被锁死状态”
// 这类状态机的稳定性依赖于时间窗口和冷却阈值配置，后续如果要扩展更多目标类型，建议抽出独立的类来管理。
/*
 * @brief 根据 AI 检测结果触发抓拍、告警或相关业务处理。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param msg_handler 共享协议处理器，供查询状态、告警上报或照片上传使用。
 */
void handle_ai_detection_capture(AVFrame *frame, MessageHandler &msg_handler)
{
    static bool capture_locked = false;
    static bool audio_alarm_locked = false;
    static bool alarm_light_on = false;
    static uint64_t no_detection_since_ms = 0;
    static uint64_t audio_no_detection_since_ms = 0;
    static uint64_t alarm_light_no_detection_since_ms = 0;
    const uint64_t audio_clear_interval_ms = AudioAlarm::instance().target_clear_interval_ms();
    g_fusion_overlay_drawn_on_current_frame = false;
    const uint64_t current_ms = ai_capture_monotonic_ms();
    std::vector<AIInformation> ai_list;
    uint64_t detection_generation = 0;
    if (!build_ai_information(frame, &ai_list, &detection_generation))
        return;
    const bool alarm_confirmed = update_ai_alarm_confirmation(
        detection_generation, !ai_list.empty(), current_ms);

    if (ai_list.empty())
    {
        clear_fusion_overlay_results();
        // 仅在无检测时才考虑关闭报警灯，避免检测抖动导致闪烁。
        if (alarm_light_on)
        {
            if (alarm_light_no_detection_since_ms == 0)
            {
                alarm_light_no_detection_since_ms = current_ms;
            }
            // 报警时间超过冷却时间后关闭报警灯和音频供电。
            else if (current_ms - alarm_light_no_detection_since_ms >=
                     AI_CAPTURE_COOLDOWN_NO_DETECTION_MS)
            {
                set_alarm_light(false);
                set_audio_power(false);
                alarm_light_on = false;
                alarm_light_no_detection_since_ms = 0;
                fprintf(stderr, "[alarm-light] turned off after %llu ms without detections\n",
                        (unsigned long long)AI_CAPTURE_COOLDOWN_NO_DETECTION_MS);
            }
        }
        if (capture_locked)
        {
            if (no_detection_since_ms == 0)
                no_detection_since_ms = current_ms;
            else if (current_ms - no_detection_since_ms >=
                     AI_CAPTURE_COOLDOWN_NO_DETECTION_MS)
            {
                capture_locked = false;
                no_detection_since_ms = 0;
                fprintf(stderr, "[ai-capture] unlocked after %llu ms without detections\n",
                        (unsigned long long)AI_CAPTURE_COOLDOWN_NO_DETECTION_MS);
            }
        }
        if (audio_alarm_locked)
        {
            if (audio_no_detection_since_ms == 0)
                audio_no_detection_since_ms = current_ms;
            else if (current_ms - audio_no_detection_since_ms >= audio_clear_interval_ms)
            {
                audio_alarm_locked = false;
                audio_no_detection_since_ms = 0;
            }
        }
        return;
    }

    no_detection_since_ms = 0;
    audio_no_detection_since_ms = 0;
    alarm_light_no_detection_since_ms = 0;
    // 目标尚未满足 1 秒内独立推理结果命中率大于 3/5 时，不触发报警动作。
    if (!alarm_confirmed)
        return;
    // 报警期间打开低有效报警灯 GPIO72；仅在报警状态变化时写 GPIO，避免检测抖动导致闪烁。
    if (!alarm_light_on)
    {
        if (set_alarm_light(true))
            alarm_light_on = true;
    }
    set_audio_power(true);
    if (!audio_alarm_locked)
    {
        // 目标确认后异步播报；连续检测到同一目标时只触发一次。
        audio_alarm_locked = AudioAlarm::instance().trigger();
    }
    if (capture_locked || g_photo_trigger_upload ||
        !msg_handler.is_photo_transfer_idle())
    {
        return;
    }

    char ppm_name[96];
    (void)snprintf(ppm_name, sizeof(ppm_name), "%s_input.ppm", AI_CAPTURE_PPM_PREFIX);
    std::string input_ppm;
    const bool ppm_ready = PhotoManager::instance().save_frame_to_ppm(frame, ppm_name, &input_ppm);
    if (!ppm_ready)
    {
        fprintf(stderr, "[ai-capture] PPM export failed; uploading JPEG without radar overlay\n");
        clear_fusion_overlay_results();
    }

    if (ppm_ready)
    {
        char result_name[96];
        (void)snprintf(result_name, sizeof(result_name), "%s_result.ppm", AI_CAPTURE_PPM_PREFIX);
        const std::string result_ppm = PhotoManager::instance().get_storage_path() + "/" + result_name;
        RadarAndAIMergeResult fusion_result = {};
        const bool fusion_ok = nanoradar_fusion_merge(ai_list, input_ppm, result_ppm,
                                                       &fusion_result);
        if (fusion_ok)
        {
            set_fusion_overlay_results(fusion_result);
            const bool ppm_applied = apply_fusion_ppm_to_frame(result_ppm, frame);
            if (!ppm_applied)
                draw_fusion_overlay_results(frame);
            g_fusion_overlay_drawn_on_current_frame = true;
            fprintf(stderr, "[ai-capture] radar overlay %s to JPEG (%zu targets)\n",
                    ppm_applied ? "copied from SDK PPM" : "drawn from fusion result",
                    fusion_result.resultList.size());
        }
        else
        {
            clear_fusion_overlay_results();
            fprintf(stderr, "[ai-capture] radar fusion unavailable; JPEG uses AI overlay only\n");
        }
    }
    PhotoItem item = {};
    if (PhotoManager::instance().capture_item(frame, item, true) != 0)
    {
        fprintf(stderr, "[ai-capture] JPEG capture failed\n");
        return;
    }

    // JPEG 已经生成即视为完成一次抓拍；后续上传失败也不能绕过冷却限制。
    capture_locked = true;

    const uint8_t channel = msg_handler.get_photo_channel();
    const uint8_t preset = msg_handler.get_photo_preset();
    const bool transfer_started = msg_handler.start_photo_transfer(item.data, item.size,
                                                                    channel, preset,
                                                                    item.timestamp_ms);
    free(item.data);
    if (transfer_started)
    {
        std::vector<MessageHandler::AiAlarmTarget> alarm_targets;
        build_ai_alarm_targets(ai_list, frame, &alarm_targets);
        (void)msg_handler.report_ai_alarm(channel, preset, alarm_targets, item.local_path);
        fprintf(stderr, "[ai-capture] captured/uploaded JPEG, channel=%u preset=%u\n",
                channel, preset);
    }
    else
    {
        fprintf(stderr, "[ai-capture] upload busy or rejected; capture remains locked for cooldown\n");
    }
}

// ==================== 视频管线平台适配层 ====================
// 这些函数是为通用的视频管线抽象层提供设备/SDK 适配实现，目的是让上层无需关心底层具体细节。
// 在这个项目里，底层是海思/FFmpeg/YOLO 相关组件，故这里负责：
// 1) 编码器初始化与释放；
// 2) 推理上下文配置；
// 3) 本地 RTSP 和 RTP 发送；
// 4) ACL 设备绑定与重置；
// 这样上层 video_pipeline.cpp 可以保持统一接口，不被平台细节污染。

/*
 * @brief 初始化 VENC 所需的 VB/SYS 系统资源，并计算编码帧的 stride 和 buffer 大小。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param hw_decoder 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param type 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @return 返回 yolov8_init_venc_system(width, height, hw_decoder, type)。
 */
td_s32 video_pipeline_platform_init_venc_system(td_u32 width, td_u32 height,
                                                int hw_decoder, ot_payload_type type)
{
    return yolov8_init_venc_system(width, height, hw_decoder, type);
}

/*
 * @brief 返回平台适配层创建的 VENC 专用 VB pool，供 VPSS 用户通道复用。
 * @return 返回 g_yolov8_ctx.venc_vb_pool。
 */
ot_vb_pool video_pipeline_platform_get_venc_vb_pool()
{
    return g_yolov8_ctx.venc_vb_pool;
}

/*
 * @brief 初始化 YOLO 推理运行环境、模型任务和输入输出资源。
 * @return 返回 yolov8_infer_init()。
 */
int video_pipeline_platform_infer_init()
{
    return yolov8_infer_init();
}

/*
 * @brief 释放平台适配层持有的 YOLO 推理资源。
 */
void video_pipeline_platform_infer_deinit()
{
    yolov8_infer_deinit();
}

/*
 * @brief 获取当前编码帧率控制值，供 VENC GOP、码率和输出节奏使用。
 * @return 返回 yolov8_get_rc_fps()。
 */
td_u32 video_pipeline_platform_get_rc_fps()
{
    return yolov8_get_rc_fps();
}

/*
 * @brief 设置当前源视频的宽高和帧率，供编码与推理模块读取。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param fps 视频帧率，以有理数表示。
 */
void video_pipeline_platform_set_source(int width, int height, AVRational fps)
{
    g_yolov8_ctx.src_width = width;
    g_yolov8_ctx.src_height = height;
    g_yolov8_ctx.fps = fps;
}

/*
 * @brief 返回当前保存的源视频帧率。
 * @return 返回 g_yolov8_ctx.fps。
 */
AVRational video_pipeline_platform_get_source_fps()
{
    return g_yolov8_ctx.fps;
}

/*
 * @brief 查询平台编码器是否已经打开并可使用。
 * @return 条件表达式 g_yolov8_ctx.enc_ready != 0 的布尔结果。
 */
bool video_pipeline_platform_encoder_ready()
{
    return g_yolov8_ctx.enc_ready != 0;
}

/*
 * @brief 释放平台编码器、VENC 通道、VB pool 及相关日志资源。
 */
void video_pipeline_platform_free_encoder()
{
    yolov8_free_encoder();
}

/*
 * @brief 根据输入编码类型和帧率打开平台编码器。
 * @param codec_id 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @param fps 视频帧率，以有理数表示。
 * @return 返回 yolov8_open_encoder(codec_id, fps)。
 */
int video_pipeline_platform_open_encoder(enum AVCodecID codec_id, AVRational fps)
{
    return yolov8_open_encoder(codec_id, fps);
}

/*
 * @brief 更新平台层的 VENC 就绪状态，供本地推流和业务层判断编码链路是否可用。
 * @param ready 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_pipeline_platform_set_venc_ready(bool ready)
{
    video_rtp_set_venc_ready(ready);
}

/*
 * @brief 让本地 RTSP session 使用与 VENC 相同的编码格式。
 * @param h264 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_pipeline_platform_set_venc_codec(bool h264)
{
    // 同步更新 RTP 与本地 RTSP 使用的编码类型，并在参数集锁保护下处理对应缓存，避免 H.264/H.265 状态混用。
    video_rtp_set_codec(h264);
    std::lock_guard<std::mutex> lock(g_local_rtsp_mutex);
    if (g_local_rtsp_disabled_by_master.load() ||
        !g_local_rtsp_server_started.load() || g_local_rtsp_streaming.load())
        return;
    if (rtsp_session_create(0, h264 ? 0 : 1)) {
        g_local_rtsp_streaming.store(true);
        fprintf(stderr, "[rtsp] local session created for %s\n", h264 ? "H.264" : "H.265");
    } else {
        fprintf(stderr, "[rtsp] local %s session creation failed\n", h264 ? "H.264" : "H.265");
    }
}

// 将编码后的本地视频帧推送到 RTSP 服务器。这里使用互斥锁保护启动/停止状态，
// 确保本地 RTSP 在重启/关闭时不出现线程间推送残留导致的脏数据或崩溃。
/*
 * @brief 将一个完整 H264/H265 访问单元推送到本地 RTSP 客户端。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_key 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool video_pipeline_platform_push_local_rtsp(const uint8_t *data, size_t len,
                                              bool is_key)
{
    if (!data || len == 0 || g_local_rtsp_disabled_by_master.load() ||
        !g_local_rtsp_streaming.load())
        return true;
    std::lock_guard<std::mutex> lock(g_local_rtsp_mutex);
    if (!g_local_rtsp_streaming.load())
        return true;
    return rtsp_session_push_frame(0, const_cast<uint8_t *>(data), len, is_key) != 0;
}

// 向 RTP 发送链路推送编码后数据，通常用于远端视频传输或主站接收。
/*
 * @brief 将一个完整访问单元送入 RTP/UDP 发送链路。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_idr 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param timestamp90k RTP 时间戳，单位为 1/90000 秒。
 */
void video_pipeline_platform_push_rtp(const uint8_t *data, size_t len, bool is_idr,
                                     uint32_t timestamp90k)
{
    if (data && len > 0 && video_rtp_is_active())
        video_rtp_push_access_unit(data, len, is_idr, timestamp90k);
}

/*
 * @brief 查询当前是否启用了 YOLO 推理功能。
 * @return 条件表达式 g_yolov8_ctx.enabled != 0 的布尔结果。
 */
bool video_pipeline_platform_inference_enabled()
{
    return g_yolov8_ctx.enabled != 0;
}

/*
 * @brief 使用当前推理模型处理一帧图像，返回 0 表示推理成功。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 返回 yolov8_run_inference_real(frame) == TD_SUCCESS ? 0 : -1。
 */
int video_pipeline_platform_run_inference(const AVFrame *frame)
{
    return yolov8_run_inference_real(frame) == TD_SUCCESS ? 0 : -1;
}

/*
 * @brief 对推理输出进行后处理，并把检测框、标签等结果绘制到图像上。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void video_pipeline_platform_postprocess_and_draw(AVFrame *frame)
{
    yolov8_postprocess_and_draw(frame);
}

/*
 * @brief 记录一次推理耗时，用于运行时性能统计。
 * @param elapsed_ms 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
 */
void video_pipeline_platform_record_inference(uint64_t elapsed_ms)
{
    ++g_yolov8_ctx.total_frames;
    g_yolov8_ctx.total_ms += elapsed_ms;
}

// ACL 设备绑定：用于指定异构加速设备编号，避免同一个进程中多设备混用造成资源竞争。
/*
 * @brief 为当前线程设置 NPU/ACL 设备上下文。
 * @return 返回 svp_acl_rt_set_device(0) == SVP_ACL_SUCCESS ? 0 : -1。
 */
int video_pipeline_platform_set_acl_device()
{
    return svp_acl_rt_set_device(0) == SVP_ACL_SUCCESS ? 0 : -1;
}

// ACL 设备复位：在重启或异常退出前清理设备状态，避免残留上下文影响后续初始化。
/*
 * @brief 清理当前线程使用的 NPU/ACL 设备上下文。
 * @return 返回 svp_acl_rt_reset_device(0) == SVP_ACL_SUCCESS ? 0 : -1。
 */
int video_pipeline_platform_reset_acl_device()
{
    return svp_acl_rt_reset_device(0) == SVP_ACL_SUCCESS ? 0 : -1;
}

// ==================== 信号处理 ====================
// 在 Linux 里，SIGINT/SIGTERM 常用于应用退出信号。
// 这里将退出标志置为 0，而不是直接在信号回调中执行复杂清理，主要是为了避免在异步信号上下文里
// 调用非异步安全函数，导致线程安全问题或资源释放异常。
// 这种设计的好处是：主循环和后台线程可统一依据 g_running 退出，清理逻辑集中在 main() 末尾。
/**
 * @brief 在 Linux 里，SIGINT/SIGTERM 常用于应用退出信号。
 * @param sig 操作系统信号编号。
 */
static void sig_handler(int sig)
{
    if (sig == SIGINT || sig == SIGTERM)
    {
        g_running = 0;
    }
}

// ==================== 主程序 ====================
// 启动顺序约定：
// 1) 先完成系统稳定等待和硬件/SDK 初始化；
// 2) 读取 ONVIF / RTSP / WiFi / 4G 等网络服务配置；
// 3) 启动 UDP 协议栈与消息处理器；
// 4) 在 WiFi 就绪后启动本地 RTSP 服务；
// 5) 最后进入视频管线主循环，持续解码、AI 推理与抓拍/上传。
// 这种顺序是为了避免网络切换和设备启动时序造成线程竞争，但如果后续增加更多设备类型，
// 可进一步拆分为独立的初始化阶段和依赖注入容器，以减少耦合。
/**
 * @brief 初始化终端服务并运行视频与业务主循环，退出时按依赖顺序清理。
 * @param argc 命令行参数数量、参数数组或程序名称，类型以声明为准。
 * @param argv 命令行参数数量、参数数组或程序名称，类型以声明为准。
 * @return 0 表示正常退出或帮助请求；1 表示启动或视频处理失败。
 */
int main(int argc, char **argv)
{
    char rtsp_url[MAX_URL];

    (void)argc;
    (void)argv;

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    // 在网络和业务模块启动前，先等待系统稳定；这是为了避免设备刚上电时外设、串口、网络接口尚未完全就绪，
    // 导致 WiFi/4G/RTSP/UDP/AI 推理线程在启动时出现异常状态或链路抖动。
    fprintf(stderr, "[main] wait %u seconds for system stabilization before network startup\n",
            SYSTEM_STARTUP_SETTLE_SEC);
    std::this_thread::sleep_for(std::chrono::seconds(SYSTEM_STARTUP_SETTLE_SEC));
    if (!g_running)
        return 0;

    // 启动音频告警模块；如果没有有效音频文件，则仅打印提示，不阻止整个设备继续运行。
    if (!AudioAlarm::instance().start())
        fprintf(stderr, "[audio-alarm] disabled; no valid alarm audio file is available\n");

    // 初始化雷达 SDK 并验证可用性；雷达仅用于 AI 抓拍融合，
    // 不可用时降级为纯 AI 抓拍，不阻断视频/ONVIF/UDP 主流程。
    if (!initialize_nanoradar_sdk())
        fprintf(stderr, "[main] warning: failed to load Nanoradar SDK configuration; "
                        "radar fusion disabled, continuing without radar\n");
    else if (!verify_nanoradar_sdk())
        fprintf(stderr, "[main] warning: Nanoradar SDK is unavailable; "
                        "radar fusion disabled, continuing without radar\n");

    // 在进程初始化阶段就启动雷达接收，以便持续缓存雷达数据；即使当前没有 AI 报警触发，
    // 也可以在后续事件发生时直接进行融合分析，减少“刚触发时报文还没收齐”的时序问题。
    if (!nanoradar_fusion_start())
        fprintf(stderr, "[main] Nanoradar radar reception could not be started\n");

    WifiManager &wifi = WifiManager::instance();
    wifi.setCallbacks(has_established_ssh_connection,
                      has_established_web_connection,
                      stop_local_rtsp_stream);
    wifi.setRunningCallback([]() { return g_running != 0; });
    CellularManager &cellular = CellularManager::instance();
    cellular.setRunningCallback([]() { return g_running != 0; });

    // 启动 WiFi 监控线程，确保网络接口完成初始化后再继续业务流程；
    // 这里设置了最大重试次数，以防止 WiFi 在开机阶段被反复重启导致设备无法进入稳定状态。
    fprintf(stderr, "[main] starting WiFi monitor thread (up to %u background startup attempts)\n",
            WifiManager::maxStartAttempts());
    fprintf(stderr, "[wifi] close policy: idle timeout only\n");
    wifi.startMonitor();

    // 先加载 RTSP 认证配置，再执行 ONVIF 初始化；确保后续发现/拉流使用的是已确认的用户名和密码。
    if (load_rtsp_auth_config() != 0)
    {
        wifi.stopMonitor();
        return 1;
    }

    if (!OnvifManager::getInstance().init(g_user, g_pass))
    {
        fprintf(stderr, "ONVIF initialization failed\n");
        wifi.stopMonitor();
        return 1;
    }
    if (!OnvifManager::getInstance().getRtspUrl(rtsp_url, sizeof(rtsp_url)))
    {
        fprintf(stderr, "Failed to get RTSP URL from ONVIF\n");
        wifi.stopMonitor();
        return 1;
    }
    fprintf(stderr, "[main] ONVIF RTSP URL: %s\n", rtsp_url);

    const bool wifi_ready_for_services = wifi.waitStartupResult();
    if (!wifi_ready_for_services)
        fprintf(stderr, "[main] WiFi unavailable; WiFi-dependent services will be disabled\n");

    // WiFi 成功获取地址，或三次启动重试结束后，才开始启动 4G ECM。
    // 这样开机阶段不会同时枚举 WiFi 与 4G USB 网络设备，避免出现重复拨号、抓取到多个网卡接口、
    // 或在网络切换过程中出现局部通信异常。
    const bool cellular_ready = cellular.start();
    if (!cellular_ready)
        fprintf(stderr, "[main] 4G is unavailable; continue without cellular UDP connectivity\n");

    // UDP 通信初始化：通过配置文件创建 UDP 监听和通信链路，随后给主站/设备端提供统一的消息通道。
    UdpComm &udp = UdpComm::getInstance();
    bool udp_ready = false;
    if (udp.initFromConfig(20010,
                           UDP_ONLINE_CONFIG_FILE,
                           "115.175.224.139",
                           20010,
                           cellular.interfaceName().empty() ? std::string("eth1") :
                                                               cellular.interfaceName(),
                           "DXCSQ1"))
    {
        udp_ready = true;
        g_platform_iface_name = udp.getInterfaceName();
        if (g_platform_iface_name.empty())
            g_platform_iface_name = cellular.interfaceName().empty() ?
                                        std::string("eth1") : cellular.interfaceName();
        video_rtp_set_interface_name(g_platform_iface_name.c_str());
        fprintf(stderr, "[UdpComm] initialized via config on %s\n",
                g_platform_iface_name.c_str());
    }
    else
    {
        fprintf(stderr, "[UdpComm] init failed\n");
    }

    // 初始化业务处理器；这里把 video pipeline 和 message_handler 绑定起来，
    // 让视频编码、AI 报警、主站命令和照片上传形成一个一致的业务闭环。
    MessageHandler msg_handler(udp);
    VideoPipelineHooks video_hooks;
    video_hooks.should_run = []() { return g_running != 0; };
    video_hooks.get_photo_interval_ms = []() { return g_photo_interval_ms; };
    video_hooks.get_last_photo_time_ms = []() { return g_last_photo_time_ms; };
    video_hooks.set_last_photo_time_ms = [](uint64_t timestamp_ms) {
        g_last_photo_time_ms = timestamp_ms;
    };
    video_hooks.get_photo_request = []() {
        VideoPhotoRequest request;
        request.pending = g_photo_trigger_upload != 0;
        request.channel = (uint8_t)g_photo_upload_channel;
        request.preset = (uint8_t)g_photo_upload_preset;
        return request;
    };
    video_hooks.clear_photo_request = []() { g_photo_trigger_upload = 0; };
    video_hooks.fusion_overlay_drawn_on_current_frame = []() {
        return g_fusion_overlay_drawn_on_current_frame;
    };
    VideoPipeline video_pipeline(msg_handler, video_hooks);
    msg_handler.setVideoTransportHandlers(
        [&video_pipeline](bool tcp_mode, uint32_t dest_ip, uint16_t dest_port, uint32_t ssrc) {
            // 先禁止后续启动/建 session，再与当前帧推送同步停止本地服务。
            // 仅关闭对外预览，不停止摄像机输入和解码/AI/VENC 主链路。
            const bool first_request = !g_local_rtsp_disabled_by_master.exchange(true);
            stop_local_rtsp_stream("master video request (89H)");
            if (first_request)
                fprintf(stderr, "[rtsp] local service disabled by master video request; restart process to enable\n");
            return video_pipeline.configureRtp(tcp_mode, dest_ip, dest_port, ssrc);
        },
        [&video_pipeline]() { video_pipeline.stopRtp(); });
    msg_handler.init();
    // 注册文件接收回调，处理远程上传的照片，避免业务与文件存储逻辑耦合在一起。
    msg_handler.setFileReceivedHandler(FileProcessor::handleReceivedFile);
    // 4G ECM 启动流程结束后再访问 AT 串口，避免与切换命令竞争，减少串口状态异常时的隐性故障。
    (void)msg_handler.startSignalMonitor(CellularManager::atDevicePath());
    if (!msg_handler.startVoltageMonitor("/dev/i2c-7", 0x48))
        fprintf(stderr, "[main] ADS1115 voltage monitor failed to start\n");

    // 先完成所有控制字回调注册，再启动接收线程，最后发送握手包。
    // 这样可以保证 UDP 监听、协议处理和业务回调在同一初始化阶段内处于一致状态。
    if (udp_ready)
    {
        if (!udp.startListen())
        {
            fprintf(stderr, "[UdpComm] failed to start listen thread\n");
            udp_ready = false;
        }
        else
        {
            fprintf(stderr, "[UdpComm] UDP started with listen and dispatch threads\n");
            msg_handler.startProtocol();
        }
    }

    // 云台控制本地通道：只监听本机 Unix domain socket（默认 /tmp/dxzh_qnq_ptz.sock），
    // 由网页 CGI（ptz.sh）转发指令，不占用网络端口。启动失败只影响网页云台操作，
    // 不影响视频链路、ONVIF 与主站通信，因此这里只告警不退出。
    if (!PtzControl::getInstance().start())
        fprintf(stderr, "[ptz] control socket unavailable; web PTZ commands will be rejected\n");

    fprintf(stderr, "[info] dxzh_qnq build=%s\n", TOOL_BUILD_TAG);

    // 启动 RTSP 服务器：
    // - decode_only == 0 且 WiFi 可用时，允许本地 RTSP 服务与本地预览输出；
    // - decode_only == 1 时，仅保留解码流处理能力，不启动本地 RTSP 服务器；
    // - WiFi 不可用时，跳过本地 RTSP，避免因网络异常导致推流线程死锁或大量丢包。
    const char *decode_only_env = getenv("ONVIF_RELAY_DECODE_ONLY");
    int decode_only = (decode_only_env && strcmp(decode_only_env, "1") == 0) ? 1 : 0;
    bool local_rtsp_started = false;
    if (!decode_only && wifi_ready_for_services)
    {
        // UDP 已经启动，主站可能在开机阶段先发 89H；与 stop/push 使用同一把锁。
        std::lock_guard<std::mutex> lock(g_local_rtsp_mutex);
        if (g_local_rtsp_disabled_by_master.load())
        {
            fprintf(stderr, "[rtsp] skip startup: master video already requested\n");
        }
        else if (!rtsp_server_start("0.0.0.0", 554))
        {
            fprintf(stderr, "Failed to start RTSP server\n");
        }
        else
        {
            g_local_rtsp_server_started.store(true);
            local_rtsp_started = true;
            printf("RTSP server started on port 554\n");
            printf("RTSP server ready; session follows encoder codec\n");
        }
    }
    else if (!decode_only)
    {
        fprintf(stderr, "[rtsp] WiFi startup failed; skip local RTSP server and streaming\n");
    }
    else
    {
        fprintf(stderr, "[relay] pure decode mode: local RTSP server bypassed\n");
    }

    // 初始化拍照管理：优先使用 /data/onvif_photos，失败时回退到 ./photos。
    // 这里的设计是为了在设备上电后尽量使用大容量存储，避免照片写入到小容量分区导致异常。
    if (!PhotoManager::instance().set_storage_path("/data/onvif_photos", 100))
    {
        fprintf(stderr, "[PhotoManager] Failed to set primary storage, trying fallback ./photos\n");
        if (!PhotoManager::instance().set_storage_path("./photos", 100))
        {
            fprintf(stderr, "[PhotoManager] Fallback failed! Photos will not be saved.\n");
        }
        else
        {
            fprintf(stderr, "[PhotoManager] Using fallback directory ./photos\n");
        }
    }

    else
    {
        fprintf(stderr, "[PhotoManager] Storage initialized at /data/onvif_photos\n");
    }

    // 启动时明确关闭报警灯，避免上次异常退出留下低电平状态，导致设备开机后误报警。
    set_alarm_light(false);
    set_audio_power(false);

    // 加载 HZK16 字库，保证中文标签可以在视频 OSD 中正常绘制；
    // 若加载失败则仅保留英文或空白显示，避免程序直接退出。
    const char *hzk_path = "./HZK16";
    if (yolov8_load_hzk16(hzk_path) != 0)
    {
        fprintf(stderr, "Warning: HZK16 not loaded, Chinese labels will be blank!\n");
    }

    // 视频解码、AI 和业务处理始终运行；本地 RTSP 是否输出由
    // g_local_rtsp_streaming 独立控制，WiFi 失败或超时不会停止主处理链。
    // 这意味着即使本地预览被禁用，仍保留完整的 AI 对象检测和抓拍逻辑，保持设备功能稳定。
    const int relay_result = video_pipeline.run(rtsp_url);

    // 停止雷达融合采集，避免后台线程继续持有缓存或资源。
    nanoradar_fusion_stop();

    // 退出前强制关闭设备硬件动作，防止异常退出后仍处于报警态。
    set_alarm_light(false);
    set_audio_power(false);

    msg_handler.stopSignalMonitor();
    msg_handler.stopVoltageMonitor();

    // 清理顺序需要遵守“先停止本地服务，再停 RTP，再停 UDP，再停 WiFi/音频”，
    // 这样可减少协议栈和推流线程在析构时仍未完全退出导致的竞争。
    if (local_rtsp_started)
        stop_local_rtsp_stream("application shutdown");
    video_pipeline.stopRtp();
    msg_handler.stopProtocol();
    // 先停云台本地通道，避免 CGI 在退出过程中继续写入已释放的资源。
    PtzControl::getInstance().stop();
    UdpComm::getInstance().close();
    wifi.stopMonitor();
    AudioAlarm::instance().stop();
    return relay_result == 0 ? 0 : 1;
}
