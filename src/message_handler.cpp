/**
 * @file message_handler.cpp
 * @brief 终端控制协议、握手心跳、监测线程和照片/文件/媒体会话状态机。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "message_handler.h"
#include "default_config.h"
#include "ads1115_reader.h"
#include "cellular_manager.h"
#include "photo_manager.h"

#include <cstring>
#include <cerrno>
#include <cstdio>
#include <sys/time.h>
#include <sys/reboot.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <curl/curl.h>
#include <curl/urlapi.h>
#include <openssl/evp.h>
#include <openssl/x509_vfy.h>
#include <arpa/inet.h>
#include <time.h>
#include <termios.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>
#include <vector>

/** @brief 起始码 */
#define START_CODE 0x68                             // 起始码
/** @brief 结束码 */
#define END_CODE 0x16                               // 结束码
/** @brief 开机联络 */
#define CTRL_HELLO 0x00                             // 开机联络
/** @brief 时间同步 */
#define CTRL_TIME_SYNC 0x01                         // 时间同步
/** @brief 设置密码 */
#define CTRL_SET_PASSWORD 0x02                      // 设置密码
/** @brief 配置 */
#define CTRL_CONFIG 0x03                            // 配置
/** @brief 心跳 */
#define CTRL_HEARTBEAT 0x05                         // 心跳
/** @brief 重启 */
#define CTRL_RESTART 0x08                           // 重启
/** @brief 拍照时间表 */
#define CTRL_PHOTO_SCHEDULE 0x82                    // 拍照时间表
/** @brief 协议版本 3.0 */
#define PROTOCOL_VERSION 0x0300                     // 协议版本 3.0
/** @brief 配置数据长度（密码 + 心跳间隔 + 采集间隔 + 休眠时长 + 在线时长 + 重启时间 + 加密串） */
#define CONFIG_DATA_LEN (4 + 1 + 2 + 2 + 2 + 3 + 4) //  配置数据长度（密码 + 心跳间隔 + 采集间隔 + 休眠时长 + 在线时长 + 重启时间 + 加密串）

/** @brief 拍照请求 */
#define CTRL_PHOTO_REQUEST 0x83    // 拍照请求
/** @brief 拍照上传 */
#define CTRL_PHOTO_UPLOAD 0x84     // 拍照上传
/** @brief 拍照数据 */
#define CTRL_PHOTO_DATA 0x85       // 拍照数据
/** @brief 拍照结束 */
#define CTRL_PHOTO_END 0x86        // 拍照结束
/** @brief 拍照重传 */
#define CTRL_PHOTO_RETRANSMIT 0x87 // 拍照重传
/** @brief 开始视频 */
#define CTRL_START_VIDEO 0x89      // 开始视频
/** @brief 停止视频 */
#define CTRL_STOP_VIDEO 0x8A       // 停止视频
/** @brief A2H：开始语音广播。 */
#define CTRL_START_AUDIO 0xA2
/** @brief A3H：停止语音广播。 */
#define CTRL_STOP_AUDIO 0xA3
/** @brief HTTP 文件下发 */
#define CTRL_HTTP_FILE_DOWNLOAD 0xD4 // HTTP 文件下发
/** @brief 文件传输开始 */
#define CTRL_FILE_START 0xF0       // 文件传输开始
/** @brief 文件数据 */
#define CTRL_FILE_DATA 0xF1        // 文件数据
/** @brief 文件传输结束 */
#define CTRL_FILE_END 0xF2         // 文件传输结束
/** @brief 缺包请求 */
#define CTRL_FILE_RETRANSMIT 0xF3  // 缺包请求
/** @brief 智能分析告警上报 */
#define CTRL_AI_ALARM_REPORT 0xA7  // 智能分析告警上报
/** @brief 主站告警应答 */
#define CTRL_AI_ALARM_ACK 0xAA     // 主站告警应答

/** @brief 84H 数据长度（通道 + 预置位 + 时间 + 数据长度） */
#define PHOTO_84H_DATA_LEN 10                 // 84H 数据长度（通道 + 预置位 + 时间 + 数据长度）
/** @brief 84H 最大重试次数 */
#define PHOTO_84H_MAX_ATTEMPTS 5              // 84H 最大重试次数
/** @brief 84H 重试间隔（秒） */
#define PHOTO_84H_RETRY_INTERVAL_SEC 3        // 84H 重试间隔（秒）
/** @brief 86H 最大重试次数 */
#define PHOTO_86H_MAX_ATTEMPTS 5              // 86H 最大重试次数
/** @brief 86H 重试间隔（秒） */
#define PHOTO_86H_RETRY_INTERVAL_SEC 30       // 86H 重试间隔（秒）
/** @brief A7H 最大重试次数 */
#define AI_ALARM_MAX_ATTEMPTS 5               // A7H 最大重试次数
/** @brief A7H 重试间隔（秒） */
#define AI_ALARM_RETRY_INTERVAL_SEC 3         // A7H 重试间隔（秒）
/** @brief 定时拍照间隔（秒） */
#define PHOTO_PERIODIC_INTERVAL_SEC (20 * 60) // 定时拍照间隔（秒）
/** @brief 时间同步请求间隔（秒） */
#define TIME_SYNC_REQUEST_INTERVAL_SEC 120    // 时间同步请求间隔（秒）
/** @brief 时间同步响应超时（秒） */
#define TIME_SYNC_RESPONSE_TIMEOUT_SEC 20     // 时间同步响应超时（秒）
/** @brief 4G 信号查询间隔（秒） */
#define MODEM_SIGNAL_QUERY_INTERVAL_SEC 30    // 4G 信号查询间隔（秒）
/** @brief 4G 信号查询重试间隔（秒） */
#define MODEM_SIGNAL_RETRY_INTERVAL_SEC 5     // 4G 信号查询重试间隔（秒）
/** @brief 4G AT 命令超时（毫秒） */
#define MODEM_AT_TIMEOUT_MS 2000              // 4G AT 命令超时（毫秒）
/** @brief ADS1115 连续采集失败时的协议特殊值 */
#define VOLTAGE_INVALID_DECIVOLTS 0xFF        // ADS1115 连续采集失败时的协议特殊值
/** @brief ADS1115 连续采集失败时的高精度特殊值 */
#define VOLTAGE_INVALID_CENTIVOLTS 0xFFFFU    // ADS1115 连续采集失败时的高精度特殊值
/** @brief 连续失败达到该次数后发送特殊值 */
#define VOLTAGE_FAILURE_THRESHOLD 3U          // 连续失败达到该次数后发送特殊值
/** @brief 每轮采样次数，去极值平均以抑制毛刺 */
#define VOLTAGE_SAMPLE_COUNT 5                // 每轮采样次数，去极值平均以抑制毛刺
/** @brief 电压刷新周期 */
#define VOLTAGE_SAMPLE_INTERVAL_MS 1000       // 电压刷新周期
/** @brief 向外部进程发布 4G 信号百分比的状态文件。 */
#define MODEM_SIGNAL_STATUS_FILE "/tmp/4g_signal_strength"
#define MODEM_ICCID_STATUS_FILE "/tmp/4g_iccid"
#define MODEM_DIAL_STATUS_FILE "/tmp/4g_dial_state"
/** @brief 完整接收文件与临时分包文件的落盘目录。 */
#define FILE_RECEIVE_DIRECTORY "./received_files"
/** @brief 文件会话无有效活动的超时上限，单位为秒。 */
#define FILE_TRANSFER_TIMEOUT_SEC (5 * 60)
/** @brief 允许接收的最大文件字节数。 */
#define FILE_MAX_SIZE (64U * 1024U * 1024U)
/** @brief 协议 BIN 文件类型编号。 */
#define FILE_TYPE_BIN 3
/** @brief 文件处理成功状态码 0x0000。 */
#define FILE_STATUS_SUCCESS 0x0000
/** @brief 文件校验失败状态码 0xBBBB。 */
#define FILE_STATUS_CHECKSUM_ERROR 0xBBBB
/** @brief 文件缺包状态码 0xEEEE。 */
#define FILE_STATUS_INCOMPLETE 0xEEEE
/** @brief 文件超时或处理失败状态码 0xFFFF。 */
#define FILE_STATUS_TIMEOUT 0xFFFF
/** @brief D4H 文件名字段固定长度，单位为字节。 */
#define HTTP_FILE_NAME_LEN 64
/** @brief D4H 摘要字段固定长度，单位为字节。 */
#define HTTP_FILE_CHECKSUM_LEN 64
/** @brief D4H 除可变 URL 外的固定字段总字节数。 */
#define HTTP_FILE_FIXED_DATA_LEN (4 + HTTP_FILE_NAME_LEN + 4 + 1 + HTTP_FILE_CHECKSUM_LEN)
/** @brief HTTP 建链超时，单位为秒。 */
#define HTTP_CONNECT_TIMEOUT_SEC 15
/** @brief 单个 HTTP 下载任务的总超时，单位为秒。 */
#define HTTP_DOWNLOAD_TIMEOUT_SEC (5 * 60)

/// 外部全局变量（用于触发拍照）
extern volatile int g_photo_trigger_upload;
extern volatile int g_photo_upload_channel;
extern volatile int g_photo_upload_preset;
const size_t MessageHandler::PACKET_SIZE;

namespace
{

    /** @brief 转交 detached 下载线程持有的完整请求与完成回调。 */
    struct HttpDownloadTask
    {
        /// D4H 回调只负责把已校验的参数复制到任务；任务的所有权随后交给 detached
        /// 线程，线程结束前必须自行释放它，避免阻塞 UDP 分发线程。
        std::string file_name;
        uint32_t file_size;
        uint8_t checksum_method;
        std::vector<uint8_t> checksum;
        std::string download_path;
        std::string https_ca_file;
        MessageHandler::FileReceivedHandler completion_handler;
    };

    /** @brief libcurl 流式写盘、长度统计与摘要计算状态。 */
    struct CurlDownloadContext
    {
        /// libcurl 回调按已接收字节数顺序写入临时文件，同时更新摘要。
        /// expected_size 用于在回调层拒绝超出 D4H 声明大小的响应体。
        int file_fd;
        EVP_MD_CTX *digest_context;
        uint32_t expected_size;
        uint32_t received_size;
    };

    /*
     * @brief 确保文件接收目录存在，供临时落盘及最终发布使用。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool ensureFileReceiveDirectory();
    /*
     * @brief 在文件指定偏移完整写入一包数据，处理短写和 EINTR。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool writePacketAt(int fd, const uint8_t *data, size_t size, off_t offset);

    // 读取大端字节序的 32 位整数
    /**
     * @brief 读取大端字节序的 32 位整数
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @return 按大端解释的 32 位无符号整数。
     */
    uint32_t readBigEndian32(const uint8_t *data)
    {
        return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
               ((uint32_t)data[2] << 8) | (uint32_t)data[3];
    }

    // 读取小端字节序的 32 位整数
    /**
     * @brief 读取小端字节序的 32 位整数
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @return 按小端解释的 32 位无符号整数。
     */
    uint32_t readLittleEndian32(const uint8_t *data)
    {
        return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
               ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
    }

    // 解析协议中传入的文件名字段。
    // 该字段通常来自主站下发的文件名，格式比较脆弱：可能带尾部空格、NUL 填充，
    // 也可能被扩展为变长字段，因此这里会先裁掉尾部空白，再校验是否存在目录穿越
    // 或非 ASCII/非法字符，避免把恶意路径写到设备文件系统中。
    /**
     * @brief 解析协议中传入的文件名字段。
     * @param field 待解析、匹配或记录的文本/原始字段。
     * @param field_len 对应数据区的有效长度，单位为字节。
     * @param name 对象名称或网络接口名；调用方保证字符串有效。
     * @param error 诊断信息文本或接收错误说明的输出指针。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool parseIncomingFileName(const uint8_t *field, size_t field_len, std::string &name,
                               std::string *error = NULL)
    {
        // 字段为有长度的原始字节，先查找 NUL 和尾部填充，再拒绝空名称、目录穿越和非法字符；
        // 只把校验通过的名称交给落盘流程。
        if (error)
            error->clear();
        if (field == NULL)
        {
            if (error)
                *error = "missing filename field";
            return false;
        }
        size_t length = 0;
        while (length < field_len && field[length] != '\0')
            ++length;
        while (length > 0 && field[length - 1] == ' ')
            --length;
        if (length == 0)
        {
            if (error)
                *error = "empty filename";
            return false;
        }

        name.assign(reinterpret_cast<const char *>(field), length);
        if (name == "." || name == ".." || name.find("..") != std::string::npos)
        {
            if (error)
                *error = "parent directory component is not allowed";
            return false;
        }
        for (size_t i = 0; i < name.size(); ++i)
        {
            const unsigned char ch = (unsigned char)name[i];
            if (!(std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-' ||
                  ch == '(' || ch == ')'))
            {
                if (error)
                {
                    char detail[64];
                    (void)snprintf(detail, sizeof(detail),
                                   "unsupported filename byte 0x%02X at offset %zu", ch, i);
                    *error = detail;
                }
                return false;
            }
        }
        return true;
    }

    // 解析 HTTP 文件下载命令中的 URL 字段。
    // 主站可能把 URL 以变长字段或补齐空字符的方式发来，而我们不能直接用 C 字符串 API
    // 盲目读取，需要先剔除末尾 NUL/空格填充，再做 ASCII 判断和安全过滤，确保下载逻辑
    // 只接受可控、可写入的合法 URL。这个步骤是防止远程命令造成任意地址访问的关键。
    /**
     * @brief 解析 HTTP 文件下载命令中的 URL 字段。
     * @param field 待解析、匹配或记录的文本/原始字段。
     * @param field_len 对应数据区的有效长度，单位为字节。
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param padding_bytes 输出 URL 主机是否被替换或尾部填充字节数量。
     * @param error 诊断信息文本或接收错误说明的输出指针。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool parseAsciiDownloadPath(const uint8_t *field, size_t field_len, std::string &path,
                                size_t *padding_bytes = NULL, std::string *error = NULL)
    {
        // 先按字段长度剥离尾部 NUL/空格，再拒绝内嵌 NUL、控制字符及不支持的文本；
        // 避免定长协议字段被 C 字符串函数越界读取。
        path.clear();
        if (padding_bytes)
            *padding_bytes = 0;
        if (error)
            error->clear();
        if (field == NULL || field_len == 0)
        {
            if (error)
                *error = "empty URL field";
            return false;
        }

        size_t length = field_len;
        while (length > 0 && (field[length - 1] == '\0' || field[length - 1] == ' '))
            --length;
        if (padding_bytes)
            *padding_bytes = field_len - length;
        if (length == 0)
        {
            if (error)
                *error = "empty URL after trimming trailing padding";
            return false;
        }

        for (size_t i = 0; i < length; ++i)
        {
            if (field[i] < 0x20 || field[i] > 0x7E)
            {
                if (error)
                {
                    char detail[64];
                    (void)snprintf(detail, sizeof(detail),
                                   "non-ASCII URL byte 0x%02X at offset %zu", field[i], i);
                    *error = detail;
                }
                return false;
            }
        }
        path.assign(reinterpret_cast<const char *>(field), length);
        return true;
    }

    /**
     * @brief 将定长原始字段转换为适合诊断日志的可读表示。
     * @param field 待解析、匹配或记录的文本/原始字段。
     * @param field_len 对应数据区的有效长度，单位为字节。
     * @return 返回 text。
     */
    std::string formatRawFieldForLog(const uint8_t *field, size_t field_len)
    {
        // 逐字节保留可打印 ASCII，将 NUL 和不可打印内容编码为可见形式；
        // 日志长度受字段长度限制，不依赖原始字段存在终止符。
        static const char hex[] = "0123456789ABCDEF";
        std::string text;
        text.reserve(field_len);
        for (size_t i = 0; field != NULL && i < field_len; ++i)
        {
            const uint8_t ch = field[i];
            if (ch >= 0x20 && ch <= 0x7E && ch != '\\' && ch != '"')
            {
                text.push_back((char)ch);
            }
            else if (ch == '\\' || ch == '"')
            {
                text.push_back('\\');
                text.push_back((char)ch);
            }
            else
            {
                text.append("\\x");
                text.push_back(hex[ch >> 4]);
                text.push_back(hex[ch & 0x0F]);
            }
        }
        return text;
    }

    /**
     * @brief 判断下载 URL 主机是否为本地回环地址。
     * @param host IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool isLoopbackDownloadHost(const std::string &host)
    {
        std::string normalized(host);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                       [](unsigned char ch) { return (char)std::tolower(ch); });
        if (normalized == "localhost" || normalized == "localhost." ||
            normalized == "::1" || normalized == "[::1]")
            return true;
        return normalized.compare(0, 4, "127.") == 0;
    }

    /**
     * @brief URL 由 libcurl 的 URL API 解析，避免用字符串拼接处理端口、路径和查询参数。
     * @param original_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     * @param resolved_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @param host_rewritten 输出 URL 主机是否被替换或尾部填充字节数量。
     * @param error 诊断信息文本或接收错误说明的输出指针。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool resolveDownloadUrl(const std::string &original_url, const struct sockaddr_in *src,
                            std::string &resolved_url, bool &host_rewritten,
                            std::string *error = NULL)
    {
        // URL 由 libcurl 的 URL API 解析，避免用字符串拼接处理端口、路径和查询参数。
        // 主站在设备侧不可达时常下发 localhost/127.0.0.0/8；这类地址替换为 D4H
        // UDP 报文来源地址，但保留原端口、路径和查询参数。其他主机保持原样。
        resolved_url.clear();
        host_rewritten = false;
        if (error)
            error->clear();
        CURLU *url = curl_url();
        if (!url)
        {
            if (error)
                *error = "cannot allocate libcurl URL handle";
            return false;
        }

        char *scheme = NULL;
        char *host = NULL;
        char *full_url = NULL;
        std::string parse_error;
        CURLUcode result = curl_url_set(url, CURLUPART_URL, original_url.c_str(),
                                        CURLU_DISALLOW_USER);
        if (result != CURLUE_OK)
            parse_error = std::string("URL parse failed: ") + curl_url_strerror(result);
        if (result == CURLUE_OK)
        {
            result = curl_url_get(url, CURLUPART_SCHEME, &scheme, 0);
            if (result != CURLUE_OK)
                parse_error = std::string("scheme parse failed: ") + curl_url_strerror(result);
        }
        if (result == CURLUE_OK &&
            (!scheme || (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0)))
        {
            result = CURLUE_UNSUPPORTED_SCHEME;
            parse_error = std::string("scheme is not allowed: ") +
                          (scheme ? scheme : "<missing>");
        }
        if (result == CURLUE_OK)
        {
            result = curl_url_get(url, CURLUPART_HOST, &host, 0);
            if (result != CURLUE_OK)
                parse_error = std::string("host parse failed: ") + curl_url_strerror(result);
        }

        if (result == CURLUE_OK && host && isLoopbackDownloadHost(host))
        {
            char peer_ip[INET_ADDRSTRLEN] = {0};
            if (!src || src->sin_family != AF_INET ||
                !inet_ntop(AF_INET, &src->sin_addr, peer_ip, sizeof(peer_ip)))
            {
                result = CURLUE_BAD_HOSTNAME;
                parse_error = "cannot resolve loopback URL without an IPv4 packet source";
            }
            else
            {
                result = curl_url_set(url, CURLUPART_HOST, peer_ip, 0);
                host_rewritten = result == CURLUE_OK;
                if (result != CURLUE_OK)
                    parse_error = std::string("host replacement failed: ") +
                                  curl_url_strerror(result);
            }
        }
        if (result == CURLUE_OK)
        {
            result = curl_url_get(url, CURLUPART_URL, &full_url, CURLU_NO_DEFAULT_PORT);
            if (result != CURLUE_OK)
                parse_error = std::string("URL reconstruction failed: ") +
                              curl_url_strerror(result);
        }
        if (result == CURLUE_OK && full_url)
            resolved_url.assign(full_url);

        curl_free(full_url);
        curl_free(host);
        curl_free(scheme);
        curl_url_cleanup(url);
        if (result != CURLUE_OK && error)
            *error = parse_error.empty() ? curl_url_strerror(result) : parse_error;
        return result == CURLUE_OK && !resolved_url.empty();
    }

    pthread_once_t curl_init_once = PTHREAD_ONCE_INIT;
    CURLcode curl_init_result = CURLE_FAILED_INIT;

    /**
     * @brief curl_global_init 只能执行一次。除了初始化全局状态，这里还提前确认构建出的
     */
    void initializeCurl()
    {
        // curl_global_init 只能执行一次。除了初始化全局状态，这里还提前确认构建出的
        // libcurl 同时支持 SSL 和 HTTPS，避免收到 D4H 后才在线程中发现能力缺失。
        curl_init_result = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (curl_init_result != CURLE_OK)
        {
            fprintf(stderr, "[curl] global initialization failed: %s\n",
                    curl_easy_strerror(curl_init_result));
            return;
        }

        const curl_version_info_data *info = curl_version_info(CURLVERSION_NOW);
        bool has_https = false;
        if (info && info->protocols)
        {
            for (const char *const *protocol = info->protocols; *protocol; ++protocol)
            {
                if (strcmp(*protocol, "https") == 0)
                {
                    has_https = true;
                    break;
                }
            }
        }
        const bool has_ssl = info && (info->features & CURL_VERSION_SSL) != 0;
        fprintf(stderr, "[curl] version=%s, SSL=%s, HTTPS=%s, backend=%s\n",
                info && info->version ? info->version : "unknown",
                has_ssl ? "yes" : "no", has_https ? "yes" : "no",
                info && info->ssl_version ? info->ssl_version : "none");
        fprintf(stderr, "[curl] CAfile=%s, CApath=%s\n",
                info && info->cainfo ? info->cainfo : "<OpenSSL default>",
                info && info->capath ? info->capath : "<OpenSSL default>");
        if (!has_ssl || !has_https)
        {
            fprintf(stderr, "[curl] HTTPS support is required for D4H downloads\n");
            curl_init_result = CURLE_UNSUPPORTED_PROTOCOL;
        }
    }

