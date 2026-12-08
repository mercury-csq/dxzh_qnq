/**
 * @file onvif_manager.h
 * @brief ONVIF 设备发现、认证、服务缓存及媒体地址解析。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_MANAGER_H
#define ONVIF_MANAGER_H

#include <stddef.h>
#include <stdint.h>

/** @brief 负责摄像机服务发现、缓存、认证和媒体地址解析的单例。 */
class OnvifManager
{
public:
    /** @brief 服务 URL 缓冲区容量，包含字符串终止符。 */
    static constexpr int MAX_URL = 512;
    /** @brief Profile 令牌缓冲区容量，包含字符串终止符。 */
    static constexpr int MAX_TOKEN = 256;
    /** @brief 设备 URL 未显式给出端口时使用的 HTTP 端口。 */
    static constexpr int DEFAULT_HTTP_PORT = 80;

    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static OnvifManager &getInstance();

    // init: 如果 rtsp_url 非空，则跳过 RTSP 获取，仅初始化 PTZ
    /**
     * @brief 初始化所属模块的默认状态、配置和依赖资源。
     * @param user 摄像机认证用户名或密码。
     * @param pass 摄像机认证用户名或密码。
     * @param rtsp_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @return 条件表达式 ensureContextLoaded() 的布尔结果。
     */
    bool init(const char *user = "admin", const char *pass = "dx123456", const char *rtsp_url = nullptr);
    /**
     * @brief 释放资源（目前无操作）
     * @note 当前为空实现；不会主动清空缓存文件或关闭摄像机。
     */
    void deinit();

    /**
     * @brief 获取 RTSP URL
     * @param out_url 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool getRtspUrl(char *out_url, size_t size) const;          ///< 获取 RTSP URL
    /**
     * @brief 获取 Profile Token
     * @param out_token 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool getProfileToken(char *out_token, size_t size) const;   ///< 获取 Profile Token

    // 工具函数
    /**
     * @brief 解析设备 URL，抽取 host / port / path，供后续 SOAP 调用和 RTSP 地址拼接使用。
     * @param url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param host IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
     * @param host_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @param port 端口号，或接收解析结果的输出指针。
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param path_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool parseUrl(const char *url, char *host, size_t host_len, int *port, char *path, size_t path_len);
    /**
     * @brief 生成 UUID，用于 ONVIF 多播探测消息的 MessageID 字段。
     * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param len 对应数据区的有效长度，单位为字节。
     */
    static void makeUuid(char *buf, size_t len);

private:
    /**
     * @brief 初始化 OnvifManager 的状态和资源句柄；实际资源申请由后续初始化接口完成。
     */
    OnvifManager();
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~OnvifManager();
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    OnvifManager(const OnvifManager &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    OnvifManager &operator=(const OnvifManager &) = delete;

    /** @brief 发现的设备服务地址。 */
    char device_url_[MAX_URL];
    /** @brief 解析得到的 PTZ SOAP 服务端点。 */
    char ptz_endpoint_[MAX_URL];
    /** @brief 已选定的媒体 Profile 令牌。 */
    char profile_token_[MAX_TOKEN];
    /** @brief 缓存的摄像机 RTSP 输入地址。 */
    char rtsp_url_[MAX_URL];
    /** @brief 摄像机认证用户名缓冲区。 */
    char user_[64];
    /** @brief 摄像机认证密码缓冲区。 */
    char pass_[64];
    /** @brief 设备、PTZ 和 Profile 上下文是否可用。 */
    bool context_loaded_;
    /** @brief 是否只初始化 PTZ 而跳过 RTSP 地址查询。 */
    bool ptz_only_;

    /**
     * @brief 从缓存文件恢复设备服务地址、PTZ 端点和 Profile 令牌。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool loadContextFromCache();
    /**
     * @brief 把当前设备、PTZ、Profile 和 RTSP 上下文写入缓存。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool saveContextToCache();
    /**
     * @brief 确保 ONVIF 设备上下文已加载；优先尝试从缓存读取，缓存未命中时再执行设备发现和 PTZ/RTSP 解析。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool ensureContextLoaded();

    // 静态工具函数
    // 发现设备、解析 PTZ 上下文、获取 RTSP URL
    /**
     * @brief 发现设备、解析 PTZ 上下文、获取 RTSP URL
     * @param xaddr 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param len 对应数据区的有效长度，单位为字节。
     * @return 0 表示找到可用设备服务地址；非 0 表示发现失败。
     */
    int discoverDeviceXaddr(char *xaddr, size_t len);
    // 解析 PTZ 上下文，获取 profile_token 和 ptz_endpoint
    /**
     * @brief 解析 PTZ 上下文，获取 profile_token 和 ptz_endpoint
     * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param profile_token ONVIF Profile 令牌或解析后的文本字段。
     * @param token_len profile_token 输出容量，单位为字节并包含终止符。
     * @param ptz_endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param endpoint_len ptz_endpoint 输出容量，单位为字节并包含终止符。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool resolvePtzContext(const char *device_url, char *profile_token, size_t token_len,
                           char *ptz_endpoint, size_t endpoint_len);
    // 获取 RTSP URL，若失败则尝试 Hikvision 兼容回退
    /**
     * @brief 请求设备 RTSP 地址，标准媒体服务失败时尝试 Hikvision 兼容路径。
     * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param rtsp 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param rtsp_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool getRtspUri(const char *device_url, char *rtsp, size_t rtsp_len);
    // Hikvision 兼容回退，构建 RTSP URL
    /**
     * @brief Hikvision 兼容回退，构建 RTSP URL
     * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param rtsp 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param rtsp_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
     */
    int buildHikvisionRtspFallback(const char *device_url, char *rtsp, size_t rtsp_len);

    static const char *CACHE_FILE;
};

#endif // ONVIF_MANAGER_H
