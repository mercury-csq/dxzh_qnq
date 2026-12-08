/**
 * @file onvif_manager.cpp
 * @brief ONVIF 设备发现、认证、服务缓存及媒体地址解析。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "onvif_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
#include <openssl/md5.h>

#include "soapH.h"
#include "wsseapi.h"

/** @brief ONVIF WS-Discovery IPv4 组播地址。 */
#define ONVIF_MCAST_ADDR "239.255.255.250"
/** @brief ONVIF WS-Discovery UDP 组播端口。 */
#define ONVIF_MCAST_PORT 3702
/** @brief ONVIF 发现响应接收超时，单位为秒。 */
#define ONVIF_RECV_TIMEOUT_SEC 8
/** @brief SOAP 请求的硬超时保护，单位为秒。 */
#define SOAP_CALL_HARD_TIMEOUT_SEC 6

/** @brief 服务 URL 缓冲区容量，包含字符串终止符。 */
static const int MAX_URL = OnvifManager::MAX_URL;
/** @brief Profile 令牌缓冲区容量，包含字符串终止符。 */
static const int MAX_TOKEN = OnvifManager::MAX_TOKEN;
/** @brief 设备 URL 未显式给出端口时使用的 HTTP 端口。 */
static const int DEFAULT_HTTP_PORT = OnvifManager::DEFAULT_HTTP_PORT;

/// ---------- 全局辅助（用于 Digest 捕获） ----------
static char g_last_www_authenticate[1024] = {0};
/** @brief HTTP 认证头捕获期间保存的原始 SOAP parse-header 回调。 */
static int (*g_prev_parsehdr)(struct soap *, const char *, const char *) = NULL;

// 捕获 HTTP 头部（用于 Digest 认证）
/**
 * @brief 捕获 HTTP 头部（用于 Digest 认证）
 * @param soap 当前 SOAP 请求上下文，由创建方负责清理。
 * @param key 待解析、匹配或记录的文本/原始字段。
 * @param val 待解析、匹配或记录的文本/原始字段。
 * @return 返回 g_prev_parsehdr ? g_prev_parsehdr(soap, key, val) : SOAP_OK。
 */
static int capture_http_headers(struct soap *soap, const char *key, const char *val)
{
    if (key && val && strcmp(key, "WWW-Authenticate") == 0)
    {
        strncpy(g_last_www_authenticate, val, sizeof(g_last_www_authenticate) - 1);
        g_last_www_authenticate[sizeof(g_last_www_authenticate) - 1] = '\0';
    }
    return g_prev_parsehdr ? g_prev_parsehdr(soap, key, val) : SOAP_OK;
}

/**
 * @brief 接收 SOAP 调用超时信号，不在信号上下文执行额外操作。
 * @param signo 操作系统信号编号。
 */
static void soap_alarm_handler(int signo) { (void)signo; }

/**
 * @brief 把可空 SOAP fault 字段转换为可安全记录的字符串。
 * @param entry 待解析、匹配或记录的文本/原始字段。
 * @return 字段存在时返回其借用指针；字段或字段内容指针为空时返回 NULL。
 */
static const char *safe_fault_entry(const char **entry)
{
    return (entry && *entry) ? *entry : NULL;
}

// 检查 SOAP 错误是否可能与认证相关
/**
 * @brief 检查 SOAP 错误是否可能与认证相关
 * @param code 操作状态、结果码或错误类别，具体取值见返回/应答约定。
 * @param subcode 操作名称、HTTP 方法或 SOAP 错误子码。
 * @param reason 诊断信息文本或接收错误说明的输出指针。
 * @return 条件成立时为 1，否则为 0。
 */
static int looks_like_auth_fault(const char *code, const char *subcode, const char *reason)
{
    // 同时检查 fault code、subcode 与 reason，兼容摄像机把认证失败放在不同 SOAP 字段中的情况。
    const char *samples[] = {code, subcode, reason};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i)
    {
        if (!samples[i])
            continue;
        if (strstr(samples[i], "NotAuthorized") || strstr(samples[i], "FailedAuthentication") ||
            strstr(samples[i], "wsse") || strstr(samples[i], "security") || strstr(samples[i], "Security"))
            return 1;
    }
    return 0;
}

// 记录 SOAP 调用失败信息
/**
 * @brief 记录 SOAP 调用失败信息
 * @param soap 当前 SOAP 请求上下文，由创建方负责清理。
 * @param op_name 操作名称、HTTP 方法或 SOAP 错误子码。
 * @param endpoint_hint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 */
static void log_soap_failure(struct soap *soap, const char *op_name, const char *endpoint_hint)
{
    // 先读取可空的 SOAP fault 字段，再统一记录操作、端点、HTTP/SOAP 错误和认证相关提示，避免诊断时解引用空字段。
    if (!soap)
        return;
    const char *code = safe_fault_entry(soap_faultcode(soap));
    const char *subcode = safe_fault_entry(soap_faultsubcode(soap));
    const char *reason = safe_fault_entry(soap_faultstring(soap));
    int auth_related = looks_like_auth_fault(code, subcode, reason);
    const char *endpoint = endpoint_hint ? endpoint_hint : (soap->endpoint[0] ? soap->endpoint : "(null)");
    fprintf(stderr, "[auth] %s failed (%s) endpoint=%s error=%d code=%s subcode=%s reason=%s\n",
            op_name ? op_name : "SOAP call",
            auth_related ? "likely auth" : "non-auth/unknown",
            endpoint,
            soap->error,
            code ? code : "(null)",
            subcode ? subcode : "(null)",
            reason ? reason : "(null)");
}

// 确保 SOAP 上下文中添加了 WSSE 认证信息
/**
 * @brief 确保 SOAP 上下文中添加了 WSSE 认证信息
 * @param soap 当前 SOAP 请求上下文，由创建方负责清理。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int ensure_wsse_auth(struct soap *soap, const char *user, const char *pass)
{
    if (!soap)
        return -1;
    // 删除旧的 Security 元素（如果存在），然后添加新的 UsernameTokenDigest
    soap_wsse_delete_Security(soap);
    // 添加 UsernameTokenDigest
    if (soap_wsse_add_UsernameTokenDigest(soap, NULL, user, pass) != SOAP_OK)
    {
        log_soap_failure(soap, "WSSE UsernameTokenDigest", soap->endpoint);
        return -1;
    }
    return 0;
}

// 计算 MD5 并输出为十六进制字符串
/**
 * @brief 计算 MD5 并输出为十六进制字符串
 * @param input 输入数据；可访问范围由对应长度参数限定。
 * @param out_hex 输出缓冲区或结果指针；容量由对应长度参数提供。
 */