    /**
     * @brief libcurl 要求回调返回实际消费的字节数；返回 0 会中止下载。先检查大小上限，
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param element_size libcurl 回调提供的元素数量及单元素字节数。
     * @param element_count libcurl 回调提供的元素数量及单元素字节数。
     * @param user_data 回调上下文指针；不转移对象所有权。
     * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
     */
    size_t writeCurlDownloadData(char *data, size_t element_size, size_t element_count,
                                 void *user_data)
    {
        // libcurl 要求回调返回实际消费的字节数；返回 0 会中止下载。先检查大小上限，
        // 再写盘并更新摘要，只有三步都成功后才推进 received_size。
        CurlDownloadContext *context = static_cast<CurlDownloadContext *>(user_data);
        if (element_size != 0 && element_count > SIZE_MAX / element_size)
            return 0;
        const size_t size = element_size * element_count;
        if (size > context->expected_size - context->received_size ||
            !writePacketAt(context->file_fd, reinterpret_cast<const uint8_t *>(data), size,
                           (off_t)context->received_size) ||
            EVP_DigestUpdate(context->digest_context, data, size) != 1)
            return 0;
        context->received_size += (uint32_t)size;
        return size;
    }

    /**
     * @brief 下载阶段只操作隐藏临时文件。HTTP 状态、接收长度、摘要和 fsync 全部通过后，
     * @param task 后台下载任务或 NPU 任务上下文，所有权由调用路径约定。
     * @param temporary_path 文件或目录路径；具体用途见函数说明。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool downloadHttpFile(const HttpDownloadTask &task, const std::string &temporary_path)
    {
        // 下载阶段只操作隐藏临时文件。HTTP 状态、接收长度、摘要和 fsync 全部通过后，
        // 调用方才会把它 rename 为正式文件；任一步失败都会删除临时文件。
        const bool is_https = task.download_path.compare(0, 8, "https://") == 0;
        if (!is_https && task.download_path.compare(0, 7, "http://") != 0)
            return false;
        pthread_once(&curl_init_once, initializeCurl);
        if (curl_init_result != CURLE_OK)
            return false;

        const int file_fd = open(temporary_path.c_str(),
                                 O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (file_fd < 0)
        {
            fprintf(stderr, "[D4H] cannot create temporary file %s: %s\n",
                    temporary_path.c_str(), strerror(errno));
            return false;
        }
        const EVP_MD *digest = task.checksum_method == 0 ? EVP_md5() : EVP_sha256();
        EVP_MD_CTX *digest_context = EVP_MD_CTX_new();
        CURL *curl = curl_easy_init();
        CurlDownloadContext context = {file_fd, digest_context, task.file_size, 0};
        bool ok = digest_context && curl &&
                  EVP_DigestInit_ex(digest_context, digest, NULL) == 1;
        if (!ok)
            fprintf(stderr, "[D4H] failed to initialize curl or %s digest\n",
                    task.checksum_method == 0 ? "MD5" : "SHA-256");
        if (ok)
        {
            // 禁止重定向到其他协议，并限制跳转次数和总时长；写回调负责将响应体限制
            // 在 D4H 声明的 file_size 以内，同时计算与报文相同的 MD5/SHA-256 摘要。
            fprintf(stderr, "[D4H] download start: url=%s, expected=%u, temp=%s\n",
                    task.download_path.c_str(), task.file_size, temporary_path.c_str());
            curl_easy_setopt(curl, CURLOPT_URL, task.download_path.c_str());
            curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
            curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
            // 当前版本为兼容现场自签名证书保留关闭证书链/主机名校验的配置；HTTPS
            // 传输仍会记录 TLS 验证结果，但不能仅凭该结果证明服务端身份。
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            CURLcode ca_result = CURLE_OK;
            if (is_https && !task.https_ca_file.empty())
            {
                ca_result = curl_easy_setopt(curl, CURLOPT_CAINFO,
                                             task.https_ca_file.c_str());
                fprintf(stderr, "[D4H] HTTPS CA: %s\n", task.https_ca_file.c_str());
            }
            else if (is_https)
            {
                fprintf(stderr, "[D4H] HTTPS CA: OpenSSL default trust store\n");
            }
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)HTTP_CONNECT_TIMEOUT_SEC);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)HTTP_DOWNLOAD_TIMEOUT_SEC);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "dxzh_qnq/1.0");
            curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)task.file_size);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCurlDownloadData);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &context);
            const CURLcode result = ca_result == CURLE_OK
                                        ? curl_easy_perform(curl)
                                        : ca_result;
            long response_code = 0;
            long tls_verify_result = 0;
            char *effective_url = NULL;
            (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
            (void)curl_easy_getinfo(curl, CURLINFO_SSL_VERIFYRESULT, &tls_verify_result);
            (void)curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective_url);
            if (is_https)
            {
                const char *tls_verify_text =
                    X509_verify_cert_error_string(tls_verify_result);
                fprintf(stderr,
                        "[D4H] download response: url=%s, HTTP=%ld, received=%u/%u, "
                        "TLS_verify=%ld (%s)\n",
                        effective_url ? effective_url : task.download_path.c_str(), response_code,
                        context.received_size, task.file_size, tls_verify_result,
                        tls_verify_text ? tls_verify_text : "unknown");
            }
            else
                fprintf(stderr,
                        "[D4H] download response: url=%s, HTTP=%ld, received=%u/%u\n",
                        effective_url ? effective_url : task.download_path.c_str(), response_code,
                        context.received_size, task.file_size);
            if (result != CURLE_OK || response_code != 200)
            {
                fprintf(stderr, "[D4H] curl failed: url=%s, error=%s, HTTP=%ld\n",
                        effective_url ? effective_url : task.download_path.c_str(),
                        curl_easy_strerror(result), response_code);
                ok = false;
            }
        }

        unsigned char actual_digest[EVP_MAX_MD_SIZE];
        unsigned int actual_digest_size = 0;
        // HTTP 请求成功不代表文件可用，还必须检查精确长度、摘要和落盘持久化结果。
        if (ok && context.received_size != task.file_size)
        {
            fprintf(stderr, "[D4H] size mismatch: received=%u, expected=%u\n",
                    context.received_size, task.file_size);
            ok = false;
        }
        if (ok && EVP_DigestFinal_ex(digest_context, actual_digest, &actual_digest_size) != 1)
        {
            fprintf(stderr, "[D4H] failed to finalize file digest\n");
            ok = false;
        }
        if (ok && (actual_digest_size > task.checksum.size() ||
                   memcmp(actual_digest, task.checksum.data(), actual_digest_size) != 0))
        {
            fprintf(stderr, "[D4H] %s checksum mismatch\n",
                    task.checksum_method == 0 ? "MD5" : "SHA-256");
            ok = false;
        }
        if (ok && fsync(file_fd) != 0)
        {
            fprintf(stderr, "[D4H] fsync failed for %s: %s\n",
                    temporary_path.c_str(), strerror(errno));
            ok = false;
        }
        if (ok)
            fprintf(stderr, "[D4H] download verified: size=%u, checksum=%s\n",
                    context.received_size, task.checksum_method == 0 ? "MD5" : "SHA-256");

        curl_easy_cleanup(curl);
        EVP_MD_CTX_free(digest_context);
        if (close(file_fd) != 0)
            ok = false;
        if (!ok)
            unlink(temporary_path.c_str());
        return ok;
    }

    // HTTP 文件下载的独立线程入口。
    // 这里把下载、校验和回调全部拆到后台线程中，避免阻塞 UDP 协议主循环；
    // 同时通过临时文件 + 最终 rename 的方式避免下载失败时污染正式文件路径。
    /**
     * @brief HTTP 文件下载的独立线程入口。
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    void *processHttpDownload(void *arg)
    {
        // D4H 没有 F2H 式的最终应答：任务状态通过日志和 FileReceivedHandler 体现。
        // 因此这里负责完整收尾，包括目录创建、临时文件命名、原子发布和业务处理回调。
        HttpDownloadTask *task = static_cast<HttpDownloadTask *>(arg);
        const std::string final_path = std::string(FILE_RECEIVE_DIRECTORY) + "/" + task->file_name;
        static std::atomic<unsigned long> temporary_sequence(0);
        char suffix[64];
        (void)snprintf(suffix, sizeof(suffix), ".http.part.%ld.%lu",
                       (long)getpid(), temporary_sequence.fetch_add(1));
        const std::string temporary_path = std::string(FILE_RECEIVE_DIRECTORY) + "/." +
                                           task->file_name + suffix;

        uint16_t status = FILE_STATUS_TIMEOUT;
        if (ensureFileReceiveDirectory() && downloadHttpFile(*task, temporary_path))
        {
            if (rename(temporary_path.c_str(), final_path.c_str()) == 0)
            {
                status = FILE_STATUS_SUCCESS;
                if (task->completion_handler)
                {
                    try
                    {
                        status = task->completion_handler(task->file_name, final_path, FILE_TYPE_BIN);
                    }
                    catch (...)
                    {
                        status = FILE_STATUS_TIMEOUT;
                    }
                }
            }
            else
            {
                unlink(temporary_path.c_str());
            }
        }
        fprintf(stderr, "[D4H] download finished: name=%s, status=%04X, target=%s\n",
                task->file_name.c_str(), status, final_path.c_str());
        delete task;
        return NULL;
    }

    /**
     * @brief 使用 detached 线程让 UDP 回调快速返回；创建失败时由调用方释放 task，创建成功
     * @param task 后台下载任务或 NPU 任务上下文，所有权由调用路径约定。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool startHttpDownload(HttpDownloadTask *task)
    {
        // 使用 detached 线程让 UDP 回调快速返回；创建失败时由调用方释放 task，创建成功
        // 后 task 的生命周期转移给 processHttpDownload。
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0)
            return false;
        const int detach_error = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        const int create_error = detach_error == 0
                                     ? pthread_create(&thread, &attributes,
                                                      processHttpDownload, task)
                                     : detach_error;
        pthread_attr_destroy(&attributes);
        return create_error == 0;
    }

    // 文件传输状态机
    /**
     * @brief 确保文件接收目录存在，供临时落盘及最终发布使用。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool ensureFileReceiveDirectory()
    {
        struct stat st;
        if (stat(FILE_RECEIVE_DIRECTORY, &st) == 0)
            return S_ISDIR(st.st_mode);
        if (errno != ENOENT)
            return false;
        return mkdir(FILE_RECEIVE_DIRECTORY, 0750) == 0 || errno == EEXIST;
    }

    // 文件传输状态机
    /**
     * @brief 在文件指定偏移完整写入一包数据，处理短写和 EINTR。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     * @param offset 数据起始偏移，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool writePacketAt(int fd, const uint8_t *data, size_t size, off_t offset)
    {
        // pwrite 使用显式文件偏移，分包乱序不会改变其他包的写入位置；
        // 遇到短写推进偏移，EINTR 保留进度重试。
        size_t written = 0;
        while (written < size)
        {
            const ssize_t count = pwrite(fd, data + written, size - written,
                                         offset + (off_t)written);
            if (count > 0)
            {
                written += (size_t)count;
                continue;
            }
            if (count < 0 && errno == EINTR)
                continue;
            return false;
        }
        return true;
    }

    // 将文件描述符的内容恢复到指定路径，确保数据完整性。
    /**
     * @brief 将文件描述符的内容恢复到指定路径，确保数据完整性。
     * @param source_fd 借用的源文件描述符，函数不取得其所有权。
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param file_size 声明的文件总长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool restoreFilePathFromFd(int source_fd, const std::string &path, uint32_t file_size)
    {
        // 从已保留的文件描述符重新复制已声明长度的数据到目标路径；
        // 每次读写都检查进度，最后关闭目标描述符并报告恢复结果。
        int destination_fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (destination_fd < 0)
            return false;

        std::vector<uint8_t> buffer(64 * 1024);
        uint64_t offset = 0;
        bool ok = true;
        while (offset < file_size)
        {
            const size_t chunk_size = (size_t)std::min<uint64_t>(buffer.size(), file_size - offset);
            ssize_t count;
            do
            {
                count = pread(source_fd, buffer.data(), chunk_size, (off_t)offset);
            } while (count < 0 && errno == EINTR);
            if (count <= 0 ||
                !writePacketAt(destination_fd, buffer.data(), (size_t)count, (off_t)offset))
            {
                ok = false;
                break;
            }
            offset += (uint64_t)count;
        }
        if (ok && fsync(destination_fd) != 0)
            ok = false;
        if (close(destination_fd) != 0)
            ok = false;
        if (!ok)
            unlink(path.c_str());
        return ok;
    }

    // 将文件描述符的内容恢复到指定路径，确保数据完整性。
    /**
     * @brief 把最近的 4G 信号百分比发布到状态文件。
     * @param percent 信号强度百分比，正常范围为 0~100。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool publishModemStatus(const char *path, const char *value)
    {
        // 将百分比格式化为状态文件内容，通过临时文件和 rename 发布，避免读取者看到半写结果；
        // 非法信号使用约定的无效状态。
        char temporary_path[128];
        (void)snprintf(temporary_path, sizeof(temporary_path), "%s.XXXXXX", path);

        const int fd = mkstemp(temporary_path);
        FILE *file = fd >= 0 ? fdopen(fd, "w") : nullptr;
        if (!file)
        {
            if (fd >= 0)
            {
                close(fd);
                unlink(temporary_path);
            }
            fprintf(stderr, "[4G] cannot open status file %s: %s\n",
                    temporary_path, strerror(errno));
            return false;
        }

        if (fchmod(fd, 0644) != 0 || fprintf(file, "%s\n", value) < 0 ||
            fflush(file) != 0 || fsync(fd) != 0)
        {
            fprintf(stderr, "[4G] cannot write status file %s: %s\n",
                    temporary_path, strerror(errno));
            fclose(file);
            unlink(temporary_path);
            return false;
        }
        if (fclose(file) != 0)
        {
            fprintf(stderr, "[4G] cannot close status file %s: %s\n",
                    temporary_path, strerror(errno));
            unlink(temporary_path);
            return false;
        }
        if (rename(temporary_path, path) != 0)
        {
            fprintf(stderr, "[4G] cannot publish status file %s: %s\n",
                    path, strerror(errno));
            unlink(temporary_path);
            return false;
        }
        return true;
    }

    bool publishModemSignalStrength(int percent)
    {
        return publishModemStatus(MODEM_SIGNAL_STATUS_FILE, std::to_string(percent).c_str());
    }

    // 获取单调时间（毫秒），用于计算超时和间隔。
    /**
     * @brief 获取单调时间（毫秒），用于计算超时和间隔。
     * @return 返回 (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL。
     */
    uint64_t monotonicMilliseconds()
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }

    // 打开调制解调器串口并配置波特率等参数。
    /**
     * @brief 打开调制解调器串口并配置波特率等参数。
     * @param device Linux 设备节点路径。
     * @return 有效文件描述符（非负值）；失败返回 -1，由调用者在使用后关闭。
     */
    int openModemSerial(const char *device)
    {
        // 以非阻塞方式打开 AT 串口，设置原始 115200 8N1 并清空旧输入；
        // 配置失败时关闭描述符且保留 errno。
        int fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            return -1;

        struct termios tty;
        if (tcgetattr(fd, &tty) != 0)
        {
            int saved_errno = errno;
            close(fd);
            errno = saved_errno;
            return -1;
        }
        cfmakeraw(&tty);
        cfsetispeed(&tty, B115200);
        cfsetospeed(&tty, B115200);
        tty.c_cflag &= ~(CSIZE | CSTOPB | PARENB | CRTSCTS);
        tty.c_cflag |= CS8 | CLOCAL | CREAD;
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &tty) != 0)
        {
            int saved_errno = errno;
            close(fd);
            errno = saved_errno;
            return -1;
        }
        tcflush(fd, TCIOFLUSH);
        return fd;
    }

    /**
     * @brief 向调制解调器查询 AT+CSQ 并解析 RSSI。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @param rssi 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
     * @return 0 表示成功；非 0 表示串口通信或响应解析失败。
     */
    int queryModemCsq(int fd, int *rssi)
    {
        // 清理旧响应后发送 AT+CSQ，按单调时钟限制响应等待；
        // 累积文本并解析 +CSQ 数值，错误、超时或不完整响应均失败。
        static const char command[] = "AT+CSQ\r";
        char response[256];
        size_t response_len = 0;
        const uint64_t deadline = monotonicMilliseconds() + MODEM_AT_TIMEOUT_MS;

        if (!rssi)
            return -1;
        tcflush(fd, TCIFLUSH);
        if (write(fd, command, sizeof(command) - 1) != (ssize_t)(sizeof(command) - 1))
            return -1;

        while (response_len + 1 < sizeof(response))
        {
            const uint64_t current_ms = monotonicMilliseconds();
            if (current_ms >= deadline)
                break;

            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(fd, &read_fds);
            const uint64_t remaining_ms = deadline - current_ms;
            struct timeval timeout;
            timeout.tv_sec = (time_t)(remaining_ms / 1000);
            timeout.tv_usec = (suseconds_t)((remaining_ms % 1000) * 1000);
            int ready = select(fd + 1, &read_fds, NULL, NULL, &timeout);
            if (ready < 0)
            {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            if (ready == 0)
                break;

            ssize_t count = read(fd, response + response_len, sizeof(response) - response_len - 1);
            if (count > 0)
            {
                response_len += (size_t)count;
                response[response_len] = '\0';
                const char *csq = strstr(response, "+CSQ:");
                int parsed_rssi = -1;
                int ber = -1;
                if (csq && sscanf(csq, "+CSQ: %d,%d", &parsed_rssi, &ber) == 2)
                {
                    if ((parsed_rssi >= 0 && parsed_rssi <= 31) || parsed_rssi == 99)
                    {
                        *rssi = parsed_rssi;
                        return 0;
                    }
                    return -1;
                }
                continue;
            }
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                continue;
            return -1;
        }
        return -1;
    }

    /**
     * @brief 从 AT 响应中提取有效 ICCID 数字串。
     * @param response 待解析、匹配或记录的文本/原始字段。
     * @param iccid 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param iccid_size 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool extractModemIccid(const char *response, char *iccid, size_t iccid_size)
    {
        // 跳过响应中的非数字内容，只复制符合长度边界的 ICCID 数字串；
        // 输出容量不足或没有有效号码时拒绝结果。
        if (!response || !iccid || iccid_size == 0)
            return false;

        const char *cursor = response;
        while (*cursor)
        {
            while (*cursor && !std::isdigit((unsigned char)*cursor))
                ++cursor;
            const char *digits = cursor;
            while (*cursor && std::isdigit((unsigned char)*cursor))
                ++cursor;
            const size_t digit_count = (size_t)(cursor - digits);
            if (digit_count >= 18 && digit_count <= 22 && digit_count < iccid_size)
            {
                memcpy(iccid, digits, digit_count);
                iccid[digit_count] = '\0';
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 发送指定 ICCID 查询命令并解析返回文本。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @param command AT 命令文本，末尾结束符由串口查询流程处理。
     * @param iccid 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param iccid_size 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 0 表示成功；非 0 表示串口通信或 ICCID 解析失败。
     */
    int queryModemIccidCommand(int fd, const char *command, char *iccid, size_t iccid_size)
    {
        // 发送指定 AT 查询命令并在有限时间内累积串口响应；
        // 遇到成功结束标记后提取 ICCID，串口错误或响应错误时返回失败。
        char response[512] = {0};
        size_t response_len = 0;
        const uint64_t deadline = monotonicMilliseconds() + MODEM_AT_TIMEOUT_MS;

        if (!command || !iccid || iccid_size == 0)
            return -1;
        tcflush(fd, TCIFLUSH);
        const size_t command_len = strlen(command);
        if (write(fd, command, command_len) != (ssize_t)command_len)
            return -1;

        while (response_len + 1 < sizeof(response))
        {
            const uint64_t current_ms = monotonicMilliseconds();
            if (current_ms >= deadline)
                break;

            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(fd, &read_fds);
            const uint64_t remaining_ms = deadline - current_ms;
            struct timeval timeout;
            timeout.tv_sec = (time_t)(remaining_ms / 1000);
            timeout.tv_usec = (suseconds_t)((remaining_ms % 1000) * 1000);
            const int ready = select(fd + 1, &read_fds, NULL, NULL, &timeout);
            if (ready < 0)
            {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            if (ready == 0)
                break;

            const ssize_t count = read(fd, response + response_len,
                                       sizeof(response) - response_len - 1);
            if (count > 0)
            {
                response_len += (size_t)count;
                response[response_len] = '\0';
                if (extractModemIccid(response, iccid, iccid_size))
                    return 0;
                if (strstr(response, "ERROR"))
                    return -1;
                continue;
            }
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                continue;
            return -1;
        }
        return -1;
    }

    /**
     * @brief 依次尝试兼容的 AT 命令获取 SIM ICCID。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @param iccid 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param iccid_size 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
     * @return 0 表示成功；非 0 表示所有兼容查询均失败。
     */
    int queryModemIccid(int fd, char *iccid, size_t iccid_size)
    {
        if (queryModemIccidCommand(fd, "AT+CCID\r", iccid, iccid_size) == 0)
            return 0;
        return queryModemIccidCommand(fd, "AT+ICCID\r", iccid, iccid_size);
    }

} // namespace

/*
 * @brief 初始化 MessageHandler 的状态和资源句柄；实际资源申请由后续初始化接口完成。
 */
MessageHandler::MessageHandler(UdpComm &udp)
    : udp_(udp),
      audio_broadcast_([this](uint8_t channel, uint16_t result, uint32_t ssrc) {
          sendAudioResult(CTRL_START_AUDIO, channel, result, ssrc);
      }),
      hello_confirmed_(false),
      time_synced_(false),
      time_sync_request_pending_(false),
      signal_strength_(0),
      battery_voltage_(VOLTAGE_INVALID_DECIVOLTS),
      battery_voltage_centivolts_(VOLTAGE_INVALID_CENTIVOLTS),
      heartbeat_interval_minutes_(1),
      signal_valid_(false),
      signal_monitor_stop_(false),
      signal_monitor_thread_(),
      signal_monitor_started_(false),
      voltage_valid_(false),
      voltage_monitor_stop_(false),
      voltage_initial_ready_(false),
      voltage_monitor_thread_(),
      voltage_monitor_started_(false),
      voltage_i2c_device_("/dev/i2c-7"),
      voltage_i2c_address_(0x48),
      protocol_timer_stop_(false),
      protocol_timer_thread_(),
      protocol_timer_started_(false),
      iccid_query_completed_(false),
      signal_serial_device_("/dev/ttyUSB0"),
      heartbeat_response_pending_(false),
      config_file_path_(default_config::path(default_config::File::Device)),
      photo_channel_(1),
      photo_state_(PHOTO_IDLE),
      photo_upload_channel_(0),
      photo_upload_preset_(0),
      total_packets_(0),
      current_packet_index_(0),
      photo_retry_count_(0),
      photo_84h_retry_count_(0),
      ai_alarm_pending_(false),
      ai_alarm_payload_(),
      ai_alarm_image_path_(),
      ai_alarm_last_send_time_(),
      ai_alarm_retry_count_(0)
{
    // 把共享 UDP 引用和广播错误回调绑定到本实例；
    // 随后将各状态机、监测标志、文件句柄和互斥量初始化为空闲状态，避免启动前误判活动会话。
    auto now = std::chrono::steady_clock::now();
    last_hello_send_time_ = now;
    last_time_sync_request_time_ = now;
    last_heartbeat_send_time_ = now;
    last_periodic_photo_time_ = now;
    pthread_mutex_init(&time_sync_mutex_, NULL);
    pthread_mutex_init(&heartbeat_mutex_, NULL);
    pthread_mutex_init(&protocol_mutex_, NULL);
    pthread_mutex_init(&file_transfer_mutex_, NULL);
    pthread_mutex_init(&ai_alarm_mutex_, NULL);
    pthread_mutex_init(&video_mutex_, NULL);
    incoming_file_.active = false;
    incoming_file_.file_type = 0;
    incoming_file_.file_size = 0;
    incoming_file_.total_packets = 0;
    incoming_file_.received_packet_count = 0;
    incoming_file_.duplicate_packet_count = 0;
    incoming_file_.packet_number_order_known = false;
    incoming_file_.packet_number_little_endian = false;
    incoming_file_.fd = -1;
    video_state_.active = false;
    video_state_.channel = 0;
    video_state_.stream_type = 0;
    video_state_.protocol = 0;
    video_state_.dest_ip = 0;
    video_state_.dest_port = 0;
    video_state_.ssrc = 0;
    memset(last_heartbeat_data_, 0, sizeof(last_heartbeat_data_));
    memset(photo_time_, 0, sizeof(photo_time_));
    memset(photo_84h_payload_, 0, sizeof(photo_84h_payload_));
    memset(ai_alarm_ack_key_, 0, sizeof(ai_alarm_ack_key_));
    setDefaultConfig();
    heartbeat_interval_minutes_.store(config_.heartbeat_interval);
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
MessageHandler::~MessageHandler()
{
    stopProtocolTimer();
    stopSignalMonitor();
    stopVoltageMonitor();
    // 回调捕获 this；先停止 UDP 分发线程，避免退出时仍访问已析构对象。
    udp_.stopListen();
    audio_broadcast_.shutdown();
    udp_.unregisterHandler(CTRL_START_AUDIO);
    udp_.unregisterHandler(CTRL_STOP_AUDIO);
    udp_.unregisterHandler(CTRL_HELLO);
    udp_.unregisterHandler(CTRL_TIME_SYNC);
    udp_.unregisterHandler(CTRL_SET_PASSWORD);
    udp_.unregisterHandler(CTRL_CONFIG);
    udp_.unregisterHandler(CTRL_HEARTBEAT);
    udp_.unregisterHandler(CTRL_RESTART);
    udp_.unregisterHandler(CTRL_PHOTO_SCHEDULE);
    udp_.unregisterHandler(CTRL_PHOTO_REQUEST);
    udp_.unregisterHandler(CTRL_PHOTO_UPLOAD);
    udp_.unregisterHandler(CTRL_PHOTO_END);
    udp_.unregisterHandler(CTRL_PHOTO_RETRANSMIT);
    udp_.unregisterHandler(CTRL_AI_ALARM_REPORT);
    udp_.unregisterHandler(CTRL_AI_ALARM_ACK);
    udp_.unregisterHandler(CTRL_START_VIDEO);
    udp_.unregisterHandler(CTRL_STOP_VIDEO);
    udp_.unregisterHandler(CTRL_HTTP_FILE_DOWNLOAD);
    udp_.unregisterHandler(CTRL_FILE_START);
    udp_.unregisterHandler(CTRL_FILE_DATA);
    udp_.unregisterHandler(CTRL_FILE_END);
    pthread_mutex_lock(&file_transfer_mutex_);
    resetIncomingFileLocked(true);
    pthread_mutex_unlock(&file_transfer_mutex_);
    pthread_mutex_destroy(&time_sync_mutex_);
    pthread_mutex_destroy(&heartbeat_mutex_);
    pthread_mutex_destroy(&protocol_mutex_);
    pthread_mutex_destroy(&file_transfer_mutex_);
    pthread_mutex_destroy(&ai_alarm_mutex_);
    pthread_mutex_destroy(&video_mutex_);
}

// ==================== 配置管理 ====================

/*
 * @brief 配置管理
 */
void MessageHandler::setDefaultConfig()
{
    config_.password = "1234";
    config_.heartbeat_interval = 1;
    config_.collect_interval = 20;
    config_.sleep_duration = 0;
    config_.online_duration = 5;
    config_.restart_day = 0;
    config_.restart_hour = 0;
    config_.restart_minute = 0;
    config_.cipher = "1234";
    config_.https_ca_file.clear();
    photo_channel_ = 1;
    photo_schedule_.clear();
}

/*
 * @brief 加载配置
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::loadConfig(const std::string &path)
{
    // 先以当前默认值建立候选配置，再按关键字覆盖已识别字段；
    // 文件读完后提交配置，避免每读取一行就改变正在使用的对象。
    std::ifstream file(path);
    if (!file.is_open())
    {
        return false;
    }

    DeviceConfig cfg = config_;
    std::string line, key, value;
    while (std::getline(file, line))
    {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream iss(line);
        if (!(iss >> key >> value))
            continue;
        if (key == "password")
            cfg.password = value.substr(0, 4);
        else if (key == "heartbeat_interval")
            cfg.heartbeat_interval = (uint8_t)std::stoi(value);
        else if (key == "collect_interval")
            cfg.collect_interval = (uint16_t)std::stoi(value);
        else if (key == "sleep_duration")
            cfg.sleep_duration = (uint16_t)std::stoi(value);
        else if (key == "online_duration")
            cfg.online_duration = (uint16_t)std::stoi(value);
        else if (key == "restart_day")
            cfg.restart_day = (uint8_t)std::stoi(value);
        else if (key == "restart_hour")
            cfg.restart_hour = (uint8_t)std::stoi(value);
        else if (key == "restart_minute")
            cfg.restart_minute = (uint8_t)std::stoi(value);
        else if (key == "cipher")
            cfg.cipher = value.substr(0, 4);
        else if (key == "https_ca_file")
            cfg.https_ca_file = value == "-" ? "" : value;
        else if (key == "photo_channel")
            photo_channel_ = (uint8_t)std::stoi(value);
        else if (key == "photo_group")
        {
            std::istringstream giss(value);
            int idx, hour, minute, preset;
            if (giss >> idx >> hour >> minute >> preset)
            {
                PhotoScheduleEntry entry;
                entry.hour = (uint8_t)hour;
                entry.minute = (uint8_t)minute;
                entry.preset = (uint8_t)preset;
                photo_schedule_.push_back(entry);
            }
        }
    }
    file.close();
    config_ = cfg;
    fprintf(stderr, "[Config] Loaded from %s\n", path.c_str());
    return true;
}

/*
 * @brief 保存配置
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 * @note 当前仅检查文件是否成功打开；返回 true 不保证后续写入或关闭阶段成功。
 */
bool MessageHandler::saveConfig(const std::string &path) const
{
    // 按 loadConfig 识别的键名序列化基础配置和照片时间表；
    // 当前只把打开失败作为返回失败，写入与关闭阶段的错误未单独校验。
    std::ofstream file(path);
    if (!file.is_open())
    {
        fprintf(stderr, "[Config] ERROR: Cannot open %s for writing\n", path.c_str());
        return false;
    }
    file << "# Device Configuration\n";
    file << "password " << config_.password << "\n";
    file << "heartbeat_interval " << (int)config_.heartbeat_interval << "\n";
    file << "collect_interval " << config_.collect_interval << "\n";
    file << "sleep_duration " << config_.sleep_duration << "\n";
    file << "online_duration " << config_.online_duration << "\n";
    file << "restart_day " << (int)config_.restart_day << "\n";
    file << "restart_hour " << (int)config_.restart_hour << "\n";
    file << "restart_minute " << (int)config_.restart_minute << "\n";
    file << "cipher " << config_.cipher << "\n";
    file << "https_ca_file "
         << (config_.https_ca_file.empty() ? "-" : config_.https_ca_file) << "\n";
    file << "photo_channel " << (int)photo_channel_ << "\n";
    file << "photo_group_count " << photo_schedule_.size() << "\n";
    for (size_t i = 0; i < photo_schedule_.size(); ++i)
    {
        const auto &e = photo_schedule_[i];
        file << "photo_group " << i << " " << (int)e.hour << " " << (int)e.minute << " " << (int)e.preset << "\n";
    }
    file.close();
    fprintf(stderr, "[Config] Saved to %s\n", path.c_str());
    return true;
}

/*
 * @brief 更新配置
 */
void MessageHandler::updateConfig(const DeviceConfig &new_cfg)
{
    config_ = new_cfg;
    heartbeat_interval_minutes_.store(config_.heartbeat_interval);
    fprintf(stderr, "[MessageHandler] config updated\n");
}

// ==================== 包构建 ====================

/*
 * @brief 构建开机联络包
 */
void MessageHandler::buildHelloPacket(uint8_t *buf, size_t *len)
{
    buf[0] = START_CODE;
    memcpy(buf + 1, udp_.getDeviceId(), 6);
    buf[7] = CTRL_HELLO;
    buf[8] = 0x00;
    buf[9] = 0x02;
    buf[10] = (PROTOCOL_VERSION >> 8) & 0xFF;
    buf[11] = PROTOCOL_VERSION & 0xFF;
    buf[12] = UdpComm::calcChecksum(buf, 1, 11);
    buf[13] = END_CODE;
    *len = 14;
}

/*
 * @brief 构建时间同步请求包
 */
void MessageHandler::buildTimeSyncRequestPacket(uint8_t *buf, size_t *len)
{
    buf[0] = START_CODE;
    memcpy(buf + 1, udp_.getDeviceId(), 6);
    buf[7] = CTRL_TIME_SYNC;
    buf[8] = 0x00;
    buf[9] = 0x00;
    buf[10] = UdpComm::calcChecksum(buf, 1, 9);
    buf[11] = END_CODE;
    *len = 12;
}

/*
 * @brief 构建心跳包
 */
void MessageHandler::buildHeartbeatPacket(uint8_t *buf, size_t *len,
                                          uint8_t signal_strength, uint8_t battery_voltage)
{
    // 按固定协议布局写入终端号、控制字和状态字段；
    // 数据长度完成后对规定区间计算校验和并追加结束码。
    signal_strength = std::min<uint8_t>(signal_strength, 100);
    buf[0] = START_CODE;
    memcpy(buf + 1, udp_.getDeviceId(), 6);
    buf[7] = CTRL_HEARTBEAT;
    buf[8] = 0x00;
    buf[9] = 0x08;

    time_t now = time(nullptr);
    struct tm *tm_info = localtime(&now);
    buf[10] = tm_info->tm_year + 1900 - 2000;
    buf[11] = tm_info->tm_mon + 1;
    buf[12] = tm_info->tm_mday;
    buf[13] = tm_info->tm_hour;
    buf[14] = tm_info->tm_min;
    buf[15] = tm_info->tm_sec;
    buf[16] = signal_strength;
    buf[17] = battery_voltage;

    buf[18] = UdpComm::calcChecksum(buf, 1, 17);
    buf[19] = END_CODE;
    *len = 20;
}

// ==================== 发送函数 ====================

/*
 * @brief 发送函数
 */
void MessageHandler::sendHello()
{
    uint8_t packet[14];
    size_t len;
    buildHelloPacket(packet, &len);
    pthread_mutex_lock(&protocol_mutex_);
    if (udp_.send(packet, len))
    {
        last_hello_send_time_ = std::chrono::steady_clock::now();
        fprintf(stderr, "[MessageHandler] sent hello\n");
    }
    else
    {
        fprintf(stderr, "[MessageHandler] send hello failed\n");
    }
    pthread_mutex_unlock(&protocol_mutex_);
}

/*
 * @brief 发送时间同步请求
 */
void MessageHandler::sendTimeSyncRequest(bool force)
{
    // 校时锁内检查已同步状态和最小请求间隔，force 只绕过间隔；
    // 每次尝试都更新发送时间，实际发送成功才保留 pending，失败则清除。
    const auto now = std::chrono::steady_clock::now();
    pthread_mutex_lock(&time_sync_mutex_);
    if (time_synced_ || (!force &&
                         now - last_time_sync_request_time_ < std::chrono::seconds(TIME_SYNC_REQUEST_INTERVAL_SEC)))
    {
        pthread_mutex_unlock(&time_sync_mutex_);
        return;
    }

    uint8_t packet[12];
    size_t len;
    buildTimeSyncRequestPacket(packet, &len);
    last_time_sync_request_time_ = now;
    if (udp_.send(packet, len))
    {
        time_sync_request_pending_ = true;
        fprintf(stderr, "[MessageHandler] sent time sync request\n");
    }
    else
    {
        time_sync_request_pending_ = false;
        fprintf(stderr, "[MessageHandler] send time sync request failed\n");
    }
    pthread_mutex_unlock(&time_sync_mutex_);
}

/*
 * @brief 发送心跳
 */
void MessageHandler::sendHeartbeat(uint8_t signal_strength, uint8_t battery_voltage)
{
    // 先生成心跳帧，再在心跳状态锁内保存发送内容与等待应答状态；
    // 重试和比对使用的是最近一次完整发送的字段。
    uint8_t packet[20];
    size_t len;
    buildHeartbeatPacket(packet, &len, signal_strength, battery_voltage);
    pthread_mutex_lock(&heartbeat_mutex_);
    memcpy(last_heartbeat_data_, packet + 10, sizeof(last_heartbeat_data_));
    heartbeat_response_pending_ = true;
    pthread_mutex_unlock(&heartbeat_mutex_);
    if (udp_.send(packet, len))
    {
        fprintf(stderr, "[MessageHandler] sent heartbeat\n");
    }
    else
    {
        pthread_mutex_lock(&heartbeat_mutex_);
        heartbeat_response_pending_ = false;
        pthread_mutex_unlock(&heartbeat_mutex_);
        fprintf(stderr, "[MessageHandler] send heartbeat failed\n");
    }
}

/*
 * @brief 同时更新心跳状态；电压以 0.1V 为单位，0xFF 表示采集无效。
 */
void MessageHandler::updateHeartbeatStatus(uint8_t signal_strength, uint8_t battery_voltage)
{
    signal_strength_.store(std::min<uint8_t>(signal_strength, 100));
    battery_voltage_.store(battery_voltage);
    battery_voltage_centivolts_.store(
        battery_voltage == VOLTAGE_INVALID_DECIVOLTS
            ? VOLTAGE_INVALID_CENTIVOLTS
            : static_cast<uint16_t>(battery_voltage) * 10U);
}

/*
 * @brief 4G 状态由 MessageHandler 统一采集，并同时用于心跳和视频水印。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::startSignalMonitor(const char *serial_device)
{
    // 已启动时复用现有监测线程；
    // 首次启动保存串口路径、复位停止状态并创建线程，创建失败恢复未启动状态。
    if (signal_monitor_started_)
        return true;
    if (!serial_device || serial_device[0] == '\0')
        return false;

    signal_serial_device_ = serial_device;
    signal_monitor_stop_.store(false);
    signal_valid_.store(false);
    signal_strength_.store(0);
    iccid_query_completed_ = false;
    unlink(MODEM_DIAL_STATUS_FILE);
    (void)publishModemSignalStrength(-1);
    int create_error = pthread_create(&signal_monitor_thread_, NULL,
                                      MessageHandler::signalMonitorThreadEntry, this);
    if (create_error != 0)
    {
        fprintf(stderr, "[4G] failed to start signal monitor thread: %s\n", strerror(create_error));
        return false;
    }
    signal_monitor_started_ = true;
    return true;
}

/*
 * @brief 停止 4G 信号监测线程
 */
void MessageHandler::stopSignalMonitor()
{
    if (!signal_monitor_started_)
        return;
    signal_monitor_stop_.store(true);
    pthread_join(signal_monitor_thread_, NULL);
    signal_monitor_started_ = false;
    signal_valid_.store(false);
    (void)publishModemSignalStrength(-1);
    fprintf(stderr, "[4G] signal monitor stopped\n");
    unlink(MODEM_ICCID_STATUS_FILE);
    unlink(MODEM_DIAL_STATUS_FILE);
}

/*
 * @brief 启动 ADS1115 电压采集；连续 3 次失败后电压值为 0xFF。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::startVoltageMonitor(const char *i2c_device, uint8_t address)
{
    if (voltage_monitor_started_)
        return true;
    if (!i2c_device || i2c_device[0] == '\0' || address > 0x7F)
        return false;

    voltage_i2c_device_ = i2c_device;
    voltage_i2c_address_ = address;
    voltage_monitor_stop_.store(false);
    voltage_initial_ready_.store(false);

    const int create_error = pthread_create(&voltage_monitor_thread_, NULL,
                                            MessageHandler::voltageMonitorThreadEntry, this);
    if (create_error != 0)
    {
        fprintf(stderr, "[voltage] failed to start ADS1115 monitor: %s\n",
                strerror(create_error));
        voltage_initial_ready_.store(true);
        return false;
    }
    voltage_monitor_started_ = true;

    // Ensure the first heartbeat uses a real sample or the failure sentinel.
    for (int waited_ms = 0; waited_ms < 3500 && !voltage_initial_ready_.load(); waited_ms += 10)
        usleep(10000);
    if (!voltage_initial_ready_.load())
        fprintf(stderr, "[voltage] initial ADS1115 result timed out; monitor remains active\n");
    return true;
}

/*
 * @brief 设置电压采样停止标志并等待监测线程退出。
 */
void MessageHandler::stopVoltageMonitor()
{
    if (!voltage_monitor_started_)
        return;
    voltage_monitor_stop_.store(true);
    pthread_join(voltage_monitor_thread_, NULL);
    voltage_monitor_started_ = false;
    fprintf(stderr, "[voltage] ADS1115 monitor stopped\n");
}

/*
 * @brief 获取信号强度（0-100），返回 true 表示信号有效，false 表示信号无效。
 * @return 当前 AT+CSQ 结果有效时返回 true，并写入 0~100 的信号强度；否则返回 false。
 */
bool MessageHandler::getSignalStrength(uint8_t *signal_strength) const
{
    if (signal_strength)
        *signal_strength = signal_strength_.load();
    return signal_valid_.load();
}

/*
 * @brief 电池电压以 0.1V 为单位，例如 12.0V 返回 120；0xFF 表示采集无效。
 * @return 以 0.1 V 为单位的电池电压；0xFF 表示采样无效。
 */
uint8_t MessageHandler::getBatteryVoltage() const
{
    return battery_voltage_.load();
}

/*
 * @brief 电池电压以 0.01V 为单位，例如 12.00V 返回 1200；0xFFFF 表示采集无效。
 * @return 以 0.01 V 为单位的电池电压；0xFFFF 表示采样无效。
 */
uint16_t MessageHandler::getBatteryVoltageCentivolts() const
{
    return battery_voltage_centivolts_.load();
}

/*
 * @brief 4G 信号监测线程入口
 * @return 返回 NULL。
 */
void *MessageHandler::signalMonitorThreadEntry(void *arg)
{
    MessageHandler *handler = static_cast<MessageHandler *>(arg);
    handler->signalMonitorLoop();
    return NULL;
}

/*
 * @brief ADS1115 监测线程入口
 * @return 返回 NULL。
 */
void *MessageHandler::voltageMonitorThreadEntry(void *arg)
{
    MessageHandler *handler = static_cast<MessageHandler *>(arg);
    handler->voltageMonitorLoop();
    return NULL;
}

/*
 * @brief 协议定时线程入口
 * @return 返回 NULL。
 */
void *MessageHandler::protocolTimerThreadEntry(void *arg)
{
    MessageHandler *handler = static_cast<MessageHandler *>(arg);
    handler->protocolTimerLoop();
    return NULL;
}

// 主协议定时器任务，负责维护设备在线、时间同步、心跳发送和文件接收超时检测。
// 这里采用 100ms 的循环周期，既能及时处理状态切换，又不会频繁占用 CPU。
/*
 * @brief 协议定时循环
 */
void MessageHandler::protocolTimerLoop()
{
    // 后台定时线程以短等待周期推进 tick；
    // 收到停止标志后退出，使协议重试和心跳不依赖视频帧是否持续到达。
    while (!protocol_timer_stop_.load())
    {
        const auto now = std::chrono::steady_clock::now();
        checkFileTransferTimeout(now);
        if (!hello_confirmed_.load())
        {
            bool hello_due = false;
            pthread_mutex_lock(&protocol_mutex_);
            hello_due = now - last_hello_send_time_ >= std::chrono::seconds(60);
            pthread_mutex_unlock(&protocol_mutex_);
            if (hello_due)
                sendHello();
        }
        else
        {
            if (!time_synced_.load())
                sendTimeSyncRequest();

            uint64_t interval_sec = heartbeat_interval_minutes_.load() * 60;
            if (interval_sec == 0)
                interval_sec = 60;
            if (isHeartbeatDue(now, interval_sec))
                sendHeartbeat(signal_strength_.load(), battery_voltage_.load());
        }
        usleep(100000);
    }
}

/*
 * @brief 停止协议定时线程
 */
void MessageHandler::stopProtocolTimer()
{
    if (!protocol_timer_started_)
        return;
    protocol_timer_stop_.store(true);
    pthread_join(protocol_timer_thread_, NULL);
    protocol_timer_started_ = false;
}

/*
 * @brief 文件完整落盘后按文件名分派操作；返回协议状态码（0 表示成功）。
 */
void MessageHandler::setFileReceivedHandler(FileReceivedHandler handler)
{
    pthread_mutex_lock(&file_transfer_mutex_);
    file_received_handler_ = std::move(handler);
    pthread_mutex_unlock(&file_transfer_mutex_);
}

/*
 * @brief 注入视频传输层，协议处理器不直接依赖 RTP/MPP 实现。
 */
void MessageHandler::setVideoTransportHandlers(VideoTransportStartHandler start_handler,
                                                VideoTransportStopHandler stop_handler)
{
    pthread_mutex_lock(&video_mutex_);
    video_transport_start_handler_ = std::move(start_handler);
    video_transport_stop_handler_ = std::move(stop_handler);
    pthread_mutex_unlock(&video_mutex_);
}

// 复位当前正在接收的文件状态。
// 这里会关闭已打开的临时文件描述符，并根据参数决定是否删除临时文件；
// 这保证在超时、校验失败或协议异常时，状态机可以快速回到空闲态，避免残留半成品文件。
/*
 * @brief 重置文件状态（需持锁）
 * @note 调用者必须持有 file_transfer_mutex_。
 */
void MessageHandler::resetIncomingFileLocked(bool remove_temporary_file)
{
    // 先关闭当前临时文件并按参数删除未发布路径，再清空接收位图、计数和文件状态；
    // 调用者持锁保证不会与分包写盘交错。
    if (incoming_file_.fd >= 0)
    {
        close(incoming_file_.fd);
        incoming_file_.fd = -1;
    }
    if (remove_temporary_file && !incoming_file_.temporary_path.empty())
        unlink(incoming_file_.temporary_path.c_str());

    incoming_file_.active = false;
    incoming_file_.file_type = 0;
    incoming_file_.file_size = 0;
    incoming_file_.total_packets = 0;
    incoming_file_.received_packet_count = 0;
    incoming_file_.duplicate_packet_count = 0;
    incoming_file_.packet_number_order_known = false;
    incoming_file_.packet_number_little_endian = false;
    incoming_file_.file_name.clear();
    incoming_file_.temporary_path.clear();
    incoming_file_.final_path.clear();
    incoming_file_.received_packets.clear();
}

/*
 * @brief 清理超时文件传输
 */
void MessageHandler::checkFileTransferTimeout(const std::chrono::steady_clock::time_point &now)
{
    // 锁内仅检查活动文件与最近有效接收时间；
    // 超时后保存状态并清理临时数据，避免把不完整文件暴露为正式文件。
    pthread_mutex_lock(&file_transfer_mutex_);
    if (incoming_file_.active &&
        now - incoming_file_.last_activity >= std::chrono::seconds(FILE_TRANSFER_TIMEOUT_SEC))
    {
        const uint64_t elapsed_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                         now - incoming_file_.transfer_start_time).count();
        fprintf(stderr, "[F0-F3] receive timeout: %s, elapsed=%llu ms\n",
                incoming_file_.file_name.c_str(), (unsigned long long)elapsed_ms);
        resetIncomingFileLocked(true);
    }
    pthread_mutex_unlock(&file_transfer_mutex_);
}

/*
 * @brief 发送 F0H-F3H 数据帧
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 * @note 虽然沿用文件传输命名，此通用封包函数也用于 A2H/A3H 等控制应答。
 */
bool MessageHandler::sendFileProtocolPacket(uint8_t ctrl, const uint8_t *data, size_t data_len)
{
    if (data_len > 0xFFFF || (data_len > 0 && data == NULL))
        return false;

    std::vector<uint8_t> packet(12 + data_len);
    size_t idx = 0;
    packet[idx++] = START_CODE;
    memcpy(packet.data() + idx, udp_.getDeviceId(), 6);
    idx += 6;
    packet[idx++] = ctrl;
    packet[idx++] = (uint8_t)(data_len >> 8);
    packet[idx++] = (uint8_t)data_len;
    if (data_len > 0)
    {
        memcpy(packet.data() + idx, data, data_len);
        idx += data_len;
    }
    packet[idx] = UdpComm::calcChecksum(packet.data(), 1, idx - 1);
    ++idx;
    packet[idx++] = END_CODE;
    // 打印补包请求数据包号
    if (ctrl == CTRL_FILE_RETRANSMIT)
    {
        fprintf(stderr, "[F3H] request missing packets: ");
        const size_t count = data_len > 0 ? data[0] : 0;
        for (size_t i = 0; i < count && 2 + i * 2 < data_len; ++i)
        {
            const size_t offset = 1 + i * 2;
            uint16_t packet_number = (uint16_t)data[offset] << 8 |
                                     (uint16_t)data[offset + 1];
            fprintf(stderr, "%u ", packet_number);
        }
        fprintf(stderr, "\n");
    }
    return udp_.send(packet.data(), idx);
}

/*
 * @brief F0H 错误响应
 */
void MessageHandler::sendFileErrorResponse()
{
    const uint8_t error[] = {0xFF, 0xFF};
    (void)sendFileProtocolPacket(CTRL_FILE_START, error, sizeof(error));
}

/*
 * @brief F2H 状态响应
 */
void MessageHandler::sendFileEndResponse(uint16_t status_code)
{
    const uint8_t status[] = {(uint8_t)(status_code >> 8), (uint8_t)status_code};
    (void)sendFileProtocolPacket(CTRL_FILE_END, status, sizeof(status));
}

/*
 * @brief F3H 缺包请求
 */
void MessageHandler::sendMissingPacketRequests(const std::vector<uint16_t> &missing_packets)
{
    // 协议表最多定义 6 个包号；每次只请求当前最早的 6 个，避免一次 F2H
    // 产生上千个 F3H 报文淹没 UDP 队列。主站重发 F2H 后会继续推进补包。
    const size_t count = std::min<size_t>(6, missing_packets.size());
    if (count == 0)
        return;
    uint8_t data[1 + 6 * 2];
    data[0] = (uint8_t)count;
    for (size_t i = 0; i < count; ++i)
    {
        const uint16_t packet_number = missing_packets[i];
        data[1 + i * 2] = (uint8_t)(packet_number >> 8);
        data[2 + i * 2] = (uint8_t)packet_number;
    }
    if (!sendFileProtocolPacket(CTRL_FILE_RETRANSMIT, data, 1 + count * 2))
        fprintf(stderr, "[F3H] failed to request missing packets\n");
    else
        fprintf(stderr, "[F3H] requested %zu missing packets (protocol big-endian)\n",
                count);
}

/*
 * @brief 等待 4G 信号监测线程停止
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::waitSignalMonitorStop(int seconds) const
{
    const int slices = seconds * 10;
    for (int i = 0; i < slices; ++i)
    {
        if (signal_monitor_stop_.load())
            return true;
        usleep(100000);
    }
    return signal_monitor_stop_.load();
}

/*
 * @brief 可中断的电压采样等待
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::waitVoltageMonitorStop(int milliseconds) const
{
    int elapsed_ms = 0;
    while (elapsed_ms < milliseconds)
    {
        if (voltage_monitor_stop_.load())
            return true;
        const int sleep_ms = std::min(100, milliseconds - elapsed_ms);
        usleep((useconds_t)sleep_ms * 1000);
        elapsed_ms += sleep_ms;
    }
    return voltage_monitor_stop_.load();
}

/*
 * @brief 4G 信号监测循环
 */
void MessageHandler::signalMonitorLoop()
{
    // 串口打开失败按短间隔重试，首次连接只查询一次 ICCID；
    // 有效 CSQ 换算到 0~100 并发布，无效或通信失败时清空有效标志、关闭串口后重连。
    int fd = -1;
    int last_reported_percent = -1;

    while (!signal_monitor_stop_.load())
    {
        if (fd < 0)
        {
            fd = openModemSerial(signal_serial_device_.c_str());
            if (fd < 0)
            {
                signal_valid_.store(false);
                signal_strength_.store(0);
                (void)publishModemSignalStrength(-1);
                fprintf(stderr, "[4G] cannot open %s: %s\n",
                        signal_serial_device_.c_str(), strerror(errno));
                if (waitSignalMonitorStop(MODEM_SIGNAL_RETRY_INTERVAL_SEC))
                    break;
                continue;
            }
            fprintf(stderr, "[4G] AT serial opened: %s, 115200 8N1\n",
                    signal_serial_device_.c_str());

            if (!iccid_query_completed_)
            {
                char iccid[32] = {0};
                if (queryModemIccid(fd, iccid, sizeof(iccid)) == 0)
                {
                    iccid_query_completed_ = true;
                    fprintf(stderr, "[4G] SIM ICCID: %s\n", iccid);
                    (void)publishModemStatus(MODEM_ICCID_STATUS_FILE, iccid);
                }
                else
                    fprintf(stderr, "[4G] SIM ICCID query failed\n");
            }
        }

        int rssi = 99;
        (void)publishModemStatus(MODEM_DIAL_STATUS_FILE, "2");
        const int dial = CellularManager::queryDialState(fd);
        (void)publishModemStatus(MODEM_DIAL_STATUS_FILE, dial == 1 ? "1" : "0");
        if (queryModemCsq(fd, &rssi) == 0 && rssi != 99)
        {
            const int percent = (rssi * 100 + 15) / 31;
            signal_strength_.store((uint8_t)percent);
            signal_valid_.store(true);
            (void)publishModemSignalStrength(percent);
            if (percent != last_reported_percent)
            {
                fprintf(stderr, "[4G] signal: CSQ=%d, %d dBm, %d%%\n",
                        rssi, -113 + 2 * rssi, percent);
                last_reported_percent = percent;
            }
            if (waitSignalMonitorStop(MODEM_SIGNAL_QUERY_INTERVAL_SEC))
                break;
        }
        else
        {
            signal_valid_.store(false);
            signal_strength_.store(0);
            (void)publishModemSignalStrength(-1);
            fprintf(stderr, "[4G] AT+CSQ failed or signal unavailable, reconnecting serial\n");
            close(fd);
            fd = -1;
            if (waitSignalMonitorStop(MODEM_SIGNAL_RETRY_INTERVAL_SEC))
                break;
        }
    }

    if (fd >= 0)
        close(fd);
}

/*
 * @brief ADS1115 电压监测循环
 */
void MessageHandler::voltageMonitorLoop()
{
    Ads1115Reader reader(voltage_i2c_device_, voltage_i2c_address_);
    unsigned int consecutive_failures = 0;
    bool invalid_reported = false;

    fprintf(stderr, "[voltage] ADS1115 monitor started: device=%s address=0x%02X\n",
            voltage_i2c_device_.c_str(), voltage_i2c_address_);

    while (!voltage_monitor_stop_.load())
    {
        std::vector<double> samples;
        samples.reserve(VOLTAGE_SAMPLE_COUNT);
        int sample_error = 0;

        if (!reader.isOpen() && !reader.openDevice())
        {
            sample_error = errno;
        }
        else
        {
            for (int i = 0; i < VOLTAGE_SAMPLE_COUNT; ++i)
            {
                double voltage = 0.0;
                if (!reader.readInputVoltage(&voltage))
                {
                    sample_error = errno;
                    samples.clear();
                    reader.closeDevice();
                    break;
                }
                samples.push_back(voltage);
            }
        }

        bool sample_valid = samples.size() == VOLTAGE_SAMPLE_COUNT;
        double input_voltage = 0.0;
        long encoded_voltage = 0;
        long encoded_centivolts = 0;
        if (sample_valid)
        {
            std::sort(samples.begin(), samples.end());
            input_voltage = (samples[1] + samples[2] + samples[3]) / 3.0;
            encoded_centivolts = std::lround(input_voltage * 100.0);
            encoded_voltage = (encoded_centivolts + 5) / 10;
            // 0xFF is reserved for invalid data; the declared 12 V input is well below this limit.
            if (encoded_centivolts < 0 || encoded_centivolts >= VOLTAGE_INVALID_CENTIVOLTS ||
                encoded_voltage < 0 || encoded_voltage >= VOLTAGE_INVALID_DECIVOLTS)
            {
                sample_valid = false;
                sample_error = ERANGE;
            }
        }

        if (sample_valid)
        {
            const uint8_t protocol_voltage = static_cast<uint8_t>(encoded_voltage);
            const uint8_t previous_voltage = battery_voltage_.exchange(protocol_voltage);
            const uint16_t previous_centivolts = battery_voltage_centivolts_.exchange(
                static_cast<uint16_t>(encoded_centivolts));
            const bool was_valid = voltage_valid_.exchange(true);
            consecutive_failures = 0;
            invalid_reported = false;
            voltage_initial_ready_.store(true);
            // if (!was_valid || previous_voltage != protocol_voltage ||
            //     previous_centivolts != static_cast<uint16_t>(encoded_centivolts))
            // {
            //     fprintf(stderr, "[voltage] input=%.2f V, precise=%u (0.01 V/unit), heartbeat=%u (0.1 V/unit)\n",
            //             input_voltage, static_cast<unsigned int>(encoded_centivolts), protocol_voltage);
            // }
        }
        else
        {
            if (consecutive_failures < VOLTAGE_FAILURE_THRESHOLD)
                ++consecutive_failures;

            if (consecutive_failures >= VOLTAGE_FAILURE_THRESHOLD)
            {
                battery_voltage_.store(VOLTAGE_INVALID_DECIVOLTS);
                battery_voltage_centivolts_.store(VOLTAGE_INVALID_CENTIVOLTS);
                voltage_valid_.store(false);
                voltage_initial_ready_.store(true);
                if (!invalid_reported)
                {
                    fprintf(stderr,
                            "[voltage] %u consecutive ADS1115 failures; heartbeat voltage=0x%02X: %s\n",
                            consecutive_failures, VOLTAGE_INVALID_DECIVOLTS,
                            strerror(sample_error ? sample_error : EIO));
                    invalid_reported = true;
                }
            }
            else
            {
                fprintf(stderr,
                        "[voltage] ADS1115 sample failed (%u/%u); %s: %s\n",
                        consecutive_failures, VOLTAGE_FAILURE_THRESHOLD,
                        voltage_valid_.load() ? "retaining last valid value" : "no valid value yet",
                        strerror(sample_error ? sample_error : EIO));
            }
        }

        if (waitVoltageMonitorStop(VOLTAGE_SAMPLE_INTERVAL_MS))
            break;
    }

    reader.closeDevice();
}

/*
 * @brief 兼容旧回调，不延迟周期心跳
 */
void MessageHandler::deferHeartbeat(uint8_t received_ctrl)
{
    (void)received_ctrl;
    // 心跳必须按配置周期发送。不能因为连续收到普通命令而不断推迟，
    // 否则主站可能因长时间没有 05H 将设备标记为离线并停止下发命令。
}

/*
 * @brief 是否已到心跳间隔
 * @return 条件表达式 due 的布尔结果。
 */
bool MessageHandler::isHeartbeatDue(const std::chrono::steady_clock::time_point &now,
                                    uint64_t interval_sec)
{
    pthread_mutex_lock(&heartbeat_mutex_);
    bool due = now - last_heartbeat_send_time_ >= std::chrono::seconds(interval_sec);
    if (due)
    {
        // Reserve this send slot before sendHeartbeat() to avoid duplicate attempts.
        last_heartbeat_send_time_ = now;
    }
    pthread_mutex_unlock(&heartbeat_mutex_);
    return due;
}

/*
 * @brief 发送重启错误响应
 */
void MessageHandler::sendRestartErrorResponse()
{
    uint8_t response[1 + 6 + 1 + 2 + 2 + 1 + 1];
    size_t idx = 0;
    response[idx++] = START_CODE;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = CTRL_RESTART;
    response[idx++] = 0x00;
    response[idx++] = 0x02;
    response[idx++] = 0xFF;
    response[idx++] = 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx++] = END_CODE;
    if (udp_.send(response, idx))
    {
        fprintf(stderr, "[08H] sent restart error response\n");
    }
    else
    {
        fprintf(stderr, "[08H] failed to send restart error response\n");
    }
}

