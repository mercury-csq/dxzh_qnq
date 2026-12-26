/**
 * @file ptz_control.cpp
 * @brief 云台控制 Unix domain socket 通道的实现。
 * @details 协议极简：客户端（CGI 脚本）写入一行 "action=...&dir=...&speed=...\n"，
 *          服务端回写一行 "status=xxx&message=yyy\n" 后关闭连接。
 *          单线程串行处理即可满足“按住方向键连续发送”的频率，且不需要额外锁。
 */

#include "ptz_control.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

/** @brief 默认 socket 路径：放在 /tmp，与 /tmp/onvif_control 等运行时文件保持一致。 */
const char *kDefaultSocketPath = "/tmp/dxzh_qnq_ptz.sock";
/** @brief 单条请求的最大长度，超出部分不解析。 */
const size_t kMaxRequestBytes = 512;
/** @brief 连接读写超时，避免客户端异常时不释放监听线程。 */
const int kIoSocketTimeoutMs = 2000;
/** @brief 监听等待粒度，用于及时响应 stop()。 */
const int kPollTimeoutMs = 500;

/**
 * @brief 动作白名单，必须与 scripts/ptz.sh 中的校验保持同步。
 * @param action 待校验的动作名。
 * @return 命中白名单时返回 true。
 */
bool isKnownAction(const std::string &action)
{
    static const char *const kActions[] = {
        "move", "stop", "zoom", "focus", "iris",
        "preset_goto", "preset_set", "preset_del",
        "cruise_start", "cruise_stop", "cruise_set", "cruise_del",
        "light_on", "light_off", "wiper_on", "wiper_off",
        "snapshot", "record_start", "record_stop", "record_status",
    };
    for (size_t i = 0; i < sizeof(kActions) / sizeof(kActions[0]); ++i)
    {
        if (action == kActions[i])
            return true;
    }
    return false;
}

/**
 * @brief 从 "k=v&k=v" 串中取出指定键的原始值。
 * @param query 完整请求串。
 * @param key 目标键名。
 * @return 找到时返回对应值，否则返回空串。
 */
std::string fieldOf(const std::string &query, const char *key)
{
    const std::string needle = std::string(key) + "=";
    size_t pos = 0;
    while (pos < query.size())
    {
        size_t end = query.find('&', pos);
        if (end == std::string::npos)
            end = query.size();
        // 从字段起点比较，避免把 "xaction=" 误判成 "action="。
        if (query.compare(pos, needle.size(), needle) == 0)
            return query.substr(pos + needle.size(), end - pos - needle.size());
        pos = end + 1;
    }
    return std::string();
}

/**
 * @brief 去掉行尾的 CR/LF 和首尾空白。
 * @param text 输入输出串。
 */
void trimLine(std::string &text)
{
    while (!text.empty() &&
           (text[text.size() - 1] == '\n' || text[text.size() - 1] == '\r' ||
            text[text.size() - 1] == ' ' || text[text.size() - 1] == '\t'))
        text.erase(text.size() - 1);
    size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t'))
        ++begin;
    if (begin > 0)
        text.erase(0, begin);
}

} // namespace

PtzControl &PtzControl::getInstance()
{
    static PtzControl instance;
    return instance;
}

const char *PtzControl::defaultSocketPath()
{
    return kDefaultSocketPath;
}

PtzControl::PtzControl()
    : listen_fd_(-1), running_(false), thread_started_(false), thread_()
{
    memset(&thread_, 0, sizeof(thread_));
    // 未注册执行器前的默认行为：通道连通即返回 pending，提示底层控制尚未接入。
    handler_ = [](const std::string &action, const std::string &) {
        return std::string("status=pending&message=通道已连通，")
                   .append(action)
                   .append(" 的底层控制待接入");
    };
}

PtzControl::~PtzControl()
{
    stop();
}

void PtzControl::setCommandHandler(CommandHandler handler)
{
    handler_ = std::move(handler);
}