static void md5_hex(const char *input, char out_hex[33])
{
    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5((const unsigned char *)input, strlen(input), digest);
    for (int i = 0; i < MD5_DIGEST_LENGTH; ++i)
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    out_hex[32] = '\0';
}

// 提取 Digest 认证头部的属性值
/**
 * @brief 提取 Digest 认证头部的属性值
 * @param header 待解析、匹配或记录的文本/原始字段。
 * @param name 对象名称或网络接口名；调用方保证字符串有效。
 * @param out 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param out_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int extract_digest_attr(const char *header, const char *name, char *out, size_t out_len)
{
    // 在 Digest challenge 中定位属性名，分别处理引号包围值和普通值；
    // 复制前按输出容量截断并补字符串终止符。
    if (!header || !name || !out || out_len == 0)
        return -1;
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "%s=", name);
    const char *start = strstr(header, pattern);
    if (!start)
        return -1;
    start += strlen(pattern);
    if (*start == '"')
    {
        ++start;
        const char *end = strchr(start, '"');
        if (!end)
            return -1;
        size_t len = (size_t)(end - start);
        if (len >= out_len)
            len = out_len - 1;
        strncpy(out, start, len);
        out[len] = '\0';
        return 0;
    }
    const char *end = start;
    while (*end && *end != ',' && !isspace((unsigned char)*end))
        ++end;
    size_t len = (size_t)(end - start);
    if (len >= out_len)
        len = out_len - 1;
    strncpy(out, start, len);
    out[len] = '\0';
    return 0;
}

// 构建 HTTP Digest 认证头部
/**
 * @brief 构建 HTTP Digest 认证头部
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param method 操作名称、HTTP 方法或 SOAP 错误子码。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param out_header 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param out_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int build_http_digest_header(const char *endpoint, const char *method,
                                    const char *user, const char *pass,
                                    char *out_header, size_t out_len)
{
    // 从摄像机返回的 challenge 提取 realm、nonce、qop 等字段，计算 HA1、HA2 和 response，再组装下一次 POST 使用的 Authorization 头。
    char realm[256] = {0}, nonce[256] = {0}, opaque[256] = {0}, qop[128] = {0};
    char host[256] = {0}, path[512] = {0}, ha1_src[512] = {0}, ha2_src[512] = {0};
    char resp_src[1024] = {0}, ha1[33] = {0}, ha2[33] = {0}, response[33] = {0}, cnonce[33] = {0};
    const char *nc = "00000001";
    int port = DEFAULT_HTTP_PORT;
    if (!endpoint || !method || !out_header || out_len == 0 || g_last_www_authenticate[0] == '\0')
        return -1;
    if (strncmp(g_last_www_authenticate, "Digest ", 7) != 0)
        return -1;
    if (extract_digest_attr(g_last_www_authenticate, "realm", realm, sizeof(realm)) != 0 ||
        extract_digest_attr(g_last_www_authenticate, "nonce", nonce, sizeof(nonce)) != 0)
        return -1;
    (void)extract_digest_attr(g_last_www_authenticate, "opaque", opaque, sizeof(opaque));
    (void)extract_digest_attr(g_last_www_authenticate, "qop", qop, sizeof(qop));
    if (!OnvifManager::parseUrl(endpoint, host, sizeof(host), &port, path, sizeof(path)))
        return -1;
    srand((unsigned)(time(NULL) ^ getpid()));
    snprintf(cnonce, sizeof(cnonce), "%08x%04x%04x", rand(), rand() & 0xffff, rand() & 0xffff);
    for (char *p = cnonce; *p; ++p)
        if (*p == '-')
            *p = 'a';
    snprintf(ha1_src, sizeof(ha1_src), "%s:%s:%s", user, realm, pass);
    md5_hex(ha1_src, ha1);
    snprintf(ha2_src, sizeof(ha2_src), "%s:%s", method, path);
    md5_hex(ha2_src, ha2);
    if (qop[0] != '\0')
    {
        const char *use_qop = strstr(qop, "auth") ? "auth" : qop;
        snprintf(resp_src, sizeof(resp_src), "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, use_qop, ha2);
        md5_hex(resp_src, response);
        snprintf(out_header, out_len,
                 "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\", qop=%s, nc=%s, cnonce=\"%s\"",
                 user, realm, nonce, path, response, use_qop, nc, cnonce);
    }
    else
    {
        snprintf(resp_src, sizeof(resp_src), "%s:%s:%s", ha1, nonce, ha2);
        md5_hex(resp_src, response);
        snprintf(out_header, out_len,
                 "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"",
                 user, realm, nonce, path, response);
    }
    if (opaque[0] != '\0' && strlen(out_header) + strlen(opaque) + 12 < out_len)
    {
        strcat(out_header, ", opaque=\"");
        strcat(out_header, opaque);
        strcat(out_header, "\"");
    }
    if (strlen(out_header) + 1 < out_len)
        strcat(out_header, "\n");
    return 0;
}

// 初始化 SOAP 上下文
/**
 * @brief 初始化 SOAP 上下文
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static struct soap *init_soap(const char *endpoint, const char *user, const char *pass)
{
    // 创建独立 SOAP 上下文并配置超时、命名空间和认证信息；
    // 创建失败直接返回，成功后的 destroy/end/free 由请求封装执行。
    struct soap *soap = soap_new();
    if (!soap)
    {
        fprintf(stderr, "[gsoap] Failed to create soap context\n");
        return NULL;
    }
    soap->connect_timeout = 3;
    soap->send_timeout = 5;
    soap->recv_timeout = 5;
    soap->transfer_timeout = 8;
    soap_set_mode(soap, SOAP_C_UTFSTRING);
    strncpy(soap->endpoint, endpoint, sizeof(soap->endpoint) - 1);
    soap->endpoint[sizeof(soap->endpoint) - 1] = '\0';
    soap->userid = user;
    soap->passwd = pass;
    return soap;
}

// ---------- 静态工具函数 ----------
// 解析设备 URL，抽取 host / port / path，供后续 SOAP 调用和 RTSP 地址拼接使用。
// 这个函数本身不是业务逻辑，而是 ONVIF 设备发现、认证和媒体服务访问的共用基础工具。
// 它负责把类似 "http://192.168.1.64/onvif/device_service" 这样的字符串拆成结构化字段，
// 避免后续代码在不同设备实现中出现路径拼接错误或端口值不一致的问题。
/*
 * @brief 解析设备 URL，抽取 host / port / path，供后续 SOAP 调用和 RTSP 地址拼接使用。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::parseUrl(const char *url, char *host, size_t host_len, int *port, char *path, size_t path_len)
{
    // 先识别 scheme 和 authority，再剥离用户信息并拆分 host、port、path；
    // 每个输出字段都受调用方容量约束，缺省端口按协议补齐。
    const char *start = url;
    if (strncasecmp(start, "http://", 7) == 0)
        start += 7;
    else if (strncasecmp(start, "https://", 8) == 0)
    {
        fprintf(stderr, "[debug] HTTPS unsupported\n");
        return false;
    }
    else
        return false;
    const char *slash = strchr(start, '/');
    if (*start == '[')
    {
        const char *host_end = strchr(start, ']');
        if (!host_end)
            return false;
        size_t hlen = host_end - start - 1;
        if (hlen >= host_len)
            return false;
        strncpy(host, start + 1, hlen);
        host[hlen] = '\0';
        if (*(host_end + 1) == ':')
        {
            const char *port_str = host_end + 2;
            const char *port_end = slash ? (slash > port_str ? slash : NULL) : NULL;
            if (!port_end)
                port_end = port_str + strlen(port_str);
            if (port_end == port_str)
                return false;
            char pbuf[8];
            size_t plen = port_end - port_str;
            if (plen >= sizeof(pbuf))
                return false;
            strncpy(pbuf, port_str, plen);
            pbuf[plen] = '\0';
            *port = atoi(pbuf);
        }
        else
            *port = DEFAULT_HTTP_PORT;
    }
    else
    {
        const char *colon = strchr(start, ':');
        if (colon && (!slash || colon < slash))
        {
            size_t hlen = colon - start;
            if (hlen >= host_len)
                return false;
            strncpy(host, start, hlen);
            host[hlen] = '\0';
            const char *port_str = colon + 1;
            const char *port_end = slash ? (slash > port_str ? slash : NULL) : NULL;
            if (!port_end)
                port_end = port_str + strlen(port_str);
            if (port_end == port_str)
                return false;
            char pbuf[8];
            size_t plen = port_end - port_str;
            if (plen >= sizeof(pbuf))
                return false;
            strncpy(pbuf, port_str, plen);
            pbuf[plen] = '\0';
            *port = atoi(pbuf);
        }
        else
        {
            size_t hlen = slash ? (size_t)(slash - start) : strlen(start);
            if (hlen >= host_len)
                return false;
            strncpy(host, start, hlen);
            host[hlen] = '\0';
            *port = DEFAULT_HTTP_PORT;
        }
    }
    if (slash)
    {
        strncpy(path, slash, path_len);
        path[path_len - 1] = '\0';
    }
    else
        snprintf(path, path_len, "/onvif/device_service");
    return true;
}

// 生成 UUID，用于 ONVIF 多播探测消息的 MessageID 字段。
// 这里不是严格意义上的 UUID v4，而是采用时间戳 + PID + 随机数的方式构造伪随机标识，
// 目的是满足设备 discovery 过程中消息唯一性要求，便于协议栈识别不同请求。
/*
 * @brief 生成 UUID，用于 ONVIF 多播探测消息的 MessageID 字段。
 */