/*
 * @brief 发送密码错误响应
 */
void MessageHandler::sendPasswordErrorResponse()
{
    uint8_t response[14];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x02;
    response[idx++] = 0x00;
    response[idx++] = 0x02;
    response[idx++] = 0xFF;
    response[idx++] = 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] sent password error response\n");
    }
    else
    {
        fprintf(stderr, "[MessageHandler] failed to send password error response\n");
    }
}

/*
 * @brief 发送配置错误响应
 */
void MessageHandler::sendConfigErrorResponse()
{
    uint8_t response[14];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x03;
    response[idx++] = 0x00;
    response[idx++] = 0x02;
    response[idx++] = 0xFF;
    response[idx++] = 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] sent config error response\n");
    }
    else
    {
        fprintf(stderr, "[MessageHandler] failed to send config error response\n");
    }
}

/*
 * @brief 发送拍照时间表错误响应
 */
void MessageHandler::sendPhotoScheduleErrorResponse()
{
    uint8_t response[14];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x82;
    response[idx++] = 0x00;
    response[idx++] = 0x02;
    response[idx++] = 0xFF;
    response[idx++] = 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] sent photo schedule error response\n");
    }
    else
    {
        fprintf(stderr, "[MessageHandler] failed to send photo schedule error response\n");
    }
}