bool PtzControl::start(const char *socket_path)
{
    if (running_.load())
        return true;

    socket_path_ = socket_path ? socket_path : kDefaultSocketPath;
    if (socket_path_.empty())
    {
        fprintf(stderr, "[ptz] empty socket path\n");
        return false;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
    {
        fprintf(stderr, "[ptz] socket() failed: %s\n", strerror(errno));
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (socket_path_.size() >= sizeof(addr.sun_path))
    {
        fprintf(stderr, "[ptz] socket path too long: %s\n", socket_path_.c_str());
        close(fd);
        return false;
    }
    memcpy(addr.sun_path, socket_path_.c_str(), socket_path_.size());

    // 上次异常退出可能留下失效的 socket 文件，先删除再绑定。
    unlink(socket_path_.c_str());
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0)
    {
        fprintf(stderr, "[ptz] bind(%s) failed: %s\n", socket_path_.c_str(), strerror(errno));
        close(fd);
        return false;
    }

    // CGI 与主程序可能以不同用户运行，放开读写权限；socket 只在板内可访问。
    if (chmod(socket_path_.c_str(), 0666) != 0)
        fprintf(stderr, "[ptz] chmod(%s) failed: %s\n", socket_path_.c_str(), strerror(errno));

    if (listen(fd, 8) < 0)
    {
        fprintf(stderr, "[ptz] listen failed: %s\n", strerror(errno));
        close(fd);
        unlink(socket_path_.c_str());
        return false;
    }

    listen_fd_ = fd;
    running_.store(true);
    if (pthread_create(&thread_, nullptr, &PtzControl::threadEntry, this) != 0)
    {
        fprintf(stderr, "[ptz] pthread_create failed\n");
        running_.store(false);
        close(fd);
        listen_fd_ = -1;
        unlink(socket_path_.c_str());
        return false;
    }
    thread_started_ = true;
    fprintf(stderr, "[ptz] control socket ready: %s\n", socket_path_.c_str());
    return true;
}

void PtzControl::stop()
{
    running_.store(false);

    if (listen_fd_ >= 0)
    {
        // 直接关闭会让阻塞中的 poll 返回，线程随后因 running_ 为 false 退出。
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
    }

    if (thread_started_)
    {
        pthread_join(thread_, nullptr);
        thread_started_ = false;
    }

    if (!socket_path_.empty())
        unlink(socket_path_.c_str());
}

void *PtzControl::threadEntry(void *arg)
{
    static_cast<PtzControl *>(arg)->serve();
    return nullptr;
}

void PtzControl::serve()
{
    while (running_.load())
    {
        struct pollfd pfd;
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int ready = poll(&pfd, 1, kPollTimeoutMs);
        if (ready < 0)
        {
            if (errno == EINTR)
                continue;
            if (running_.load())
                fprintf(stderr, "[ptz] poll failed: %s\n", strerror(errno));
            break;
        }
        if (ready == 0)
            continue;

        int client = accept(listen_fd_, nullptr, nullptr);
        if (client < 0)
        {
            if (errno == EINTR)
                continue;
            if (!running_.load())
                break;
            fprintf(stderr, "[ptz] accept failed: %s\n", strerror(errno));
            continue;
        }

        struct timeval timeout;
        timeout.tv_sec = kIoSocketTimeoutMs / 1000;
        timeout.tv_usec = (kIoSocketTimeoutMs % 1000) * 1000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        // 指令都是几十字节的一行文本，单次 read 即可读完。
        char buffer[kMaxRequestBytes + 1];
        ssize_t received = read(client, buffer, kMaxRequestBytes);
        if (received > 0)
        {
            buffer[received] = '\0';
            std::string request(buffer);
            trimLine(request);
            if (!request.empty())
            {
                std::string response = handleRequest(request);
                fprintf(stderr, "[ptz] request=%s response=%s\n",
                        request.c_str(), response.c_str());
                response.append("\n");
                ssize_t ignored = write(client, response.c_str(), response.size());
                (void)ignored;
            }
        }
        close(client);
    }
    fprintf(stderr, "[ptz] control socket stopped\n");
}

std::string PtzControl::handleRequest(const std::string &request) const
{
    const std::string action = fieldOf(request, "action");
    if (action.empty())
        return "status=error&message=缺少 action";
    if (!isKnownAction(action))
        return "status=error&message=未知动作";

    if (!handler_)
        return "status=pending&message=通道已连通，底层控制待接入";
    return handler_(action, request);
}