void OnvifManager::makeUuid(char *buf, size_t len)
{
    // 使用时间和进程 ID 生成伪随机 UUID
    srand((unsigned)(time(NULL) ^ getpid()));
    snprintf(buf, len, "%08x-%04x-%04x-%04x-%012lx",
             (unsigned int)time(NULL), rand() & 0xffff, rand() & 0xffff,
             rand() & 0xffff, (unsigned long)getpid());
}

/// ---------- OnvifManager 成员 ----------
/// 设备上下文缓存文件用于保存 device_url、profile_token、ptz_endpoint、rtsp_url 等关键值，
/// 这样在下次上电或重新初始化时可以跳过重复 ONVIF 发现，提高启动速度并减少网络探测开销。
const char *OnvifManager::CACHE_FILE = "/tmp/onvif_device_context.cache";

/*
 * @brief 初始化 OnvifManager 的状态和资源句柄；实际资源申请由后续初始化接口完成。
 */
OnvifManager::OnvifManager() : context_loaded_(false), ptz_only_(false)
{
    memset(device_url_, 0, sizeof(device_url_));
    memset(ptz_endpoint_, 0, sizeof(ptz_endpoint_));
    memset(profile_token_, 0, sizeof(profile_token_));
    memset(rtsp_url_, 0, sizeof(rtsp_url_));
    strcpy(user_, "admin");
    strcpy(pass_, "dx123456");
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
OnvifManager::~OnvifManager() {}

/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
OnvifManager &OnvifManager::getInstance()
{
    static OnvifManager instance;
    return instance;
}

/*
 * @brief 初始化所属模块的默认状态、配置和依赖资源。
 * @return 条件表达式 ensureContextLoaded() 的布尔结果。
 */
bool OnvifManager::init(const char *user, const char *pass, const char *rtsp_url)
{
    if (user)
        strncpy(user_, user, sizeof(user_) - 1);
    if (pass)
        strncpy(pass_, pass, sizeof(pass_) - 1);
    user_[sizeof(user_) - 1] = '\0';
    pass_[sizeof(pass_) - 1] = '\0';
    if (rtsp_url)
    {
        strncpy(rtsp_url_, rtsp_url, sizeof(rtsp_url_) - 1);
        rtsp_url_[sizeof(rtsp_url_) - 1] = '\0';
        ptz_only_ = true;
    }
    else
    {
        ptz_only_ = false;
    }
    context_loaded_ = false;
    // 确保上下文已加载（从缓存或发现设备）
    return ensureContextLoaded();
}

// 释放资源（目前无操作）
/*
 * @brief 释放资源（目前无操作）
 * @note 当前为空实现；不会主动清空缓存文件或关闭摄像机。
 */
void OnvifManager::deinit() {}

// 获取 RTSP URL
/*
 * @brief 获取 RTSP URL
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::getRtspUrl(char *out_url, size_t size) const
{
    if (!out_url || size == 0 || !context_loaded_)
        return false;
    strncpy(out_url, rtsp_url_, size - 1);
    out_url[size - 1] = '\0';
    return true;
}

// 获取 Profile Token
/*
 * @brief 获取 Profile Token
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::getProfileToken(char *out_token, size_t size) const
{
    if (!out_token || size == 0 || !context_loaded_)
        return false;
    strncpy(out_token, profile_token_, size - 1);
    out_token[size - 1] = '\0';
    return true;
}

// ---------- 私有缓存和发现 ----------
/*
 * @brief 从缓存文件恢复设备服务地址、PTZ 端点和 Profile 令牌。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::loadContextFromCache()
{
    // 逐行解析 key=value，仅恢复已识别的服务字段；
    // 关闭文件后检查必需字段，缺项的缓存由后续设备发现流程替代。
    FILE *fp = fopen(OnvifManager::CACHE_FILE, "r");
    if (!fp)
        return false;
    char line[512];
    while (fgets(line, sizeof(line), fp))
    {
        char *key = strtok(line, "=");
        char *val = strtok(NULL, "\n");
        if (!key || !val)
            continue;
        if (strcmp(key, "device_url") == 0)
            strncpy(device_url_, val, sizeof(device_url_) - 1);
        else if (strcmp(key, "ptz_endpoint") == 0)
            strncpy(ptz_endpoint_, val, sizeof(ptz_endpoint_) - 1);
        else if (strcmp(key, "profile_token") == 0)
            strncpy(profile_token_, val, sizeof(profile_token_) - 1);
        else if (strcmp(key, "rtsp_url") == 0)
            strncpy(rtsp_url_, val, sizeof(rtsp_url_) - 1);
    }
    fclose(fp);
    return (device_url_[0] && ptz_endpoint_[0] && profile_token_[0] && rtsp_url_[0]);
}

/*
 * @brief 把当前设备、PTZ、Profile 和 RTSP 上下文写入缓存。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::saveContextToCache()
{
    FILE *fp = fopen(OnvifManager::CACHE_FILE, "w");
    if (!fp)
        return false;
    fprintf(fp, "device_url=%s\n", device_url_);
    fprintf(fp, "ptz_endpoint=%s\n", ptz_endpoint_);
    fprintf(fp, "profile_token=%s\n", profile_token_);
    fprintf(fp, "rtsp_url=%s\n", rtsp_url_);
    fclose(fp);
    return true;
}

// 确保 ONVIF 设备上下文已加载；优先尝试从缓存读取，缓存未命中时再执行设备发现和 PTZ/RTSP 解析。
// 这样可以同时兼顾启动速度和可恢复性：
// - 设备未改变时，利用缓存快速恢复；
// - 设备已变更或缓存失效时，重新发现并刷新上下文；
// - 若主流程只需要 PTZ 控制，则允许传入 ptz_only_ 模式直接跳过 RTSP 解析。
/*
 * @brief 确保 ONVIF 设备上下文已加载；优先尝试从缓存读取，缓存未命中时再执行设备发现和 PTZ/RTSP 解析。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::ensureContextLoaded()
{
    // 优先复用已加载状态和完整缓存；
    // 否则发现设备并解析 PTZ 上下文。
    // 仅 PTZ 模式可跳过 RTSP 查询，成功后更新缓存和加载标志。
    if (context_loaded_)
        return true;
    if (loadContextFromCache())
    {
        context_loaded_ = true;
        return true;
    }
    if (discoverDeviceXaddr(device_url_, sizeof(device_url_)) != 0)
    {
        fprintf(stderr, "Device discovery failed\n");
        return false;
    }
    if (!resolvePtzContext(device_url_, profile_token_, sizeof(profile_token_),
                           ptz_endpoint_, sizeof(ptz_endpoint_)))
    {
        fprintf(stderr, "Failed to resolve PTZ context\n");
        return false;
    }
    if (!ptz_only_)
    {
        if (!getRtspUri(device_url_, rtsp_url_, sizeof(rtsp_url_)))
        {
            if (buildHikvisionRtspFallback(device_url_, rtsp_url_, sizeof(rtsp_url_)) != 0)
            {
                fprintf(stderr, "Failed to get RTSP stream\n");
                return false;
            }
        }
    }
    saveContextToCache();
    context_loaded_ = true;
    return true;
}

// ---------- 发现 ----------
// 使用 ONVIF 设备发现（Probe）机制在局域网中搜索符合 NetworkVideoTransmitter 的设备。
// 这一步通过 UDP 多播发送探测报文，并读取设备返回的 XAddrs 字段，最终拿到设备的 HTTP 服务地址。
// 这是整个 ONVIF 流程的起点；如果这里失败，后续 PTZ/RTSP 上下文解析都无法继续。
/*
 * @brief 发现设备、解析 PTZ 上下文、获取 RTSP URL
 * @return 0 表示找到可用设备服务地址；非 0 表示发现失败。
 */
int OnvifManager::discoverDeviceXaddr(char *xaddr, size_t len)
{
    int sock = -1;
    struct sockaddr_in addr;
    char probe[1024], uuid[64];
    makeUuid(uuid, sizeof(uuid));
    snprintf(probe, sizeof(probe),
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\""
             " xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\""
             " xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\""
             " xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
             "<e:Header>"
             "<w:MessageID>uuid:%s</w:MessageID>"
             "<w:To>urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
             "<w:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
             "</e:Header>"
             "<e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
             "</e:Envelope>",
             uuid);

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
    {
        perror("socket");
        return -1;
    }

    struct ifaddrs *ifaddr, *ifa;
    struct in_addr iface_ip;
    memset(&iface_ip, 0, sizeof(iface_ip));
    // 获取本地网卡 IP 地址
    if (getifaddrs(&ifaddr) == 0)
    {
        for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next)
        {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
                continue;
            if (strcmp(ifa->ifa_name, "eth0") != 0)
                continue;
            struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
            memcpy(&iface_ip, &sa->sin_addr, sizeof(iface_ip));
            break;
        }
        freeifaddrs(ifaddr);
    }
    if (iface_ip.s_addr != 0)
    {
        // 设置多播接口
        if (setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &iface_ip, sizeof(iface_ip)) < 0)
        {
            perror("setsockopt IP_MULTICAST_IF");
        }
    }

    int reuse = 1;
    // 允许地址重用
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int ttl = 1;
    // 设置多播 TTL
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(ONVIF_MCAST_ADDR);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0)
    {
        perror("setsockopt(IP_ADD_MEMBERSHIP)");
        close(sock);
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(ONVIF_MCAST_PORT);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("bind");
        close(sock);
        return -1;
    }
    struct sockaddr_in mcast_addr;
    memset(&mcast_addr, 0, sizeof(mcast_addr));
    mcast_addr.sin_family = AF_INET;
    mcast_addr.sin_addr.s_addr = inet_addr(ONVIF_MCAST_ADDR);
    mcast_addr.sin_port = htons(ONVIF_MCAST_PORT);
    for (int i = 0; i < 2; ++i)
        sendto(sock, probe, strlen(probe), 0, (struct sockaddr *)&mcast_addr, sizeof(mcast_addr));
    struct timeval tv;
    tv.tv_sec = ONVIF_RECV_TIMEOUT_SEC;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[4096];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    int ret = -1;
    while (1)
    {
        ssize_t n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fromlen);
        if (n <= 0)
            break;
        buf[n] = '\0';
        const char *xaddr_start = strstr(buf, "XAddrs>");
        char xaddrs[512] = {0};
        if (xaddr_start)
        {
            xaddr_start = strchr(xaddr_start, '>');
            if (xaddr_start)
            {
                xaddr_start++;
                const char *xaddr_end = strstr(xaddr_start, "</");
                if (xaddr_end)
                {
                    size_t l = xaddr_end - xaddr_start;
                    if (l < sizeof(xaddrs))
                    {
                        strncpy(xaddrs, xaddr_start, l);
                        xaddrs[l] = '\0';
                    }
                }
            }
        }
        if (strlen(xaddrs) == 0)
            continue;
        char *saveptr, *token = strtok_r(xaddrs, " \t\r\n", &saveptr);
        while (token)
        {
            if (strncmp(token, "http://", 7) == 0 || strncmp(token, "https://", 8) == 0)
            {
                strncpy(xaddr, token, len - 1);
                xaddr[len - 1] = '\0';
                ret = 0;
                break;
            }
            token = strtok_r(NULL, " \t\r\n", &saveptr);
        }
        if (ret == 0)
            break;
    }
    close(sock);
    return ret;
}