/*
 * @brief 构建开始视频错误包
 */
void MessageHandler::sendStartVideoError(uint8_t channel, uint16_t error_code, uint32_t ssrc)
{
    uint8_t response[19]; // 1+6+1+2+7+1+1 = 19
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = CTRL_START_VIDEO;
    uint16_t data_len = 1 + 2 + 4; // 7
    response[idx++] = (data_len >> 8) & 0xFF;
    response[idx++] = data_len & 0xFF;
    response[idx++] = channel;
    response[idx++] = (error_code >> 8) & 0xFF;
    response[idx++] = error_code & 0xFF;
    response[idx++] = (ssrc >> 24) & 0xFF;
    response[idx++] = (ssrc >> 16) & 0xFF;
    response[idx++] = (ssrc >> 8) & 0xFF;
    response[idx++] = ssrc & 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[89H] sent error response\n");
    }
    else
    {
        fprintf(stderr, "[89H] failed to send error response\n");
    }
}

/*
 * @brief 构建停止视频响应包
 */
void MessageHandler::sendStopVideoResponse(uint8_t channel, uint16_t result_code, uint32_t ssrc)
{
    // 将通道、码流类型、两字节结果码和 SSRC 写入固定数据域，再添加帧头、终端号、长度、校验和及结束码。
    uint8_t response[1 + 6 + 1 + 2 + 7 + 1 + 1];
    size_t idx = 0;
    response[idx++] = START_CODE;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = CTRL_STOP_VIDEO;
    response[idx++] = 0x00;
    response[idx++] = 0x07;
    response[idx++] = channel;
    response[idx++] = (result_code >> 8) & 0xFF;
    response[idx++] = result_code & 0xFF;
    response[idx++] = (ssrc >> 24) & 0xFF;
    response[idx++] = (ssrc >> 16) & 0xFF;
    response[idx++] = (ssrc >> 8) & 0xFF;
    response[idx++] = ssrc & 0xFF;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx++] = END_CODE;

    if (udp_.send(response, idx))
    {
        fprintf(stderr, "[8AH] sent stop response: channel=%u, result=%u, ssrc=%08X\n",
                channel, result_code, ssrc);
    }
    else
    {
        fprintf(stderr, "[8AH] failed to send stop response\n");
    }
}

// ==================== 文件接收协议 ====================

// F0H: 文件传输开始包处理。
// 这一段在协议栈中相当于“开始新的文件接收会话”，会校验密码、类型、文件大小和合法文件名，
// 然后预分配临时文件，记录总包数和接收状态，确保后续 F1H/F2H/F3H 都在相同的上下文里工作。
/*
 * @brief F0H 文件开始
 */
void MessageHandler::onFileStartPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                       const struct sockaddr_in *src)
{
    (void)ctrl;
    (void)src;
    // 协议表定义文件名字段为 50 字节，但主站实际可能省略尾部 NUL 填充，
    // 因此兼容最短 9 字节（密码+类型+大小）到完整 59 字节两种格式。
    const size_t minimum_header_data_length = 4 + 1 + 4;
    const size_t maximum_header_data_length = minimum_header_data_length + 50;
    if (data == NULL || data_len < minimum_header_data_length ||
        data_len > maximum_header_data_length)
    {
        fprintf(stderr, "[F0H] invalid header length: %zu (expected %zu..%zu)\n",
                data_len, minimum_header_data_length, maximum_header_data_length);
        sendFileErrorResponse();
        return;
    }

    const std::string password(reinterpret_cast<const char *>(data), 4);
    const uint8_t file_type = data[4];
    const uint32_t file_size = readBigEndian32(data + 5);
    std::string file_name;
    if (password != config_.password || file_type != FILE_TYPE_BIN ||
        file_size == 0 || file_size > FILE_MAX_SIZE ||
        !parseIncomingFileName(data + 9, data_len - 9, file_name) ||
        !ensureFileReceiveDirectory())
    {
        fprintf(stderr, "[F0H] rejected file header: type=%u, size=%u, name=%s\n",
                file_type, file_size, file_name.empty() ? "<invalid>" : file_name.c_str());
        sendFileErrorResponse();
        return;
    }

    const std::string final_path = std::string(FILE_RECEIVE_DIRECTORY) + "/" + file_name;
    const std::string temporary_path = std::string(FILE_RECEIVE_DIRECTORY) + "/." + file_name + ".part";
    pthread_mutex_lock(&file_transfer_mutex_);
    if (incoming_file_.active)
    {
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F0H] another file is being received\n");
        sendFileErrorResponse();
        return;
    }

    const int fd = open(temporary_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)file_size) != 0)
    {
        const int saved_errno = errno;
        if (fd >= 0)
            close(fd);
        unlink(temporary_path.c_str());
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F0H] cannot prepare %s: %s\n", temporary_path.c_str(),
                strerror(saved_errno));
        sendFileErrorResponse();
        return;
    }

    incoming_file_.active = true;
    incoming_file_.file_type = file_type;
    incoming_file_.file_size = file_size;
    incoming_file_.total_packets = (file_size + PACKET_SIZE - 1) / PACKET_SIZE;
    incoming_file_.received_packet_count = 0;
    incoming_file_.duplicate_packet_count = 0;
    incoming_file_.packet_number_order_known = false;
    incoming_file_.packet_number_little_endian = false;
    incoming_file_.fd = fd;
    incoming_file_.file_name = file_name;
    incoming_file_.temporary_path = temporary_path;
    incoming_file_.final_path = final_path;
    incoming_file_.received_packets.assign(incoming_file_.total_packets, false);
    incoming_file_.transfer_start_time = std::chrono::steady_clock::now();
    incoming_file_.last_activity = incoming_file_.transfer_start_time;
    pthread_mutex_unlock(&file_transfer_mutex_);

    fprintf(stderr, "[F0H] file info: type=%u, size=%u bytes, name=%s, header_data_len=%zu\n",
            file_type, file_size, file_name.c_str(), data_len);
    fprintf(stderr, "[F0H] start receiving %s: size=%u, packets=%u\n",
            file_name.c_str(), file_size,
            (file_size + (uint32_t)PACKET_SIZE - 1) / (uint32_t)PACKET_SIZE);
    if (!sendFileProtocolPacket(CTRL_FILE_START, data, data_len))
        fprintf(stderr, "[F0H] failed to send header acknowledgement\n");
}

// F1H: 文件数据包处理。
// 每个数据包的前 4 字节通常是包号，后面是实际 payload，包号可能来自大端或小端协议，
// 需要在接收过程中进行字节序探测，以兼容不同主站实现；同时需要校验该包是否重复、是否越界。
/*
 * @brief F1H 文件数据
 */
void MessageHandler::onFileDataPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                      const struct sockaddr_in *src)
{
    (void)ctrl;
    (void)src;
    if (data == NULL || data_len < 5 || data_len > 4 + PACKET_SIZE)
    {
        fprintf(stderr, "[F1H] invalid data length: %zu\n", data_len);
        return;
    }

    const uint32_t big_endian_number = readBigEndian32(data);
    const uint32_t little_endian_number = readLittleEndian32(data);
    pthread_mutex_lock(&file_transfer_mutex_);
    if (!incoming_file_.active)
    {
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F1H] data received without an active transfer\n");
        return;
    }

    incoming_file_.last_activity = std::chrono::steady_clock::now();
    uint32_t packet_number = big_endian_number;
    if (incoming_file_.packet_number_order_known)
    {
        packet_number = incoming_file_.packet_number_little_endian
                            ? little_endian_number
                            : big_endian_number;
    }
    else
    {
        const bool big_endian_valid = big_endian_number < incoming_file_.total_packets;
        const bool little_endian_valid = little_endian_number < incoming_file_.total_packets;
        if (big_endian_valid != little_endian_valid)
        {
            incoming_file_.packet_number_order_known = true;
            incoming_file_.packet_number_little_endian = little_endian_valid;
            packet_number = little_endian_valid ? little_endian_number : big_endian_number;
            // 打印包序号字节序检测结果，便于调试和排查问题
            fprintf(stderr, "[F1H] packet number byte order detected: %s-endian\n",
                    little_endian_valid ? "little" : "big");
        }
    }
    if (packet_number >= incoming_file_.total_packets)
    {
        const uint32_t total_packets = incoming_file_.total_packets;
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F1H] packet number out of range: be=%u, le=%u, total=%u\n",
                big_endian_number, little_endian_number, total_packets);
        return;
    }

    const uint64_t offset = (uint64_t)packet_number * PACKET_SIZE;
    const size_t expected_size = (size_t)std::min<uint64_t>(PACKET_SIZE,
                                                            incoming_file_.file_size - offset);
    const size_t payload_size = data_len - 4;
    if (payload_size < expected_size ||
        !writePacketAt(incoming_file_.fd, data + 4, expected_size, (off_t)offset))
    {
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F1H] failed packet %u: payload=%zu, expected=%zu\n",
                packet_number, payload_size, expected_size);
        return;
    }

    if (!incoming_file_.received_packets[packet_number])
    {
        incoming_file_.received_packets[packet_number] = true;
        ++incoming_file_.received_packet_count;
        if (incoming_file_.received_packet_count % 100 == 0 ||
            incoming_file_.received_packet_count == incoming_file_.total_packets)
        {
            fprintf(stderr,
                    "[F1H] receive progress: %u/%u unique packets, latest=%u, order=%s-endian\n",
                    incoming_file_.received_packet_count, incoming_file_.total_packets,
                    packet_number,
                    incoming_file_.packet_number_little_endian ? "little" : "big");
        }
    }
    else
    {
        ++incoming_file_.duplicate_packet_count;
        if (incoming_file_.duplicate_packet_count % 100 == 0)
            fprintf(stderr, "[F1H] duplicate packets received: %u\n",
                    incoming_file_.duplicate_packet_count);
    }
    pthread_mutex_unlock(&file_transfer_mutex_);
}

// F2H: 文件结束包处理。
// 这个阶段校验本次传输是否接收完整，若存在缺包，则立即请求重传；
// 若完整，则把临时文件命名为正式文件名并触发 completion handler，
// 用于上层通知“文件已落盘，可继续进行业务处理”。
/*
 * @brief F2H 文件结束
 */
void MessageHandler::onFileEndPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                     const struct sockaddr_in *src)
{
    (void)ctrl;
    (void)data;
    (void)src;
    std::vector<uint16_t> missing_packets;
    FileReceivedHandler completion_handler;
    std::string file_name;
    std::string final_path;
    uint8_t file_type = 0;
    std::chrono::steady_clock::time_point transfer_start_time;
    uint16_t status = FILE_STATUS_SUCCESS;

    pthread_mutex_lock(&file_transfer_mutex_);
    if (!incoming_file_.active)
    {
        pthread_mutex_unlock(&file_transfer_mutex_);
        sendFileEndResponse(FILE_STATUS_TIMEOUT);
        return;
    }
    if (data_len != 0)
    {
        pthread_mutex_unlock(&file_transfer_mutex_);
        sendFileEndResponse(FILE_STATUS_CHECKSUM_ERROR);
        return;
    }
    for (uint32_t packet = 0; packet < incoming_file_.total_packets; ++packet)
    {
        if (!incoming_file_.received_packets[packet])
            missing_packets.push_back((uint16_t)packet);
    }
    // 如果有缺失的包，则发送缺失包请求并返回
    if (!missing_packets.empty())
    {
        const auto now = std::chrono::steady_clock::now();
        const uint64_t elapsed_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                         now - incoming_file_.transfer_start_time).count();
        incoming_file_.last_activity = now;
        pthread_mutex_unlock(&file_transfer_mutex_);
        fprintf(stderr, "[F2H] file incomplete, missing=%zu, elapsed=%llu ms\n",
                missing_packets.size(), (unsigned long long)elapsed_ms);
        sendFileEndResponse(FILE_STATUS_INCOMPLETE);
        sendMissingPacketRequests(missing_packets);
        return;
    }

    const bool sync_ok = fsync(incoming_file_.fd) == 0;
    struct stat temporary_stat;
    bool temporary_path_ok = stat(incoming_file_.temporary_path.c_str(), &temporary_stat) == 0;
    if (!temporary_path_ok && errno == ENOENT)
    {
        fprintf(stderr, "[F2H] temporary path disappeared, rebuilding from open fd: %s\n",
                incoming_file_.temporary_path.c_str());
        temporary_path_ok = restoreFilePathFromFd(incoming_file_.fd,
                                                   incoming_file_.temporary_path,
                                                   incoming_file_.file_size);
    }
    const bool close_ok = close(incoming_file_.fd) == 0;
    incoming_file_.fd = -1;
    if (!sync_ok || !temporary_path_ok || !close_ok)
    {
        status = FILE_STATUS_TIMEOUT;
        resetIncomingFileLocked(true);
        pthread_mutex_unlock(&file_transfer_mutex_);
        sendFileEndResponse(status);
        return;
    }
    incoming_file_.fd = -1;
    fprintf(stderr, "[F2H] publishing file: %s -> %s\n",
            incoming_file_.temporary_path.c_str(), incoming_file_.final_path.c_str());
    if (rename(incoming_file_.temporary_path.c_str(), incoming_file_.final_path.c_str()) != 0)
    {
        fprintf(stderr, "[F2H] cannot publish file %s -> %s: %s\n",
                incoming_file_.temporary_path.c_str(), incoming_file_.final_path.c_str(),
                strerror(errno));
        status = FILE_STATUS_TIMEOUT;
        resetIncomingFileLocked(true);
        pthread_mutex_unlock(&file_transfer_mutex_);
        sendFileEndResponse(status);
        return;
    }

    file_name = incoming_file_.file_name;
    final_path = incoming_file_.final_path;
    file_type = incoming_file_.file_type;
    transfer_start_time = incoming_file_.transfer_start_time;
    completion_handler = file_received_handler_;
    resetIncomingFileLocked(false);
    pthread_mutex_unlock(&file_transfer_mutex_);

    if (completion_handler)
    {
        try
        {
            status = completion_handler(file_name, final_path, file_type);
        }
        catch (...)
        {
            fprintf(stderr, "[F2H] completion handler threw an exception\n");
            status = FILE_STATUS_TIMEOUT;
        }
    }
    const uint64_t elapsed_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - transfer_start_time).count();
    fprintf(stderr, "[F2H] receive complete: %s, status=%04X, elapsed=%llu ms\n",
            final_path.c_str(), status, (unsigned long long)elapsed_ms);
    sendFileEndResponse(status);
}

/*
 * @brief D4H HTTP 文件下发
 */