// ---------- 独立 SOAP 辅助函数（每个调用新建 soap，用完释放） ----------
// 通过 Media 相关的 GetCapabilities / GetProfiles 等 ONVIF SOAP 调用，拿到媒体服务地址和 profile token。
// 这种“每次新建 soap，并在函数末尾释放”的方式可以避免上下文污染，尤其在 Digest 认证和 WSSE 认证切换时更安全。
/**
 * @brief 通过 Media 相关的 GetCapabilities / GetProfiles 等 ONVIF SOAP 调用，拿到媒体服务地址和 profile token。
 * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param media_xaddr 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param media_xaddr_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_media_service_xaddr_soap(const char *device_url, const char *user, const char *pass,
                                        char *media_xaddr, size_t media_xaddr_len)
{
    struct soap *soap = init_soap(device_url, user, pass);
    if (!soap)
        return -1;
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _tds__GetCapabilities request;
    struct _tds__GetCapabilitiesResponse response;
    enum tt__CapabilityCategory category = tt__CapabilityCategory__Media;
    request.__sizeCategory = 1;
    request.Category = &category;
    char endpoint_copy[MAX_URL];
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    // 调用 GetCapabilities(Media) SOAP 方法
    int call_ret = soap_call___tds__GetCapabilities(soap, endpoint_copy, NULL, &request, response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        char digest_header[1536] = {0};
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___tds__GetCapabilities(soap, endpoint_copy, NULL, &request, response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK && response.Capabilities && response.Capabilities->Media &&
        response.Capabilities->Media->XAddr && response.Capabilities->Media->XAddr[0] != '\0')
    {
        strncpy(media_xaddr, response.Capabilities->Media->XAddr, media_xaddr_len - 1);
        media_xaddr[media_xaddr_len - 1] = '\0';
        result = 0;
    }
    else
    {
        if (call_ret != SOAP_OK)
        {
            if (call_errno == EINTR)
                fprintf(stderr, "[gsoap] GetCapabilities(Media) timeout\n");
            log_soap_failure(soap, "GetCapabilities(Media)", endpoint_copy);
        }
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

// --------- 获取 PTZ 服务地址（SOAP） ----------
/**
 * @brief 确保 WSSE 认证
 * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param ptz_xaddr 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param ptz_xaddr_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_ptz_service_xaddr_soap(const char *device_url, const char *user, const char *pass,
                                      char *ptz_xaddr, size_t ptz_xaddr_len)
{
    struct soap *soap = init_soap(device_url, user, pass);
    if (!soap)
        return -1;
    // 确保 WSSE 认证
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _tds__GetCapabilities request;                                   //  请求结构体
    struct _tds__GetCapabilitiesResponse response;                          // 响应结构体
    enum tt__CapabilityCategory category = tt__CapabilityCategory__PTZ;     // 请求 PTZ 能力
    request.__sizeCategory = 1;                                             // 请求类别数量
    request.Category = &category;                                           // 设置请求类别为 PTZ
    char endpoint_copy[MAX_URL];                                            // 复制 SOAP 端点地址
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    int call_ret = soap_call___tds__GetCapabilities(soap, endpoint_copy, NULL, &request, response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        char digest_header[1536] = {0};
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___tds__GetCapabilities(soap, endpoint_copy, NULL, &request, response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK && response.Capabilities && response.Capabilities->PTZ &&
        response.Capabilities->PTZ->XAddr && response.Capabilities->PTZ->XAddr[0] != '\0')
    {
        strncpy(ptz_xaddr, response.Capabilities->PTZ->XAddr, ptz_xaddr_len - 1);
        ptz_xaddr[ptz_xaddr_len - 1] = '\0';
        result = 0;
    }
    else
    {
        if (call_ret != SOAP_OK)
        {
            if (call_errno == EINTR)
                fprintf(stderr, "[gsoap] GetCapabilities(PTZ) timeout\n");
            log_soap_failure(soap, "GetCapabilities(PTZ)", endpoint_copy);
        }
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

/**
 * @brief 通过 ONVIF GetServices 查询 PTZ 服务地址。
 * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param ptz_xaddr 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param ptz_xaddr_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_ptz_service_xaddr_via_services_soap(const char *device_url, const char *user, const char *pass,
                                                   char *ptz_xaddr, size_t ptz_xaddr_len)
{
    struct soap *soap = init_soap(device_url, user, pass);
    if (!soap)
        return -1;
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _tds__GetServices request;
    struct _tds__GetServicesResponse response;
    request.IncludeCapability = false;
    char endpoint_copy[MAX_URL];
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    int call_ret = soap_call___tds__GetServices(soap, endpoint_copy, NULL, &request, response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        char digest_header[1536] = {0};
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___tds__GetServices(soap, endpoint_copy, NULL, &request, response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK)
    {
        for (int i = 0; i < response.__sizeService; ++i)
        {
            tds__Service *svc = response.Service ? response.Service[i] : NULL;
            if (!svc || !svc->Namespace || !svc->XAddr)
                continue;
            if (strstr(svc->Namespace, "/ptz/wsdl") || strstr(svc->Namespace, "ptz"))
            {
                strncpy(ptz_xaddr, svc->XAddr, ptz_xaddr_len - 1);
                ptz_xaddr[ptz_xaddr_len - 1] = '\0';
                result = 0;
                break;
            }
        }
    }
    else
    {
        if (call_errno == EINTR)
            fprintf(stderr, "[gsoap] GetServices timeout\n");
        log_soap_failure(soap, "GetServices", endpoint_copy);
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

/**
 * @brief 查询媒体 Profile 并选取可用的配置令牌。
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param token ONVIF Profile 令牌或解析后的文本字段。
 * @param token_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @param require_ptz_profile true 时仅选择带 PTZ 配置的媒体 Profile。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_profile_token_soap(const char *endpoint, const char *user, const char *pass,
                                  char *token, size_t token_len, int require_ptz_profile)
{
    struct soap *soap = init_soap(endpoint, user, pass);
    if (!soap)
        return -1;
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _ns1__GetProfiles request;
    struct _ns1__GetProfilesResponse response;
    char endpoint_copy[MAX_URL];
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    int call_ret = soap_call___ns1__GetProfiles(soap, endpoint_copy, NULL, &request, response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        char digest_header[1536] = {0};
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___ns1__GetProfiles(soap, endpoint_copy, NULL, &request, response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK && response.__sizeProfiles > 0 && response.Profiles)
    {
        for (int pass2 = 0; pass2 < 2; ++pass2)
        {
            int enforce_ptz = (pass2 == 0) ? require_ptz_profile : 0;
            for (int i = 0; i < response.__sizeProfiles; ++i)
            {
                if (!response.Profiles[i] || !response.Profiles[i]->token || response.Profiles[i]->token[0] == '\0')
                    continue;
                if (enforce_ptz && (!response.Profiles[i]->Configurations || !response.Profiles[i]->Configurations->PTZ))
                    continue;
                strncpy(token, response.Profiles[i]->token, token_len - 1);
                token[token_len - 1] = '\0';
                result = 0;
                break;
            }
            if (result == 0 || !require_ptz_profile)
                break;
        }
    }
    else
    {
        if (call_ret != SOAP_OK)
        {
            if (call_errno == EINTR)
                fprintf(stderr, "[gsoap] GetProfiles timeout\n");
            log_soap_failure(soap, "GetProfiles", endpoint_copy);
        }
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

/**
 * @brief 使用媒体 Profile 请求摄像机 RTSP 流地址。
 * @param profile_token ONVIF Profile 令牌或解析后的文本字段。
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param rtsp 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param rtsp_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_stream_uri_soap(const char *profile_token, const char *endpoint,
                               const char *user, const char *pass, char *rtsp, size_t rtsp_len)
{
    struct soap *soap = init_soap(endpoint, user, pass);
    if (!soap)
        return -1;
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _ns1__GetStreamUri request;
    struct _ns1__GetStreamUriResponse response;
    char protocol[] = "RTSP";
    char endpoint_copy[MAX_URL];
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    request.ProfileToken = (char *)profile_token;
    request.Protocol = protocol;
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    int call_ret = soap_call___ns1__GetStreamUri(soap, endpoint_copy, NULL, &request, response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        char digest_header[1536] = {0};
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___ns1__GetStreamUri(soap, endpoint_copy, NULL, &request, response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK && response.Uri)
    {
        strncpy(rtsp, response.Uri, rtsp_len - 1);
        rtsp[rtsp_len - 1] = '\0';
        result = 0;
    }
    else
    {
        if (call_ret != SOAP_OK)
        {
            if (call_errno == EINTR)
                fprintf(stderr, "[gsoap] GetStreamUri timeout\n");
            log_soap_failure(soap, "GetStreamUri", endpoint_copy);
        }
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

/**
 * @brief 请求当前 Profile 的 PTZ 状态并复制输出结果。
 * @param profile_token ONVIF Profile 令牌或解析后的文本字段。
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param user 摄像机认证用户名或密码。
 * @param pass 摄像机认证用户名或密码。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
static int get_ptz_status_soap(const char *profile_token, const char *endpoint,
                               const char *user, const char *pass,
                               struct _ns2__GetStatusResponse *response)
{
    struct soap *soap = init_soap(endpoint, user, pass);
    if (!soap)
        return -1;
    if (ensure_wsse_auth(soap, user, pass) != 0)
    {
        soap_destroy(soap);
        soap_end(soap);
        soap_free(soap);
        return -1;
    }
    struct _ns2__GetStatus request;
    char endpoint_copy[MAX_URL], digest_header[1536] = {0};
    strncpy(endpoint_copy, soap->endpoint, sizeof(endpoint_copy) - 1);
    endpoint_copy[sizeof(endpoint_copy) - 1] = '\0';
    request.ProfileToken = (char *)profile_token;
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = soap_alarm_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGALRM, &sa_new, &sa_old);
    errno = 0;
    alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
    g_last_www_authenticate[0] = '\0';
    g_prev_parsehdr = soap->fparsehdr;
    soap->fparsehdr = capture_http_headers;
    int call_ret = soap_call___ns2__GetStatus(soap, endpoint_copy, NULL, &request, *response);
    if (soap)
        soap->fparsehdr = g_prev_parsehdr;
    int call_errno = errno;
    alarm(0);
    sigaction(SIGALRM, &sa_old, NULL);
    if (call_ret != SOAP_OK && soap->error == 401 && strncmp(g_last_www_authenticate, "Digest ", 7) == 0)
    {
        if (build_http_digest_header(endpoint_copy, "POST", user, pass,
                                     digest_header, sizeof(digest_header)) == 0)
        {
            soap_destroy(soap);
            soap_end(soap);
            soap->error = SOAP_OK;
            soap->userid = NULL;
            soap->passwd = NULL;
            if (ensure_wsse_auth(soap, user, pass) == 0)
            {
                soap->http_extra_header = digest_header;
                errno = 0;
                alarm(SOAP_CALL_HARD_TIMEOUT_SEC);
                g_last_www_authenticate[0] = '\0';
                g_prev_parsehdr = soap->fparsehdr;
                soap->fparsehdr = capture_http_headers;
                call_ret = soap_call___ns2__GetStatus(soap, endpoint_copy, NULL, &request, *response);
                if (soap)
                    soap->fparsehdr = g_prev_parsehdr;
                call_errno = errno;
                alarm(0);
            }
            soap->userid = user;
            soap->passwd = pass;
        }
    }
    int result = -1;
    if (call_ret == SOAP_OK)
        result = 0;
    else
    {
        if (call_errno == EINTR)
            fprintf(stderr, "[gsoap] GetStatus timeout\n");
        log_soap_failure(soap, "GetStatus", endpoint_copy);
    }
    soap_destroy(soap);
    soap_end(soap);
    soap_free(soap);
    return result;
}

// ---------- 辅助工具函数 ----------
/**
 * @brief 去重后将候选 ONVIF 服务地址追加到固定容量数组。
 * @param endpoints 服务端点候选数组，输出容量须满足当前实现的上限。
 * @param count 待处理元素数量。
 * @param max_count 候选数组容量上限。
 * @param endpoint 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @return 去重后的端点数量；空地址、重复地址或容量已满时保持原数量。
 */