void MessageHandler::onHttpFileDownloadPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                              const struct sockaddr_in *src)
{
    // D4H 处理分为两个阶段：本线程完成报文解析、权限/范围校验和原样应答；后台线程
    // 再执行网络 I/O、摘要校验及 FileProcessor 回调，避免慢速 HTTP 服务阻塞协议收包。
    if (ctrl != CTRL_HTTP_FILE_DOWNLOAD || data == NULL ||
        data_len <= HTTP_FILE_FIXED_DATA_LEN)
    {
        fprintf(stderr, "[D4H] invalid data length: %zu (minimum %u)\n",
                data_len, (unsigned)(HTTP_FILE_FIXED_DATA_LEN + 1));
        return;
    }

    // 固定字段依次为密码、文件名、文件大小、摘要算法、摘要值；URL 占据剩余字段。
    // 文件大小和固定长度摘要均使用网络字节序协议定义，URL 则按实际报文长度读取。
    size_t offset = 0;
    const std::string password(reinterpret_cast<const char *>(data + offset), 4);
    offset += 4;
    std::string file_name;
    std::string file_name_error;
    const bool file_name_valid = parseIncomingFileName(data + offset, HTTP_FILE_NAME_LEN,
                                                       file_name, &file_name_error);
    offset += HTTP_FILE_NAME_LEN;
    const uint32_t file_size = readBigEndian32(data + offset);
    offset += 4;
    const uint8_t checksum_method = data[offset++];
    std::vector<uint8_t> checksum(data + offset, data + offset + HTTP_FILE_CHECKSUM_LEN);
    offset += HTTP_FILE_CHECKSUM_LEN;
    const size_t raw_download_path_len = data_len - offset;
    // 先记录未裁剪的 URL，便于定位主站补齐 NUL/空格或混入控制字符的问题；随后才
    // 去除允许的尾部填充并交给 curl_url_* 做 scheme/host 解析。
    const std::string raw_download_path_log =
        formatRawFieldForLog(data + offset, raw_download_path_len);
    fprintf(stderr, "[D4H] download URL: raw=\"%s\", raw_len=%zu\n",
            raw_download_path_log.c_str(), raw_download_path_len);
    std::string download_path;
    size_t download_path_padding = 0;
    std::string download_path_error;
    const bool path_valid = parseAsciiDownloadPath(data + offset, data_len - offset,
                                                   download_path, &download_path_padding,
                                                   &download_path_error);
    std::string resolved_download_url;
    bool download_host_rewritten = false;
    std::string url_error;
    const bool url_valid = path_valid && resolveDownloadUrl(download_path, src,
                                                            resolved_download_url,
                                                            download_host_rewritten,
                                                            &url_error);

    // D4H 只在所有字段合法时应答。应答表示“已接受并排队”，不表示下载或安装成功。
    if (password != config_.password || !file_name_valid || file_size == 0 ||
        file_size > FILE_MAX_SIZE ||
        checksum_method > 1 || !url_valid)
    {
        fprintf(stderr,
                "[D4H] rejected command: password=%s, name=%s, size=%u, "
                "checksum_method=%u, download_url=%s\n",
                password == config_.password ? "ok" : "invalid",
                file_name_valid ? file_name.c_str() : "<invalid>", file_size,
                checksum_method, url_valid ? resolved_download_url.c_str() : "<invalid>");
        fprintf(stderr,
                "[D4H] validation detail: filename=%s%s%s, path=%s%s%s, url=%s%s%s, "
                "allowed_schemes=http,https\n",
                file_name_valid ? "valid" : "invalid",
                file_name_error.empty() ? "" : " (",
                file_name_error.empty() ? "" : (file_name_error + ")").c_str(),
                path_valid ? "valid" : "invalid",
                download_path_error.empty() ? "" : " (",
                download_path_error.empty() ? "" : (download_path_error + ")").c_str(),
                url_valid ? "valid" : "invalid",
                url_error.empty() ? "" : " (",
                url_error.empty() ? "" : (url_error + ")").c_str());
        return;
    }

    char source_ip[INET_ADDRSTRLEN] = "unknown";
    if (src && src->sin_family == AF_INET)
        (void)inet_ntop(AF_INET, &src->sin_addr, source_ip, sizeof(source_ip));
    fprintf(stderr, "[D4H] download URL: original=%s\n", download_path.c_str());
    fprintf(stderr, "[D4H] download URL: effective=%s, source=%s%s\n",
            resolved_download_url.c_str(), source_ip,
            download_host_rewritten ? ", loopback host replaced" : "");
    if (download_path_padding > 0)
        fprintf(stderr, "[D4H] download URL: ignored %zu trailing padding byte(s)\n",
                download_path_padding);

    if (!sendFileProtocolPacket(CTRL_HTTP_FILE_DOWNLOAD, data, data_len))
    {
        fprintf(stderr, "[D4H] failed to send command acknowledgement\n");
        return;
    }

    // 把配置快照和回调快照一并放入任务，避免后台线程读取随后可能被更新的配置对象。
    HttpDownloadTask *task = new HttpDownloadTask;
    task->file_name = file_name;
    task->file_size = file_size;
    task->checksum_method = checksum_method;
    task->checksum.swap(checksum);
    task->download_path = resolved_download_url;
    task->https_ca_file = config_.https_ca_file;
    pthread_mutex_lock(&file_transfer_mutex_);
    task->completion_handler = file_received_handler_;
    pthread_mutex_unlock(&file_transfer_mutex_);
    if (!startHttpDownload(task))
    {
        fprintf(stderr, "[D4H] failed to start download thread\n");
        delete task;
        return;
    }
    fprintf(stderr, "[D4H] command acknowledged, download queued: %s\n",
            file_name.c_str());
}

// ==================== 注册回调 ====================

/*
 * @brief 加载终端配置并注册控制协议回调。
 */
void MessageHandler::init()
{
    // 注册回调
    // 开机握手包
    udp_.registerHandler(CTRL_HELLO, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onHelloPacket(ctrl, data, data_len, src); });

    // 时间同步包
    udp_.registerHandler(CTRL_TIME_SYNC, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onTimeSyncPacket(ctrl, data, data_len, src); });

    // 密码包
    udp_.registerHandler(CTRL_SET_PASSWORD, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onSetPasswordPacket(ctrl, data, data_len, src); });

    // 配置包
    udp_.registerHandler(CTRL_CONFIG, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onConfigPacket(ctrl, data, data_len, src); });
    // 心跳包
    udp_.registerHandler(CTRL_HEARTBEAT, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onHeartbeatPacket(ctrl, data, data_len, src); });

    // 重启包
    udp_.registerHandler(CTRL_RESTART, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onRestartPacket(ctrl, data, data_len, src); });

    // 拍照包
    udp_.registerHandler(CTRL_PHOTO_SCHEDULE, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onPhotoSchedulePacket(ctrl, data, data_len, src); });

    // 拍照请求包
    udp_.registerHandler(CTRL_PHOTO_REQUEST, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onPhotoRequestPacket(ctrl, data, data_len, src); });

    // 拍照上传包
    udp_.registerHandler(CTRL_PHOTO_UPLOAD, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onPhotoUploadRequestPacket(ctrl, data, data_len, src); });

    // 拍照结束包
    udp_.registerHandler(CTRL_PHOTO_END, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onPhotoEndAckPacket(ctrl, data, data_len, src); });

    // 拍照重传包
    udp_.registerHandler(CTRL_PHOTO_RETRANSMIT, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onRetransmitPacket(ctrl, data, data_len, src); });

    // 智能分析告警查询/异常入站包；抓拍告警本身由终端主动发送 A7H。
    udp_.registerHandler(CTRL_AI_ALARM_REPORT, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onAiAlarmReportPacket(ctrl, data, data_len, src); });

    // 智能分析告警应答
    udp_.registerHandler(CTRL_AI_ALARM_ACK, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onAiAlarmAckPacket(ctrl, data, data_len, src); });

    // 启动视频包
    udp_.registerHandler(CTRL_START_AUDIO, [this](uint8_t, const uint8_t *data, size_t size, const struct sockaddr_in *) {
        onStartAudioPacket(data, size);
    });
    udp_.registerHandler(CTRL_STOP_AUDIO, [this](uint8_t, const uint8_t *data, size_t size, const struct sockaddr_in *) {
        onStopAudioPacket(data, size);
    });
    udp_.registerHandler(CTRL_START_VIDEO, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onStartVideoPacket(ctrl, data, data_len, src); });

    // 停止视频包
    udp_.registerHandler(CTRL_STOP_VIDEO, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onStopVideoPacket(ctrl, data, data_len, src); });

    // 文件下载包
    udp_.registerHandler(CTRL_HTTP_FILE_DOWNLOAD, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onHttpFileDownloadPacket(ctrl, data, data_len, src); });

    // 文件传输包
    udp_.registerHandler(CTRL_FILE_START, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onFileStartPacket(ctrl, data, data_len, src); });

    // 文件数据包
    udp_.registerHandler(CTRL_FILE_DATA, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onFileDataPacket(ctrl, data, data_len, src); });

    // 文件结束包
    udp_.registerHandler(CTRL_FILE_END, [this](uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
                         {
        this->deferHeartbeat(ctrl);
        this->onFileEndPacket(ctrl, data, data_len, src); });

    // 默认文件由统一模块生成；业务模块只负责读取及运行期间保存修改。
    if (!default_config::ensure(default_config::File::Device, config_file_path_) ||
        !loadConfig(config_file_path_))
    {
        fprintf(stderr, "[MessageHandler] Cannot load config; using in-memory defaults\n");
        setDefaultConfig();
    }
    heartbeat_interval_minutes_.store(config_.heartbeat_interval);

    fprintf(stderr, "[MessageHandler] initialized\n");
}

/*
 * @brief 在 UDP 监听线程启动后发送首次开机联络包，避免握手响应丢失。
 */
void MessageHandler::startProtocol()
{
    if (protocol_timer_started_)
        return;
    // 发送 hello 包以启动握手
    sendHello();
    // 发送心跳包
    sendHeartbeat(signal_strength_.load(), battery_voltage_.load());
    protocol_timer_stop_.store(false);
    int create_error = pthread_create(&protocol_timer_thread_, NULL,
                                      MessageHandler::protocolTimerThreadEntry, this);
    if (create_error != 0)
    {
        fprintf(stderr, "[MessageHandler] failed to start protocol timer: %s\n",
                strerror(create_error));
        return;
    }
    protocol_timer_started_ = true;
}

/*
 * @brief 停止协议定时、UDP 分发和广播，供主程序在关闭 UDP 前调用。
 */
void MessageHandler::stopProtocol()
{
    stopProtocolTimer();
    udp_.stopListen();
    audio_broadcast_.shutdown();
}

// ==================== 回调处理（原有） ====================

/*
 * @brief 开机联络 协议回调
 */
void MessageHandler::onHelloPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 先校验主站确认的协议版本，匹配后置握手完成标志；
    // 后续校时与周期业务以此状态为启动条件。
    fprintf(stderr, "[MessageHandler] onHelloPacket: data_len=%zu\n", data_len);
    if (data_len == 2)
    {
        uint16_t returned_version = ((uint16_t)data[0] << 8) | data[1];
        if (returned_version != PROTOCOL_VERSION)
        {
            fprintf(stderr,
                    "[MessageHandler] hello response version mismatch: recv=0x%04X, expected=0x%04X\n",
                    returned_version, PROTOCOL_VERSION);
            return;
        }
        bool first_confirmation = !hello_confirmed_.exchange(true);
        fprintf(stderr, "[MessageHandler] hello confirmed\n");
        if (first_confirmation && !time_synced_)
        {
            sendTimeSyncRequest(true);
        }
    }
    else if (data_len == 0)
    {
        fprintf(stderr, "[MessageHandler] hello request, reply\n");
        sendHello();
    }
    else
    {
        fprintf(stderr, "[MessageHandler] invalid hello data length: %zu\n", data_len);
    }
}

/*
 * @brief 时间同步协议回调
 */
void MessageHandler::onTimeSyncPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 区分主站下发时间与对本机请求的应答，按长度解析年月日时分秒；
    // 设置系统时间成功后更新校时状态和等待标志。
    fprintf(stderr, "[MessageHandler] onTimeSyncPacket: data_len=%zu\n", data_len);
    if (data_len == 6)
    {
        const auto now = std::chrono::steady_clock::now();
        bool late_response = false;
        bool requested_sync = false;

        pthread_mutex_lock(&time_sync_mutex_);
        if (time_sync_request_pending_)
        {
            requested_sync = true;
            late_response = now - last_time_sync_request_time_ >
                            std::chrono::seconds(TIME_SYNC_RESPONSE_TIMEOUT_SEC);
            time_sync_request_pending_ = false;
        }
        pthread_mutex_unlock(&time_sync_mutex_);

        if (late_response)
        {
            fprintf(stderr,
                    "[MessageHandler] rejected time sync response: delay exceeded %d seconds\n",
                    TIME_SYNC_RESPONSE_TIMEOUT_SEC);
            return;
        }

        uint8_t year = data[0];
        uint8_t month = data[1];
        uint8_t day = data[2];
        uint8_t hour = data[3];
        uint8_t minute = data[4];
        uint8_t second = data[5];
        if (!setSystemTime(year, month, day, hour, minute, second))
        {
            fprintf(stderr, "[MessageHandler] time sync failed, continue requesting\n");
            return;
        }
        time_synced_ = true;

        uint8_t response[18];
        response[0] = 0x68;
        memcpy(response + 1, udp_.getDeviceId(), 6);
        response[7] = CTRL_TIME_SYNC;
        response[8] = 0x00;
        response[9] = 0x06;
        memcpy(response + 10, data, 6);
        response[16] = UdpComm::calcChecksum(response, 1, 15);
        response[17] = END_CODE;
        if (udp_.send(response, 18))
        {
            fprintf(stderr, "[MessageHandler] time sync success (%s)\n",
                    requested_sync ? "requested" : "master initiated");
        }
        else
        {
            fprintf(stderr, "[MessageHandler] time sync response send failed\n");
        }
    }
    else if (data_len == 0)
    {
        fprintf(stderr, "[MessageHandler] time sync ack (no time)\n");
    }
}

/*
 * @brief 设置密码协议回调
 */
void MessageHandler::onSetPasswordPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 长度和旧密码校验通过后才替换新密码并持久化；
    // 错误路径返回协议错误应答，成功路径回显命令数据。
    fprintf(stderr, "[MessageHandler] onSetPasswordPacket: data_len=%zu\n", data_len);
    if (data_len != 8)
    {
        fprintf(stderr, "[MessageHandler] invalid password data length: %zu\n", data_len);
        return;
    }

    std::string old_pw((const char *)data, 4);
    std::string new_pw((const char *)data + 4, 4);
    if (old_pw != config_.password)
    {
        fprintf(stderr, "[MessageHandler] password mismatch\n");
        sendPasswordErrorResponse();
        return;
    }

    config_.password = new_pw;
    saveConfig(config_file_path_);

    uint8_t response[1 + 6 + 1 + 2 + 8 + 1 + 1];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x02;
    response[idx++] = 0x00;
    response[idx++] = 0x08;
    memcpy(response + idx, data, 8);
    idx += 8;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = END_CODE;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] password updated to '%s'\n", new_pw.c_str());
    }
    else
    {
        fprintf(stderr, "[MessageHandler] failed to send password update response\n");
    }
}

/*
 * @brief 配置协议回调
 */
void MessageHandler::onConfigPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 先校验配置数据长度与密码，再按协议偏移和端序解析候选配置；
    // 校验成功后更新内存与文件，并按原命令应答。
    fprintf(stderr, "[MessageHandler] onConfigPacket: data_len=%zu\n", data_len);
    if (data_len != CONFIG_DATA_LEN)
    {
        fprintf(stderr, "[MessageHandler] invalid config data length: %zu\n", data_len);
        return;
    }

    std::string password((const char *)data, 4);
    if (password != config_.password)
    {
        fprintf(stderr, "[MessageHandler] config password mismatch\n");
        sendConfigErrorResponse();
        return;
    }

    DeviceConfig new_cfg;
    new_cfg.password = config_.password;
    size_t offset = 4;
    new_cfg.heartbeat_interval = data[offset++];
    new_cfg.collect_interval = ((uint16_t)data[offset] << 8) | data[offset + 1];
    offset += 2;
    new_cfg.sleep_duration = ((uint16_t)data[offset] << 8) | data[offset + 1];
    offset += 2;
    new_cfg.online_duration = ((uint16_t)data[offset] << 8) | data[offset + 1];
    offset += 2;
    new_cfg.restart_day = data[offset++];
    new_cfg.restart_hour = data[offset++];
    new_cfg.restart_minute = data[offset++];
    new_cfg.cipher = std::string((const char *)data + offset, 4);

    updateConfig(new_cfg);
    saveConfig(config_file_path_);

    uint8_t response[1 + 6 + 1 + 2 + data_len + 1 + 1];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x03;
    response[idx++] = (data_len >> 8) & 0xFF;
    response[idx++] = data_len & 0xFF;
    memcpy(response + idx, data, data_len);
    idx += data_len;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = END_CODE;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] config updated\n");
    }
    else
    {
        fprintf(stderr, "[MessageHandler] config response send failed\n");
    }
}

/*
 * @brief 心跳协议回调
 */
void MessageHandler::onHeartbeatPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    if (data_len != 8)
    {
        fprintf(stderr, "[MessageHandler] invalid heartbeat data length: %zu, expected 8\n", data_len);
        return;
    }
    pthread_mutex_lock(&heartbeat_mutex_);
    // 检查是否有待处理的心跳响应，并比较数据是否匹配
    bool matches = heartbeat_response_pending_ &&
                   memcmp(data, last_heartbeat_data_, sizeof(last_heartbeat_data_)) == 0;
    // 匹配成功则清除待处理标志，匹配失败则打印错误信息
    if (matches)
        heartbeat_response_pending_ = false;
    pthread_mutex_unlock(&heartbeat_mutex_);
    // 匹配失败时打印错误信息并返回
    if (!matches)
    {
        fprintf(stderr, "[MessageHandler] heartbeat response does not match the last sent packet\n");
        return;
    }
    fprintf(stderr, "[MessageHandler] heartbeat response\n");
}

/*
 * @brief 重启协议回调
 */
void MessageHandler::onRestartPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                     const struct sockaddr_in *src)
{
    (void)ctrl;
    (void)src;
    if (data_len != 4)
    {
        fprintf(stderr, "[08H] invalid restart data length: %zu, expected 4\n", data_len);
        sendRestartErrorResponse();
        return;
    }

    const std::string password(reinterpret_cast<const char *>(data), 4);
    if (password != config_.password)
    {
        fprintf(stderr, "[08H] restart password mismatch\n");
        sendRestartErrorResponse();
        return;
    }

    // START_CODE + device_id + CTRL_RESTART + length(2) + data(4) + checksum + END_CODE
    uint8_t response[1 + 6 + 1 + 2 + 4 + 1 + 1];
    size_t idx = 0;
    response[idx++] = START_CODE;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = CTRL_RESTART;
    response[idx++] = 0x00;
    response[idx++] = 0x04;
    memcpy(response + idx, data, 4);
    idx += 4;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx++] = END_CODE;
    if (!udp_.send(response, idx))
    {
        fprintf(stderr, "[08H] restart response send failed; reboot cancelled\n");
        return;
    }

    fprintf(stderr, "[08H] restart response sent, rebooting device\n");
    sync();
    if (reboot(RB_AUTOBOOT) != 0)
    {
        fprintf(stderr, "[08H] reboot failed: %s (errno=%d)\n", strerror(errno), errno);
    }
}

/*
 * @brief 拍照时间表协议回调
 */
void MessageHandler::onPhotoSchedulePacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 先检查通道、组数和总长度是否一致，再逐组解析时间与预置位；
    // 只有全部通过后才替换并保存当前时间表。
    fprintf(stderr, "[MessageHandler] onPhotoSchedulePacket: data_len=%zu\n", data_len);
    if (data_len < 6)
    {
        fprintf(stderr, "[MessageHandler] photo schedule data too short\n");
        return;
    }

    std::string password((const char *)data, 4);
    if (password != config_.password)
    {
        fprintf(stderr, "[MessageHandler] photo schedule password mismatch\n");
        sendPhotoScheduleErrorResponse();
        return;
    }

    uint8_t channel = data[4];
    uint8_t group_count = data[5];
    if (data_len != (size_t)(6 + group_count * 3))
    {
        fprintf(stderr, "[MessageHandler] data length mismatch\n");
        return;
    }

    photo_channel_ = channel;
    photo_schedule_.clear();
    const uint8_t *group_data = data + 6;
    for (uint8_t i = 0; i < group_count; ++i)
    {
        PhotoScheduleEntry entry;
        entry.hour = group_data[i * 3];
        entry.minute = group_data[i * 3 + 1];
        entry.preset = group_data[i * 3 + 2];
        photo_schedule_.push_back(entry);
        fprintf(stderr, "[MessageHandler] group %u: %02u:%02u preset=%u\n",
                i, entry.hour, entry.minute, entry.preset);
    }

    saveConfig(config_file_path_);

    uint8_t response[1 + 6 + 1 + 2 + data_len + 1 + 1];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x82;
    response[idx++] = (data_len >> 8) & 0xFF;
    response[idx++] = data_len & 0xFF;
    memcpy(response + idx, data, data_len);
    idx += data_len;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    if (udp_.send(response, idx + 1))
    {
        fprintf(stderr, "[MessageHandler] photo schedule set success (%u groups)\n", group_count);
    }
    else
    {
        fprintf(stderr, "[MessageHandler] photo schedule response send failed\n");
    }
}

// ==================== 照片协议处理 ====================

/*
 * @brief 拍照协议回调
 */
void MessageHandler::onPhotoRequestPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 数据域：通道号 1 字节 + 预置位号 1 字节。
    if (data_len != 2)
    {
        fprintf(stderr, "[83H] invalid data length: %zu, expected 2\n", data_len);
        return;
    }
    uint8_t channel = data[0];
    uint8_t preset = data[1];

    fprintf(stderr, "[83H] photo request, preset=%d, channel=%u\n", preset, channel);

    // 原命令返回
    uint8_t response[1 + 6 + 1 + 2 + 2 + 1 + 1];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = 0x83;
    response[idx++] = 0x00;
    response[idx++] = 0x02;
    response[idx++] = channel;
    response[idx++] = preset;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    udp_.send(response, idx + 1);

    // 触发拍照上传（由主循环处理）
    g_photo_trigger_upload = 1;
    g_photo_upload_channel = channel;
    g_photo_upload_preset = preset;
    fprintf(stderr, "[83H] photo capture triggered, will request upload with 84H\n");
}

/*
 * @brief 拍照上传请求协议回调
 */
void MessageHandler::onPhotoUploadRequestPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 收到主站对上传请求的控制后，根据当前照片状态决定确认和后续发送；
    // 不匹配的状态不应覆盖已有照片会话。
    fprintf(stderr, "[84H] received ack from master, data_len=%zu\n", data_len);
    if (data_len != PHOTO_84H_DATA_LEN ||
        memcmp(data, photo_84h_payload_, PHOTO_84H_DATA_LEN) != 0)
    {
        fprintf(stderr, "[84H] ack does not match the outstanding request, ignoring\n");
        return;
    }
    if (photo_state_ == PHOTO_WAIT_84H_ACK)
    {
        photo_state_ = PHOTO_SENDING;
        fprintf(stderr, "[84H] ack received, start sending data packets.\n");
        send_next_packet();
    }
    else
    {
        fprintf(stderr, "[84H] unexpected ack, ignoring.\n");
    }
}

/*
 * @brief 拍照结束确认协议回调
 */
void MessageHandler::onPhotoEndAckPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    fprintf(stderr, "[86H] end ack (unexpected), data_len=%zu\n", data_len);
    // 实际 86H 应答由主站发送，这里只打印
}

/*
 * @brief 重传协议回调
 */
void MessageHandler::onRetransmitPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    // 先核对补包字段和包号范围，再查找照片缓存中的对应片段；
    // 只发送请求的有效包，错误包号不会产生越界读取。
    if (photo_state_ != PHOTO_ENDING)
    {
        fprintf(stderr, "[87H] unexpected packet while photo state=%d, ignoring\n", photo_state_);
        return;
    }
    if (data_len < 3)
    {
        fprintf(stderr, "[87H] invalid data length\n");
        return;
    }
    uint8_t channel = data[0];
    uint8_t preset = data[1];
    uint8_t packet_count = data[2];
    size_t expected_data_len = 3 + (size_t)packet_count * 2;

    if (data_len != expected_data_len)
    {
        fprintf(stderr, "[87H] data length mismatch: actual=%zu, expected=%zu\n",
                data_len, expected_data_len);
        return;
    }
    if (channel != photo_upload_channel_ || preset != photo_upload_preset_)
    {
        fprintf(stderr, "[87H] channel/preset mismatch: recv=%u/%u, current=%u/%u\n",
                channel, preset, photo_upload_channel_, photo_upload_preset_);
        return;
    }

    if (packet_count == 0)
    {
        fprintf(stderr, "[87H] all packets received, upload completed.\n");
        photo_state_ = PHOTO_IDLE;
        photo_data_.clear();
        packet_sent_.clear();
        return;
    }

    fprintf(stderr, "[87H] retransmit request: ch=%u preset=%u count=%u\n", channel, preset, packet_count);

    if (photo_data_.empty())
    {
        fprintf(stderr, "[87H] no photo data in memory, cannot retransmit\n");
        return;
    }

    for (uint8_t i = 0; i < packet_count; ++i)
    {
        uint16_t packet_num = (data[3 + i * 2] << 8) | data[3 + i * 2 + 1];
        if (packet_num >= 1 && packet_num <= total_packets_)
        {
            size_t offset = (packet_num - 1) * PACKET_SIZE;
            size_t this_size = std::min(PACKET_SIZE, photo_data_.size() - offset);
            if (offset < photo_data_.size())
            {
                uint8_t packet[2048];
                size_t idx = 0;
                packet[idx++] = 0x68;
                memcpy(packet + idx, udp_.getDeviceId(), 6);
                idx += 6;
                packet[idx++] = 0x85;
                uint16_t data_len_pkt = 4 + this_size;
                packet[idx++] = (data_len_pkt >> 8) & 0xFF;
                packet[idx++] = data_len_pkt & 0xFF;
                packet[idx++] = photo_upload_channel_;
                packet[idx++] = photo_upload_preset_;
                packet[idx++] = (packet_num >> 8) & 0xFF;
                packet[idx++] = packet_num & 0xFF;
                memcpy(packet + idx, photo_data_.data() + offset, this_size);
                idx += this_size;
                packet[idx] = UdpComm::calcChecksum(packet, 1, idx - 1);
                idx++;
                packet[idx] = 0x16;
                udp_.send(packet, idx + 1);
                fprintf(stderr, "[87H] resent packet %u\n", packet_num);
            }
        }
    }

    photo_state_ = PHOTO_WAIT_END;
    photo_last_packet_time_ = std::chrono::steady_clock::now();
    fprintf(stderr, "[87H] requested packets resent, wait 2 seconds then send 86H\n");
}

/*
 * @brief A7H 入站查询/异常报文
 */
void MessageHandler::onAiAlarmReportPacket(uint8_t ctrl, const uint8_t *data,
                                            size_t data_len, const struct sockaddr_in *src)
{
    (void)ctrl;
    (void)src;

    // 部分主站错误地以 A7H（而非 AAH）返回 9 字节告警应答，兼容该行为。
    if (data && data_len == 9)
    {
        bool matched_ack = false;
        pthread_mutex_lock(&ai_alarm_mutex_);
        if (ai_alarm_pending_ &&
            memcmp(data, ai_alarm_ack_key_, sizeof(ai_alarm_ack_key_)) == 0)
        {
            matched_ack = true;
            ai_alarm_pending_ = false;
            ai_alarm_payload_.clear();
            ai_alarm_image_path_.clear();
            ai_alarm_retry_count_ = 0;
        }
        pthread_mutex_unlock(&ai_alarm_mutex_);
        if (matched_ack)
        {
            fprintf(stderr, "[A7H] compatible alarm acknowledgement: status=0x%02X (%s)\n",
                    data[8], data[8] == 0x00 ? "success" : "failure");
            return;
        }
    }

    if (data && data_len == 2 && data[0] == 0xFF && data[1] == 0xFF)
    {
        // 历史告警查询的具体回放协议未在本次抓拍上报需求中启用。
        fprintf(stderr, "[A7H] historical alarm query received (FFFF); replay is disabled\n");
        return;
    }

    if (!data || data_len < 9 || data[8] == 0 ||
        data_len != 9 + (size_t)data[8] * 6)
    {
        fprintf(stderr, "[A7H] invalid inbound alarm report: data_len=%zu, targets=%u\n",
                data_len, data_len > 8 ? data[8] : 0);
        return;
    }

    fprintf(stderr, "[A7H] inbound alarm report ignored: data_len=%zu, targets=%u\n",
            data_len, data[8]);
}

/*
 * @brief 抓拍时上报智能分析告警（A7H），收到主站 AAH 后停止重发。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool MessageHandler::report_ai_alarm(uint8_t channel, uint8_t preset,
                                     const std::vector<AiAlarmTarget> &targets,
                                     const std::string &image_path)
{
    // 先把通道、预置位、时间和目标列表序列化为 A7H 数据域；
    // 锁内拒绝覆盖在途告警并保存 AAH 匹配键，随后触发首包发送。
    if (targets.empty())
    {
        fprintf(stderr, "[A7H] no targets, report skipped\n");
        return false;
    }

    const size_t target_count = std::min<size_t>(targets.size(), 255);
    std::vector<uint8_t> payload;
    payload.reserve(9 + target_count * 6);
    payload.push_back(channel);
    payload.push_back(preset);
    if (photo_state_ == PHOTO_IDLE || photo_upload_channel_ != channel ||
        photo_upload_preset_ != preset)
    {
        fprintf(stderr, "[A7H] matching photo transfer is not active, report skipped\n");
        return false;
    }
    payload.insert(payload.end(), photo_time_, photo_time_ + sizeof(photo_time_));
    payload.push_back((uint8_t)target_count);
    for (size_t i = 0; i < target_count; ++i)
    {
        const AiAlarmTarget &target = targets[i];
        payload.push_back(target.type);
        payload.push_back(target.confidence);
        payload.push_back(target.left);
        payload.push_back(target.top);
        payload.push_back(target.right);
        payload.push_back(target.bottom);
    }
    const size_t expected_payload_size = 9 + target_count * 6;
    if (payload.size() != expected_payload_size)
    {
        fprintf(stderr, "[A7H] invalid payload size: actual=%zu, expected=%zu, targets=%zu\n",
                payload.size(), expected_payload_size, target_count);
        return false;
    }

    pthread_mutex_lock(&ai_alarm_mutex_);
    if (ai_alarm_pending_)
    {
        pthread_mutex_unlock(&ai_alarm_mutex_);
        fprintf(stderr, "[A7H] previous alarm is still pending, report skipped\n");
        return false;
    }
    ai_alarm_payload_.swap(payload);
    ai_alarm_image_path_ = image_path;
    memcpy(ai_alarm_ack_key_, ai_alarm_payload_.data(), sizeof(ai_alarm_ack_key_));
    ai_alarm_retry_count_ = 0;
    ai_alarm_pending_ = true;
    pthread_mutex_unlock(&ai_alarm_mutex_);

    send_ai_alarm();
    return true;
}

/*
 * @brief A7H 重发耗尽后保存告警数据域
 */
void MessageHandler::save_pending_ai_alarm(const std::vector<uint8_t> &payload,
                                           const std::string &image_path)
{
    // 为重试耗尽的告警保留数据域与关联图片路径，便于后续诊断和补偿；
    // 写盘异常仅记录日志，不继续无限重发。
    if (payload.empty() || image_path.empty())
        return;

    const std::string alarm_path = image_path + ".a7h";
    std::ofstream file(alarm_path.c_str(), std::ios::binary | std::ios::trunc);
    if (!file)
    {
        fprintf(stderr, "[A7H] failed to save pending alarm: %s\n", alarm_path.c_str());
        return;
    }
    file.write(reinterpret_cast<const char *>(payload.data()), payload.size());
    if (!file)
    {
        fprintf(stderr, "[A7H] failed to write pending alarm: %s\n", alarm_path.c_str());
        return;
    }
    fprintf(stderr, "[A7H] saved unacknowledged alarm with image: %s\n", alarm_path.c_str());
}

/*
 * @brief 发送 A7H 智能分析告警
 */
void MessageHandler::send_ai_alarm()
{
    // 从锁保护的缓存取得待发数据，组装 A7H 帧并发送；
    // 按发送结果和重试策略更新计数与发送时刻。
    std::vector<uint8_t> payload;
    int attempt = 0;
    pthread_mutex_lock(&ai_alarm_mutex_);
    if (!ai_alarm_pending_ || ai_alarm_retry_count_ >= AI_ALARM_MAX_ATTEMPTS)
    {
        pthread_mutex_unlock(&ai_alarm_mutex_);
        return;
    }
    payload = ai_alarm_payload_;
    attempt = ++ai_alarm_retry_count_;
    ai_alarm_last_send_time_ = std::chrono::steady_clock::now();
    pthread_mutex_unlock(&ai_alarm_mutex_);

    if (payload.size() < 9 || payload[8] == 0 ||
        payload.size() != 9 + (size_t)payload[8] * 6)
    {
        fprintf(stderr, "[A7H] malformed payload rejected: data_len=%zu, targets=%u\n",
                payload.size(), payload.size() > 8 ? payload[8] : 0);
        return;
    }

    std::vector<uint8_t> packet;
    packet.reserve(1 + 6 + 1 + 2 + payload.size() + 2);
    packet.push_back(0x68);
    const uint8_t *device_id = udp_.getDeviceId();
    packet.insert(packet.end(), device_id, device_id + 6);
    packet.push_back(CTRL_AI_ALARM_REPORT);
    packet.push_back((uint8_t)((payload.size() >> 8) & 0xFF));
    packet.push_back((uint8_t)(payload.size() & 0xFF));
    packet.insert(packet.end(), payload.begin(), payload.end());
    packet.push_back(UdpComm::calcChecksum(packet.data(), 1, packet.size() - 1));
    packet.push_back(0x16);
    if (udp_.send(packet.data(), packet.size()))
    {
        fprintf(stderr, "[A7H] sent intelligent alarm (attempt %d/%d), data_len=%zu, targets=%u\n",
                attempt, AI_ALARM_MAX_ATTEMPTS, payload.size(), payload[8]);
        fprintf(stderr, "[A7H] data: ");
        for (size_t i = 0; i < payload.size(); ++i)
            fprintf(stderr, "%02X%s", payload[i], i + 1 == payload.size() ? "" : " ");
        fprintf(stderr, "\n");
    }
    else
    {
        fprintf(stderr, "[A7H] send intelligent alarm failed (attempt %d/%d)\n",
                attempt, AI_ALARM_MAX_ATTEMPTS);
    }
}

/*
 * @brief AAH 智能分析告警应答
 */
void MessageHandler::onAiAlarmAckPacket(uint8_t ctrl, const uint8_t *data,
                                        size_t data_len, const struct sockaddr_in *src)
{
    // 检查 AAH 数据长度，并在锁内比较通道、预置位和时间键；
    // 只有完全匹配才结束当前 A7H 重试，过期应答不会清空新告警。
    (void)ctrl;
    (void)src;
    if (!data || data_len != 9)
    {
        fprintf(stderr, "[AAH] invalid acknowledgement length: %zu, expected 9\n", data_len);
        return;
    }

    bool matched = false;
    pthread_mutex_lock(&ai_alarm_mutex_);
    if (ai_alarm_pending_ && memcmp(data, ai_alarm_ack_key_, sizeof(ai_alarm_ack_key_)) == 0)
    {
        matched = true;
        ai_alarm_pending_ = false;
        ai_alarm_payload_.clear();
        ai_alarm_image_path_.clear();
        ai_alarm_retry_count_ = 0;
    }
    pthread_mutex_unlock(&ai_alarm_mutex_);
    if (!matched)
    {
        fprintf(stderr, "[AAH] acknowledgement does not match the outstanding A7H\n");
        return;
    }

    fprintf(stderr, "[AAH] intelligent alarm acknowledgement: status=0x%02X (%s)\n",
            data[8], data[8] == 0x00 ? "success" : "failure");
}

// ==================== 照片上传核心函数 ====================
/*
 * @brief 照片上传接口（供主循环调用）
 * @return 成功提交到照片上传状态机时返回 true；忙或参数无效时返回 false。
 */
bool MessageHandler::start_photo_transfer(const uint8_t *data, size_t size, uint8_t channel,
                                          uint8_t preset, uint64_t capture_timestamp_ms)
{
    if (photo_state_ != PHOTO_IDLE)
    {
        fprintf(stderr, "[photo] busy, cannot start new transfer\n");
        return false;
    }
    if (!data || size == 0)
    {
        fprintf(stderr, "[photo] invalid data\n");
        return false;
    }
    size_t packet_count = (size + PACKET_SIZE - 1) / PACKET_SIZE;
    if (packet_count > 0xFFFF)
    {
        fprintf(stderr, "[photo] image too large: %zu packets exceeds protocol limit\n", packet_count);
        return false;
    }

    photo_data_.resize(size);
    memcpy(photo_data_.data(), data, size);

    const auto capture_time = capture_timestamp_ms == 0
                                  ? std::chrono::system_clock::now()
                                  : std::chrono::system_clock::time_point(
                                        std::chrono::milliseconds(capture_timestamp_ms));
    const time_t capture_seconds = std::chrono::system_clock::to_time_t(capture_time);
    struct tm local_time;
    if (localtime_r(&capture_seconds, &local_time) == NULL)
    {
        fprintf(stderr, "[photo] failed to get capture time\n");
        photo_data_.clear();
        return false;
    }
    photo_time_[0] = local_time.tm_year % 100;
    photo_time_[1] = local_time.tm_mon + 1;
    photo_time_[2] = local_time.tm_mday;
    photo_time_[3] = local_time.tm_hour;
    photo_time_[4] = local_time.tm_min;
    photo_time_[5] = local_time.tm_sec;

    photo_upload_channel_ = channel;
    photo_upload_preset_ = preset;
    total_packets_ = (uint16_t)packet_count;
    current_packet_index_ = 1;
    packet_sent_.assign(total_packets_, false);
    photo_retry_count_ = 0;

    // 所有图像上传都必须先发送 84H，并等待主站原样应答后才能发送 85H。
    photo_state_ = PHOTO_WAIT_84H_ACK;
    photo_84h_retry_count_ = 0;
    photo_84h_last_send_time_ = std::chrono::steady_clock::now();

    memcpy(photo_84h_payload_, photo_time_, 6);
    photo_84h_payload_[6] = photo_upload_channel_;
    photo_84h_payload_[7] = photo_upload_preset_;
    photo_84h_payload_[8] = (total_packets_ >> 8) & 0xFF;
    photo_84h_payload_[9] = total_packets_ & 0xFF;

    fprintf(stderr, "[photo] start transfer: total_packets=%u, size=%zu, ch=%u, preset=%u\n",
            total_packets_, size, channel, preset);

    send_84h_request();
    return true;
}

/*
 * @brief 照片传输内部函数
 */
void MessageHandler::send_84h_request()
{
    // 构造照片上传请求并保留相同数据供后续重试；
    // 主站确认之前不进入照片分包发送阶段。
    if (photo_state_ != PHOTO_WAIT_84H_ACK)
    {
        return;
    }

    uint8_t packet[1 + 6 + 1 + 2 + PHOTO_84H_DATA_LEN + 1 + 1];
    size_t idx = 0;
    packet[idx++] = 0x68;
    memcpy(packet + idx, udp_.getDeviceId(), 6);
    idx += 6;
    packet[idx++] = 0x84;
    packet[idx++] = 0x00;
    packet[idx++] = PHOTO_84H_DATA_LEN;
    memcpy(packet + idx, photo_84h_payload_, PHOTO_84H_DATA_LEN);
    idx += PHOTO_84H_DATA_LEN;
    packet[idx] = UdpComm::calcChecksum(packet, 1, idx - 1);
    idx++;
    packet[idx] = 0x16;

    photo_84h_last_send_time_ = std::chrono::steady_clock::now();
    photo_84h_retry_count_++;
    if (udp_.send(packet, idx + 1))
    {
        fprintf(stderr, "[84H] sent request (attempt %d/%d)\n",
                photo_84h_retry_count_, PHOTO_84H_MAX_ATTEMPTS);
    }
    else
    {
        fprintf(stderr, "[84H] send request failed (attempt %d/%d)\n",
                photo_84h_retry_count_, PHOTO_84H_MAX_ATTEMPTS);
    }
}

/*
 * @brief 发送下一包照片数据
 */