static int append_unique_endpoint(char endpoints[][MAX_URL], int count, int max_count, const char *endpoint)
{
    if (!endpoint || endpoint[0] == '\0' || count >= max_count)
        return count;
    for (int i = 0; i < count; ++i)
        if (strcmp(endpoints[i], endpoint) == 0)
            return count;
    strncpy(endpoints[count], endpoint, MAX_URL - 1);
    endpoints[count][MAX_URL - 1] = '\0';
    return count + 1;
}

/**
 * @brief 根据设备地址组织可尝试的 ONVIF 服务端点。
 * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param endpoints 服务端点候选数组，输出容量须满足当前实现的上限。
 * @param max_count 候选数组可容纳的最大条目数。
 * @return 写入候选数组的服务地址数量。
 */
static int build_endpoint_candidates(const char *device_url, char endpoints[][MAX_URL], int max_count)
{
    // 保留设备主机和端口，尝试标准媒体服务路径及设备原始端点；
    // 通过追加函数去重并遵守数组容量。
    char host[256] = {0}, path[256] = {0};
    int port = DEFAULT_HTTP_PORT, count = 0;
    if (!device_url || !endpoints || max_count <= 0)
        return 0;
    if (!OnvifManager::parseUrl(device_url, host, sizeof(host), &port, path, sizeof(path)))
    {
        return append_unique_endpoint(endpoints, count, max_count, device_url);
    }
    const int is_ipv6 = strchr(host, ':') != NULL;
    const char *fmt = is_ipv6 ? "http://[%s]:%d%s" : "http://%s:%d%s";
    char candidate[MAX_URL];
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/media_service");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/Media");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/media");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    if (strstr(path, "/device_service") == NULL)
    {
        count = append_unique_endpoint(endpoints, count, max_count, device_url);
    }
    return count;
}