void MessageHandler::send_next_packet()
{
    if (photo_state_ != PHOTO_SENDING)
        return;
    if (current_packet_index_ > total_packets_)
    {
        photo_state_ = PHOTO_WAIT_END;
        photo_last_packet_time_ = std::chrono::steady_clock::now();
        fprintf(stderr, "[85H] all packets sent, wait 2 seconds then send 86H\n");
        return;
    }

    size_t offset = (current_packet_index_ - 1) * PACKET_SIZE;
    size_t this_size = std::min(PACKET_SIZE, photo_data_.size() - offset);
    uint8_t packet[2048];
    size_t idx = 0;
    packet[idx++] = 0x68;
    memcpy(packet + idx, udp_.getDeviceId(), 6);
    idx += 6;
    packet[idx++] = 0x85;
    uint16_t data_len = 4 + this_size;
    packet[idx++] = (data_len >> 8) & 0xFF;
    packet[idx++] = data_len & 0xFF;
    packet[idx++] = photo_upload_channel_;
    packet[idx++] = photo_upload_preset_;
    packet[idx++] = (current_packet_index_ >> 8) & 0xFF;
    packet[idx++] = current_packet_index_ & 0xFF;
    memcpy(packet + idx, photo_data_.data() + offset, this_size);
    idx += this_size;
    packet[idx] = UdpComm::calcChecksum(packet, 1, idx - 1);
    idx++;
    packet[idx] = 0x16;

    if (udp_.send(packet, idx + 1))
    {
        packet_sent_[current_packet_index_ - 1] = true;
        // 打印进度，每 100 个包打印一次
        if (current_packet_index_ % 100 == 0 || current_packet_index_ == total_packets_)
        {
            fprintf(stderr, "[85H] sent packet %u/%u, size=%zu\n", current_packet_index_, total_packets_, this_size);
        }
        current_packet_index_++;
    }
    else
    {
        fprintf(stderr, "[85H] send packet %u failed\n", current_packet_index_);
    }
}

/*
 * @brief 发送照片结束包
 */
void MessageHandler::send_photo_end()
{
    // 使用当前照片会话标识构造 86H 结束包；
    // 发送后进入等待结束确认的状态，并记录重发时刻。
    if (photo_retry_count_ >= PHOTO_86H_MAX_ATTEMPTS)
        return;
    photo_state_ = PHOTO_ENDING;
    uint8_t packet[1 + 6 + 1 + 2 + 2 + 1 + 1];
    size_t idx = 0;
    packet[idx++] = 0x68;
    memcpy(packet + idx, udp_.getDeviceId(), 6);
    idx += 6;
    packet[idx++] = 0x86;
    packet[idx++] = 0x00;
    packet[idx++] = 0x02;
    packet[idx++] = photo_upload_channel_;
    packet[idx++] = photo_upload_preset_;
    packet[idx] = UdpComm::calcChecksum(packet, 1, idx - 1);
    idx++;
    packet[idx] = 0x16;

    photo_retry_count_++;
    photo_send_start_time_ = std::chrono::steady_clock::now();
    if (udp_.send(packet, idx + 1))
    {
        fprintf(stderr, "[86H] sent end marker (attempt %d/%d)\n",
                photo_retry_count_, PHOTO_86H_MAX_ATTEMPTS);
    }
    else
    {
        fprintf(stderr, "[86H] send end marker failed (attempt %d/%d)\n",
                photo_retry_count_, PHOTO_86H_MAX_ATTEMPTS);
    }
}

// ==================== 定时任务 ====================
/*
 * @brief 推进握手、校时、心跳、照片和告警重试等周期状态机。
 */
void MessageHandler::tick()
{
    auto now = std::chrono::steady_clock::now();

    if (!hello_confirmed_)
    {
        bool hello_due = false;
        pthread_mutex_lock(&protocol_mutex_);
        hello_due = now - last_hello_send_time_ >= std::chrono::seconds(60);
        pthread_mutex_unlock(&protocol_mutex_);
        if (hello_due)
        {
            sendHello();
        }
        return;
    }

    if (!time_synced_)
    {
        sendTimeSyncRequest();
    }

    uint64_t interval_sec = heartbeat_interval_minutes_.load() * 60;
    if (interval_sec == 0)
        interval_sec = 60;
    if (isHeartbeatDue(now, interval_sec))
    {
        sendHeartbeat(signal_strength_.load(), battery_voltage_.load());
    }

    // 终端主动拍照上传：每 20 分钟先拍照，之后发送 84H 并等待主站应答。
    if (photo_state_ == PHOTO_IDLE && !g_photo_trigger_upload &&
        now - last_periodic_photo_time_ >= std::chrono::seconds(PHOTO_PERIODIC_INTERVAL_SEC))
    {
        g_photo_trigger_upload = 1;
        g_photo_upload_channel = photo_channel_;
        g_photo_upload_preset = 0;
        last_periodic_photo_time_ = now;
        fprintf(stderr, "[84H] periodic photo capture triggered\n");
    }

    bool retry_ai_alarm = false;
    bool drop_ai_alarm = false;
    std::vector<uint8_t> expired_ai_alarm_payload;
    std::string expired_ai_alarm_image_path;
    pthread_mutex_lock(&ai_alarm_mutex_);
    if (ai_alarm_pending_ &&
        now - ai_alarm_last_send_time_ >= std::chrono::seconds(AI_ALARM_RETRY_INTERVAL_SEC))
    {
        if (ai_alarm_retry_count_ < AI_ALARM_MAX_ATTEMPTS)
            retry_ai_alarm = true;
        else
        {
            ai_alarm_pending_ = false;
            expired_ai_alarm_payload.swap(ai_alarm_payload_);
            expired_ai_alarm_image_path.swap(ai_alarm_image_path_);
            ai_alarm_retry_count_ = 0;
            drop_ai_alarm = true;
        }
    }
    pthread_mutex_unlock(&ai_alarm_mutex_);
    if (retry_ai_alarm)
        send_ai_alarm();
    if (drop_ai_alarm)
    {
        save_pending_ai_alarm(expired_ai_alarm_payload, expired_ai_alarm_image_path);
        fprintf(stderr, "[A7H] no acknowledgement after %d attempts, give up\n",
                AI_ALARM_MAX_ATTEMPTS);
    }

    // ---------- 照片状态机 ----------
    if (photo_state_ == PHOTO_WAIT_84H_ACK)
    {
        if (now - photo_84h_last_send_time_ >=
            std::chrono::seconds(PHOTO_84H_RETRY_INTERVAL_SEC))
        {
            if (photo_84h_retry_count_ < PHOTO_84H_MAX_ATTEMPTS)
            {
                send_84h_request();
            }
            else
            {
                photo_state_ = PHOTO_IDLE;
                photo_data_.clear();
                packet_sent_.clear();
                fprintf(stderr, "[84H] no ack after %d attempts, give up\n",
                        PHOTO_84H_MAX_ATTEMPTS);
            }
        }
        return;
    }

    if (photo_state_ == PHOTO_SENDING)
    {
        if (current_packet_index_ <= total_packets_)
        {
            send_next_packet();
        }
        else
        {
            photo_state_ = PHOTO_WAIT_END;
            photo_last_packet_time_ = now;
            fprintf(stderr, "[85H] all packets sent, wait 2 seconds then send 86H\n");
        }
        return;
    }

    if (photo_state_ == PHOTO_WAIT_END)
    {
        if (now - photo_last_packet_time_ >= std::chrono::seconds(2))
        {
            if (photo_retry_count_ < PHOTO_86H_MAX_ATTEMPTS)
            {
                send_photo_end();
            }
            else
            {
                photo_state_ = PHOTO_IDLE;
                photo_data_.clear();
                packet_sent_.clear();
                fprintf(stderr, "[86H] give up after %d attempts\n", PHOTO_86H_MAX_ATTEMPTS);
            }
        }
        return;
    }

    if (photo_state_ == PHOTO_ENDING)
    {
        if (now - photo_send_start_time_ >= std::chrono::seconds(PHOTO_86H_RETRY_INTERVAL_SEC))
        {
            if (photo_retry_count_ < PHOTO_86H_MAX_ATTEMPTS)
            {
                send_photo_end();
            }
            else
            {
                photo_state_ = PHOTO_IDLE;
                photo_data_.clear();
                packet_sent_.clear();
                fprintf(stderr, "[86H] give up after %d attempts\n", PHOTO_86H_MAX_ATTEMPTS);
            }
        }
    }
}

// ==================== 系统时间设置 ====================

/*
 * @brief 系统时间
 * @return 日期通过校验且系统时间设置成功时返回 true，否则返回 false。
 */
bool MessageHandler::setSystemTime(uint8_t year, uint8_t month, uint8_t day,
                                   uint8_t hour, uint8_t minute, uint8_t second)
{
    // 先检查日期时间分量并转换为 struct tm，再调用系统时间接口；
    // 系统权限或非法日期导致失败，成功后才允许设置校时完成标志。
    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59)
    {
        fprintf(stderr, "[MessageHandler] invalid time sync value\n");
        return false;
    }

    struct tm tm_time;
    memset(&tm_time, 0, sizeof(tm_time));
    tm_time.tm_year = 2000 + year - 1900;
    tm_time.tm_mon = month - 1;
    tm_time.tm_mday = day;
    tm_time.tm_hour = hour;
    tm_time.tm_min = minute;
    tm_time.tm_sec = second;
    tm_time.tm_isdst = -1;
    time_t t = mktime(&tm_time);
    if (t == -1 || tm_time.tm_year != 2000 + year - 1900 ||
        tm_time.tm_mon != month - 1 || tm_time.tm_mday != day ||
        tm_time.tm_hour != hour || tm_time.tm_min != minute || tm_time.tm_sec != second)
    {
        fprintf(stderr, "[MessageHandler] mktime failed\n");
        return false;
    }

    struct timeval tv = {t, 0};
    if (settimeofday(&tv, NULL) != 0)
    {
        perror("settimeofday");
        return false;
    }

    fprintf(stderr, "[MessageHandler] system time set to %04u-%02u-%02u %02u:%02u:%02u\n",
            2000 + year, month, day, hour, minute, second);
    return true;
}

// ==================== 启动摄像视频传输 (0x89) ====================

/*
 * @brief 开始视频协议回调
 */
void MessageHandler::onStartVideoPacket(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)
{
    fprintf(stderr, "[MessageHandler] onStartVideoPacket: data_len=%zu\n", data_len);
    if (data_len != 13)
    {
        fprintf(stderr, "[MessageHandler] invalid video start data length: %zu\n", data_len);
        sendStartVideoError(1, 3, 0);
        return;
    }

    uint8_t channel = data[0];
    uint8_t stream_type = data[1];
    uint8_t protocol = data[2];
    uint32_t ip = ((uint32_t)data[3] << 24) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 8) | data[6];
    uint16_t port = ((uint16_t)data[7] << 8) | data[8];
    uint32_t ssrc = ((uint32_t)data[9] << 24) | ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 8) | data[12];

    fprintf(stderr, "[MessageHandler] start video: ch=%u, type=%u, proto=%u, ip=%d.%d.%d.%d, port=%u, ssrc=%08X\n",
            channel, stream_type, protocol,
            (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
            port, ssrc);

    // 参数检查
    if (channel < 1 || channel > 2)
    {
        fprintf(stderr, "[MessageHandler] invalid channel %u\n", channel);
        sendStartVideoError(channel, 3, ssrc);
        return;
    }
    if (stream_type > 2)
    {
        fprintf(stderr, "[MessageHandler] invalid stream type %u\n", stream_type);
        sendStartVideoError(channel, 3, ssrc);
        return;
    }
    if (protocol != 0 && protocol != 1)
    {
        fprintf(stderr, "[MessageHandler] invalid protocol %u\n", protocol);
        sendStartVideoError(channel, 3, ssrc);
        return;
    }

    // 当前只有一套 RTP socket/队列，任一通道活动时都不能覆盖会话参数。
    pthread_mutex_lock(&video_mutex_);
    const bool video_already_active = video_state_.active.load();
    pthread_mutex_unlock(&video_mutex_);
    if (video_already_active)
    {
        fprintf(stderr, "[MessageHandler] another video session is already active\n");
        sendStartVideoError(channel, 1, ssrc);
        return;
    }

    const bool rtp_tcp_mode = (protocol == 1);
    fprintf(stderr, "[RTP] Protocol mode set to %s (protocol=%d)\n",
            rtp_tcp_mode ? "TCP" : "UDP", protocol);

    // 模拟电量充足
    // 若实际需电量检查，可在此判断，返回错误码2

    VideoTransportStartHandler start_handler;

    // 保存状态（加锁）
    pthread_mutex_lock(&video_mutex_);
    video_state_.channel = channel;
    video_state_.stream_type = stream_type;
    video_state_.protocol = protocol;
    // sockaddr_in.sin_addr.s_addr 使用网络字节序。
    video_state_.dest_ip = htonl(ip);
    video_state_.dest_port = port;
    video_state_.ssrc = ssrc;
    // 先提交会话状态，确保传输层触发的首个 IDR
    // 不会被编码线程按“未传输”丢弃；配置期间传输层自身仍禁止入队。
    video_state_.active.store(true);
    start_handler = video_transport_start_handler_;
    pthread_mutex_unlock(&video_mutex_);

    if (!start_handler || !start_handler(rtp_tcp_mode, htonl(ip), port, ssrc))
    {
        pthread_mutex_lock(&video_mutex_);
        video_state_.active.store(false);
        pthread_mutex_unlock(&video_mutex_);
        fprintf(stderr, "[MessageHandler] video transport start failed\n");
        sendStartVideoError(channel, 4, ssrc);
        return;
    }

    // 原命令返回
    uint8_t response[1 + 6 + 1 + 2 + data_len + 1 + 1];
    size_t idx = 0;
    response[idx++] = 0x68;
    memcpy(response + idx, udp_.getDeviceId(), 6);
    idx += 6;
    response[idx++] = CTRL_START_VIDEO;
    response[idx++] = (data_len >> 8) & 0xFF;
    response[idx++] = data_len & 0xFF;
    memcpy(response + idx, data, data_len);
    idx += data_len;
    response[idx] = UdpComm::calcChecksum(response, 1, idx - 1);
    idx++;
    response[idx] = 0x16;
    udp_.send(response, idx + 1);

    fprintf(stderr, "[MessageHandler] video transmission started to %d.%d.%d.%d:%u (SSRC=%08X)\n",
            (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF, port, ssrc);
}

// ==================== 终止摄像视频传输 (0x8A) ====================

/*
 * @brief 停止视频协议回调
 */
void MessageHandler::onStopVideoPacket(uint8_t ctrl, const uint8_t *data, size_t data_len,
                                       const struct sockaddr_in *src)
{
    // 锁内校验通道、码流和 SSRC，仅匹配会话才清除 active；
    // 停止传输回调在解锁后执行，避免持状态锁进入网络资源清理。
    (void)ctrl;
    (void)src;
    if (data_len != 6)
    {
        fprintf(stderr, "[8AH] invalid stop video data length: %zu, expected 6\n", data_len);
        return;
    }

    const uint8_t channel = data[0];
    const uint8_t stream_type = data[1];
    const uint32_t ssrc = ((uint32_t)data[2] << 24) |
                          ((uint32_t)data[3] << 16) |
                          ((uint32_t)data[4] << 8) |
                          (uint32_t)data[5];
    uint16_t result_code = 0;

    pthread_mutex_lock(&video_mutex_);
    if (channel < 1 || channel > 2 ||
        (video_state_.active.load() && channel != video_state_.channel))
    {
        result_code = 2;
    }
    else if (!video_state_.active.load() ||
             stream_type != video_state_.stream_type ||
             ssrc != video_state_.ssrc)
    {
        result_code = 1;
    }
    else
    {
        video_state_.active = false;
    }
    VideoTransportStopHandler stop_handler = video_transport_stop_handler_;
    pthread_mutex_unlock(&video_mutex_);

    if (result_code == 0)
    {
        if (stop_handler)
            stop_handler();
        fprintf(stderr, "[8AH] video transmission stopped: channel=%u, type=%u, ssrc=%08X\n",
                channel, stream_type, ssrc);
    }
    else
    {
        fprintf(stderr, "[8AH] stop rejected: channel=%u, type=%u, ssrc=%08X, result=%u\n",
                channel, stream_type, ssrc, result_code);
    }
    sendStopVideoResponse(channel, result_code, ssrc);
}

/*
 * @brief 按通道、两字节结果码和 SSRC 构造 A2H/A3H 应答。
 * @note 数据域固定 7 字节：通道 1 字节、结果码 2 字节、SSRC 4 字节；多字节字段为大端。
 */
void MessageHandler::sendAudioResult(uint8_t ctrl, uint8_t channel, uint16_t result, uint32_t ssrc)
{
    const uint8_t payload[] = {channel, uint8_t(result >> 8), uint8_t(result),
        uint8_t(ssrc >> 24), uint8_t(ssrc >> 16), uint8_t(ssrc >> 8), uint8_t(ssrc)};
    (void)sendFileProtocolPacket(ctrl, payload, sizeof(payload));
}

/*
 * @brief 处理 A2H 广播请求，先回显原命令再启动接收。
 */
void MessageHandler::onStartAudioPacket(const uint8_t *data, size_t size)
{
    // 先准备音频与 socket，失败则返回 7 字节错误数据域；
    // 原命令回显发送成功后才创建接收线程，回显失败立即撤销预留资源。
    const uint8_t channel = data && size ? data[0] : 0;
    const uint32_t ssrc = data && size >= 27 ? readBigEndian32(data + 23) : 0;
    const uint16_t result = audio_broadcast_.prepare(data, size, udp_.getDeviceId());
    if (result)
    {
        std::fprintf(stderr, "[A2H] response channel=%u result=%u ssrc=%08X\n", channel, result, ssrc);
        sendAudioResult(CTRL_START_AUDIO, channel, result, ssrc);
        return;
    }
    if (!sendFileProtocolPacket(CTRL_START_AUDIO, data, size))
    {
        audio_broadcast_.shutdown();
        return;
    }
    std::fprintf(stderr, "[A2H] response channel=%u result=0 ssrc=%08X (request echoed)\n", channel, ssrc);
    audio_broadcast_.activate();
}

/*
 * @brief 校验 A3H 数据长度和会话标识并返回停止结果。
 */
void MessageHandler::onStopAudioPacket(const uint8_t *data, size_t size)
{
    // 固定长度校验后从大端字段读取 SSRC；
    // 停止结果总是回传请求中的通道和会话标识，便于主站匹配应答。
    const uint8_t channel = data && size ? data[0] : 0;
    const uint32_t ssrc = data && size >= 5 ? readBigEndian32(data + 1) : 0;
    std::fprintf(stderr, "[A3H] request len=%zu channel=%u request_ssrc=%08X\n", size, channel, ssrc);
    const uint16_t result = size == 5 ? audio_broadcast_.stop(channel, ssrc) : 3;
    std::fprintf(stderr, "[A3H] response channel=%u result=%u ssrc=%08X\n", channel, result, ssrc);
    sendAudioResult(CTRL_STOP_AUDIO, channel, result, ssrc);
}

/*
 * @brief 视频传输状态查询
 * @return 当前视频会话 active 标志。
 */
bool MessageHandler::isVideoTransmitting() const
{
    return video_state_.active.load();
}

/*
 * @brief 获取视频传输目标信息（IP、端口、SSRC）
 * @return 存在活动视频会话时写入目标 IP、端口和 SSRC 并返回 true；否则返回 false。
 */
bool MessageHandler::getVideoTarget(uint32_t *ip, uint16_t *port, uint32_t *ssrc) const
{
    if (!video_state_.active.load())
    {
        return false;
    }
    pthread_mutex_lock(&video_mutex_);
    *ip = video_state_.dest_ip;
    *port = video_state_.dest_port;
    *ssrc = video_state_.ssrc;
    pthread_mutex_unlock(&video_mutex_);
    return true;
}

/*
 * @brief RTP 建链或发送失败时回报 89H 网络错误并停止当前会话。
 */
void MessageHandler::reportVideoNetworkError()
{
    // 锁内提取并结束当前活动会话，解锁后停止传输层并上报 89H 网络错误；
    // 空闲状态重复上报直接忽略。
    uint8_t channel = 0;
    uint32_t ssrc = 0;

    pthread_mutex_lock(&video_mutex_);
    if (!video_state_.active.load())
    {
        pthread_mutex_unlock(&video_mutex_);
        return;
    }
    channel = video_state_.channel;
    ssrc = video_state_.ssrc;
    video_state_.active = false;
    pthread_mutex_unlock(&video_mutex_);

    fprintf(stderr, "[MessageHandler] video network error, stop channel %u\n", channel);
    sendStartVideoError(channel, 4, ssrc);
}