/**
 * @brief 组合已发现端点与兼容路径，生成 PTZ 服务候选列表。
 * @param device_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param endpoints 服务端点候选数组，输出容量须满足当前实现的上限。
 * @param max_count 候选数组可容纳的最大条目数。
 * @return 写入候选数组的 PTZ 地址数量。
 */
static int build_ptz_endpoint_candidates(const char *device_url, char endpoints[][MAX_URL], int max_count)
{
    // 保留设备主机和端口，组合兼容的 PTZ 路径与原始地址；
    // 去重后按候选顺序尝试。
    char host[256] = {0}, path[256] = {0};
    int port = DEFAULT_HTTP_PORT, count = 0;
    if (!device_url || !endpoints || max_count <= 0)
        return 0;
    if (!OnvifManager::parseUrl(device_url, host, sizeof(host), &port, path, sizeof(path)))
    {
        return append_unique_endpoint(endpoints, count, max_count, device_url);
    }
    const int is_ipv6 = strchr(host, ':') != NULL;
    const char *fmt = is_ipv6 ? "http://[%s]:%d%s" : "http://%s:%d%s";
    char candidate[MAX_URL];
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/ptz_service");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/PTZ");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    snprintf(candidate, sizeof(candidate), fmt, host, port, "/onvif/ptz");
    count = append_unique_endpoint(endpoints, count, max_count, candidate);
    if (strstr(path, "/device_service") == NULL)
    {
        count = append_unique_endpoint(endpoints, count, max_count, device_url);
    }
    return count;
}

// ---------- OnvifManager 成员方法（调用上述静态函数） ----------
/*
 * @brief 请求设备 RTSP 地址，标准媒体服务失败时尝试 Hikvision 兼容路径。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::getRtspUri(const char *device_url, char *rtsp, size_t rtsp_len)
{
    // 先查询媒体服务地址和 Profile，再请求标准 StreamUri；
    // 标准路径均失败时构造 Hikvision 兼容 RTSP 地址。
    char media_xaddr[MAX_URL] = {0};
    if (get_media_service_xaddr_soap(device_url, user_, pass_, media_xaddr, sizeof(media_xaddr)) != 0)
        return false;
    char endpoints[5][MAX_URL] = {{0}};
    int endpoint_count = append_unique_endpoint(endpoints, 0, 5, media_xaddr);
    char guessed[4][MAX_URL] = {{0}};
    int guessed_count = build_endpoint_candidates(device_url, guessed, 4);
    for (int i = 0; i < guessed_count; ++i)
        endpoint_count = append_unique_endpoint(endpoints, endpoint_count, 5, guessed[i]);
    for (int i = 0; i < endpoint_count; ++i)
    {
        if (strstr(endpoints[i], "/device_service") != NULL)
            continue;
        char token[MAX_TOKEN] = {0};
        if (get_profile_token_soap(endpoints[i], user_, pass_, token, sizeof(token), 0) == 0)
        {
            if (get_stream_uri_soap(token, endpoints[i], user_, pass_, rtsp, rtsp_len) == 0)
                return true;
        }
    }
    return false;
}

/*
 * @brief 解析 PTZ 上下文，获取 profile_token 和 ptz_endpoint
 * @param profile_token_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @param ptz_endpoint_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool OnvifManager::resolvePtzContext(const char *device_url,
                                     char *profile_token, size_t profile_token_len,
                                     char *ptz_endpoint, size_t ptz_endpoint_len)
{
    char media_xaddr[MAX_URL] = {0};
    if (get_media_service_xaddr_soap(device_url, user_, pass_, media_xaddr, sizeof(media_xaddr)) != 0)
        return false;
    char media_endpoints[5][MAX_URL] = {{0}};
    int media_count = append_unique_endpoint(media_endpoints, 0, 5, media_xaddr);
    char guessed_media[4][MAX_URL] = {{0}};
    int guessed_media_count = build_endpoint_candidates(device_url, guessed_media, 4);
    for (int i = 0; i < guessed_media_count; ++i)
        media_count = append_unique_endpoint(media_endpoints, media_count, 5, guessed_media[i]);

    bool token_found = false;
    for (int i = 0; i < media_count; ++i)
    {
        if (strstr(media_endpoints[i], "/device_service") != NULL)
            continue;
        if (get_profile_token_soap(media_endpoints[i], user_, pass_,
                                   profile_token, profile_token_len, 1) == 0)
        {
            token_found = true;
            break;
        }
    }
    if (!token_found || profile_token[0] == '\0')
        return false;

    char ptz_xaddr[MAX_URL] = {0};
    if (get_ptz_service_xaddr_via_services_soap(device_url, user_, pass_, ptz_xaddr, sizeof(ptz_xaddr)) != 0 &&
        get_ptz_service_xaddr_soap(device_url, user_, pass_, ptz_xaddr, sizeof(ptz_xaddr)) != 0)
    {
        // 如果发现失败，继续尝试猜测
    }
    char ptz_endpoints[5][MAX_URL] = {{0}};
    int ptz_count = 0;
    if (ptz_xaddr[0] != '\0')
        ptz_count = append_unique_endpoint(ptz_endpoints, ptz_count, 5, ptz_xaddr);
    char guessed_ptz[4][MAX_URL] = {{0}};
    int guessed_ptz_count = build_ptz_endpoint_candidates(device_url, guessed_ptz, 4);
    for (int i = 0; i < guessed_ptz_count; ++i)
        ptz_count = append_unique_endpoint(ptz_endpoints, ptz_count, 5, guessed_ptz[i]);

    for (int i = 0; i < ptz_count; ++i)
    {
        struct _ns2__GetStatusResponse status_response;
        if (get_ptz_status_soap(profile_token, ptz_endpoints[i], user_, pass_, &status_response) == 0)
        {
            strncpy(ptz_endpoint, ptz_endpoints[i], ptz_endpoint_len - 1);
            ptz_endpoint[ptz_endpoint_len - 1] = '\0';
            return true;
        }
    }
    return false;
}

/*
 * @brief Hikvision 兼容回退，构建 RTSP URL
 * @return 0 表示调用成功；非 0 为初始化、认证、解析或 SOAP 操作错误。
 */
int OnvifManager::buildHikvisionRtspFallback(const char *device_url, char *rtsp, size_t rtsp_len)
{
    // 先从设备 URL 解析主机，再按 Hikvision 主码流路径和已保存凭据构造 RTSP 地址；
    // 该路径是兼容回退，不执行设备查询。
    char host[256] = {0}, path[256] = {0};
    int port = DEFAULT_HTTP_PORT;
    if (!device_url || !rtsp || rtsp_len == 0)
        return -1;
    if (!parseUrl(device_url, host, sizeof(host), &port, path, sizeof(path)))
        return -1;
    if (strchr(host, ':'))
        snprintf(rtsp, rtsp_len, "rtsp://%s:%s@[%s]:554/Streaming/Channels/101", user_, pass_, host);
    else
        snprintf(rtsp, rtsp_len, "rtsp://%s:%s@%s:554/Streaming/Channels/101", user_, pass_, host);
    rtsp[rtsp_len - 1] = '\0';
    return 0;
}

