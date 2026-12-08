/**
 * @file udp_comm.cpp
 * @brief 控制帧 UDP 收发、协议校验、来源学习和异步业务分发。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "udp_comm.h"
#include "default_config.h"
#include <sys/socket.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <utility>

/** @brief 控制协议帧起始字节 0x68。 */
#define START_CODE  0x68
/** @brief 控制协议帧结束字节 0x16。 */
#define END_CODE    0x16
/** @brief F1H：文件分包数据控制字。 */
#define CTRL_FILE_DATA 0xF1

// 去掉字符串前后空白字符，用于解析配置文件中的 key=value 行。
/**
 * @brief 去掉字符串前后空白字符，用于解析配置文件中的 key=value 行。
 * @param value 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
 * @return 返回 value.substr(start, end - start)。
 */
static std::string trim_copy(const std::string &value)
{
    size_t start = 0;
    while (start < value.size() && std::isspace((unsigned char)value[start]))
        ++start;
    size_t end = value.size();
    while (end > start && std::isspace((unsigned char)value[end - 1]))
        --end;
    return value.substr(start, end - start);
}

// 将 UDP 目标参数写入配置文件，供下次启动直接读入，避免每次手动配网。
/**
 * @brief 将 UDP 目标参数写入配置文件，供下次启动直接读入，避免每次手动配网。
 * @param config_path 文件或目录路径；具体用途见函数说明。
 * @param target_ip IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
 * @param target_port UDP/TCP 端口号，采用主机字节序。
 * @param iface_name 对象名称或网络接口名；调用方保证字符串有效。
 * @param device_id 6 字节终端编号，或初始化接口接受的编号文本。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool write_udp_online_config(const std::string &config_path,
                                    const std::string &target_ip,
                                    uint16_t target_port,
                                    const std::string &iface_name,
                                    const std::string &device_id)
{
    default_config::UdpSettings values;
    values.target_ip = target_ip;
    values.target_port = target_port;
    values.iface_name = iface_name;
    values.device_id = device_id;
    const bool ok = default_config::write_atomic(config_path,
        default_config::contents(default_config::File::UdpOnline, values), 0644);
    if (!ok)
        fprintf(stderr, "[UdpComm] cannot save config %s: %s\n", config_path.c_str(), strerror(errno));
    return ok;
}

// 从配置文件中读取目标 IP、端口、网卡名和设备编号，适合嵌入式设备启动时恢复网络配置。
/**
 * @brief 从配置文件中读取目标 IP、端口、网卡名和设备编号，适合嵌入式设备启动时恢复网络配置。
 * @param config_path 文件或目录路径；具体用途见函数说明。
 * @param target_ip IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
 * @param target_port UDP/TCP 端口号，采用主机字节序。
 * @param iface_name 对象名称或网络接口名；调用方保证字符串有效。
 * @param device_id 6 字节终端编号，或初始化接口接受的编号文本。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
static bool load_udp_online_config(const std::string &config_path,
                                   std::string &target_ip,
                                   uint16_t &target_port,
                                   std::string &iface_name,
                                   std::string &device_id)
{
    // 逐行忽略空白和注释，解析目标地址、端口、网卡和终端号；
    // 不识别的键跳过，调用者随后验证结果并补默认值。
    FILE *fp = fopen(config_path.c_str(), "r");
    if (!fp)
        return false;

    std::string parsed_ip;
    uint16_t parsed_port = 0;
    std::string parsed_iface;
    std::string parsed_device;
    char line[256];
    while (fgets(line, sizeof(line), fp))
    {
        std::string item(line);
        size_t comment_pos = item.find('#');
        if (comment_pos != std::string::npos)
            item = item.substr(0, comment_pos);
        item = trim_copy(item);
        if (item.empty())
            continue;

        size_t eq_pos = item.find('=');
        if (eq_pos == std::string::npos)
            continue;

        std::string key = trim_copy(item.substr(0, eq_pos));
        std::string value = trim_copy(item.substr(eq_pos + 1));
        if (key == "target_ip")
        {
            parsed_ip = value;
        }
        else if (key == "target_port")
        {
            char *endptr = NULL;
            errno = 0;
            unsigned long port = strtoul(value.c_str(), &endptr, 10);
            if (errno == 0 && endptr && *endptr == '\0' && port > 0 && port <= 65535)
                parsed_port = (uint16_t)port;
        }
        else if (key == "iface_name" || key == "interface" || key == "iface")
        {
            parsed_iface = value;
        }
        else if (key == "device_id" || key == "device_number" || key == "device_no")
        {
            parsed_device = value;
        }
    }
    fclose(fp);

    if (parsed_ip.empty() || parsed_port == 0)
        return false;

    struct in_addr addr;
    if (inet_pton(AF_INET, parsed_ip.c_str(), &addr) != 1)
        return false;

    target_ip = parsed_ip;
    target_port = parsed_port;
    iface_name = parsed_iface;
    device_id = parsed_device;
    return true;
}

// 全局单例，保证所有模块共享同一个 UDP 收发通道和注册表。
/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
UdpComm& UdpComm::getInstance() {
    static UdpComm instance;
    return instance;
}

/*
 * @brief UDP socket、线程和互斥量属于独占资源，因此禁止复制通信对象。
 */
UdpComm::UdpComm()
    : sockfd_(-1), peer_addr_valid_(false), inited_(false),
      listen_thread_running_(false), listen_thread_stop_(false), dispatch_thread_(),
      dispatch_thread_running_(false), dispatch_thread_stop_(false), iface_name_() {
    memset(device_id_, 0, sizeof(device_id_));
    memset(&peer_addr_, 0, sizeof(peer_addr_));
    pthread_mutex_init(&dispatch_mutex_, NULL);
    pthread_cond_init(&dispatch_cond_, NULL);
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
UdpComm::~UdpComm() {
    close();
    pthread_cond_destroy(&dispatch_cond_);
    pthread_mutex_destroy(&dispatch_mutex_);
}

// 根据网卡名扫描系统接口列表，返回该网卡的 IPv4 地址，通常用于绑定本地地址或日志显示。
/*
 * @brief 根据网卡名称查询其 IPv4 地址。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::getIfaceIPv4(const std::string& iface, std::string& ip) {
    // 遍历 getifaddrs 的接口记录，只匹配名称相同的 AF_INET 地址；
    // 找到后转为文本，退出前始终释放地址链表。
    struct ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) == -1) return false;
    bool found = false;
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(ifa->ifa_name, iface.c_str()) != 0) continue;
        struct sockaddr_in* sa = (struct sockaddr_in*)ifa->ifa_addr;
        char buf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
            ip = buf;
            found = true;
            break;
        }
    }
    freeifaddrs(ifaddr);
    return found;
}

// 解析设备编号，支持：
// 1) 12 位十六进制字符串，如 001122AABBCC
// 2) 十进制数字，按协议约定转成 6 字节大端表示
// 3) ASCII 字符串，按前 6 个字节直接填充
/*
 * @brief 将配置字符串解析成 6 字节设备 ID，支持十六进制、十进制和 ASCII 形式。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::parseDeviceId(const std::string& str, uint8_t* out) {
    // 1) 12位十六进制
    if (str.length() == 12) {
        bool hex_ok = true;
        for (char c : str) {
            if (!isxdigit(c)) { hex_ok = false; break; }
        }
        if (hex_ok) {
            for (size_t i = 0; i < 6; ++i) {
                std::string byte_str = str.substr(i*2, 2);
                out[i] = (uint8_t)strtol(byte_str.c_str(), nullptr, 16);
            }
            return true;
        }
    }

    // 2) 十进制整数，按协议要求采用高字节在前的 6 字节表示。
    errno = 0;
    char* endptr;
    unsigned long long num = strtoull(str.c_str(), &endptr, 10);
    if (endptr != str.c_str() && *endptr == '\0') {
        if (errno != 0 || num > 0xFFFFFFFFFFFFULL) return false;
        for (int i = 0; i < 6; ++i) {
            out[5 - i] = (uint8_t)(num & 0xFF);
            num >>= 8;
        }
        return true;
    }

    // 3) ASCII 字符串
    memset(out, 0, 6);
    size_t copy_len = str.length() > 6 ? 6 : str.length();
    for (size_t i = 0; i < copy_len; ++i) {
        out[i] = (uint8_t)str[i];
    }
    return true;
}

// 初始化 UDP socket 和目标地址，准备后续收发消息。
/*
 * @brief 创建并绑定 UDP 控制 socket，保存主站地址和终端号。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::init(uint16_t local_port,
                   const std::string& target_ip,
                   uint16_t target_port,
                   const std::string& iface_ip,
                   const std::string& device_id) {
    if (inited_) return true;

    // UDP 采用 SOCK_DGRAM，适合短报文上行/下行传输，效率高且无需连接状态。
    sockfd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd_ < 0) {
        perror("socket");
        return false;
    }

    int reuse = 1;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
        perror("setsockopt SO_REUSEADDR");

    // 适当增大接收缓冲区，避免在较大文件数据包（如 F1H 文件传输）时出现丢包。
    int receive_buffer_size = 2 * 1024 * 1024;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_RCVBUF,
                   &receive_buffer_size, sizeof(receive_buffer_size)) < 0)
    {
        // Some embedded kernels cap or reject a large buffer. Keep a usable
        // fallback instead of continuing with an undersized/default buffer.
        receive_buffer_size = 512 * 1024;
        if (setsockopt(sockfd_, SOL_SOCKET, SO_RCVBUF,
                       &receive_buffer_size, sizeof(receive_buffer_size)) < 0)
            perror("setsockopt SO_RCVBUF");
    }

    memset(&local_addr_, 0, sizeof(local_addr_));
    local_addr_.sin_family = AF_INET;
    local_addr_.sin_port = htons(local_port);
    // 指定本地绑定 IP 时，socket 只接收该网卡上的数据，便于多网卡环境的稳定性。
    if (!iface_ip.empty()) {
        if (inet_pton(AF_INET, iface_ip.c_str(), &local_addr_.sin_addr) != 1) {
            fprintf(stderr, "[UdpComm] invalid iface IP: %s\n", iface_ip.c_str());
            ::close(sockfd_);
            sockfd_ = -1;
            return false;
        }
    } else {
        local_addr_.sin_addr.s_addr = INADDR_ANY;
    }

    if (bind(sockfd_, (struct sockaddr*)&local_addr_, sizeof(local_addr_)) < 0) {
        perror("bind");
        ::close(sockfd_);
        sockfd_ = -1;
        return false;
    }
    fprintf(stderr, "[UdpComm] bound to %s:%u\n",
            iface_ip.empty() ? "0.0.0.0" : iface_ip.c_str(), local_port);
    socklen_t receive_buffer_size_len = sizeof(receive_buffer_size);
    if (getsockopt(sockfd_, SOL_SOCKET, SO_RCVBUF,
                   &receive_buffer_size, &receive_buffer_size_len) == 0)
    {
        fprintf(stderr, "[UdpComm] UDP receive buffer=%d bytes\n", receive_buffer_size);
    }

    // 将目标主机地址保存为固定目标地址，后续 send() 会优先发往这里，除非已学习到有效 peer 地址。
    memset(&target_addr_, 0, sizeof(target_addr_));
    target_addr_.sin_family = AF_INET;
    target_addr_.sin_port = htons(target_port);
    if (inet_pton(AF_INET, target_ip.c_str(), &target_addr_.sin_addr) != 1) {
        fprintf(stderr, "[UdpComm] invalid target IP: %s\n", target_ip.c_str());
        ::close(sockfd_);
        sockfd_ = -1;
        return false;
    }
    fprintf(stderr, "[UdpComm] target = %s:%u\n", target_ip.c_str(), target_port);

    if (!device_id.empty() && !parseDeviceId(device_id, device_id_)) {
        fprintf(stderr, "[UdpComm] invalid device ID format: %s\n", device_id.c_str());
        ::close(sockfd_);
        sockfd_ = -1;
        return false;
    }

    inited_ = true;
    return true;
}

// 从配置文件读取网络参数；若文件不存在或内容损坏，则回落到传入默认值并写回配置文件。
/*
 * @brief 从配置文件读取目标 IP/端口、网卡名和设备编号并完成初始化。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::initFromConfig(uint16_t local_port,
                             const std::string &config_path,
                             const std::string &default_target_ip,
                             uint16_t default_target_port,
                             const std::string &default_iface_name,
                             const std::string &default_device_id)
{
    // 加载持久配置并对无效或缺失项应用默认值，解析设备号与本地接口地址后调用 init；
    // 最终把实际采用的配置写回文件。
    std::string target_ip = default_target_ip;
    uint16_t target_port = default_target_port;
    std::string iface_name = default_iface_name;
    std::string device_id = default_device_id;
    std::string iface_ip;

    default_config::UdpSettings defaults;
    defaults.target_ip = default_target_ip;
    defaults.target_port = default_target_port;
    defaults.iface_name = default_iface_name;
    defaults.device_id = default_device_id;
    if (!default_config::ensure(default_config::File::UdpOnline, config_path, defaults))
        return false;

    std::string configured_iface;
    std::string configured_device;
    bool config_needs_update = false;
    if (!load_udp_online_config(config_path, target_ip, target_port,
                                configured_iface, configured_device))
    {
        fprintf(stderr, "[UdpComm] invalid UDP config %s, fallback to default %s:%u\n",
                config_path.c_str(), default_target_ip.c_str(), default_target_port);
        target_ip = default_target_ip;
        target_port = default_target_port;
        if (!write_udp_online_config(config_path, target_ip, target_port,
                                     default_iface_name, default_device_id))
            return false;
    }
    else
    {
        if (!configured_iface.empty())
            iface_name = configured_iface;
        else if (!default_iface_name.empty())
            config_needs_update = true;

        if (!configured_device.empty())
            device_id = configured_device;
        else if (!default_device_id.empty())
            config_needs_update = true;

        if (config_needs_update &&
            !write_udp_online_config(config_path, target_ip, target_port,
                                     iface_name, device_id))
            return false;
    }

    if (!iface_name.empty())
    {
        if (!getIfaceIPv4(iface_name, iface_ip))
        {
            fprintf(stderr, "[UdpComm] interface %s not found\n", iface_name.c_str());
            return false;
        }
    }

    fprintf(stderr, "[UdpComm] config target = %s:%u\n", target_ip.c_str(), target_port);
    if (!init(local_port, target_ip, target_port, iface_ip, device_id))
        return false;

    iface_name_ = iface_name;

    if (!iface_name.empty())
        (void)bindToInterface(iface_name);

    return true;
}

// 强制 socket 绑定到指定网卡，便于多网卡设备选择正确网络出口。
/*
 * @brief 强制该 UDP socket 使用指定网卡；失败时保留 IP 绑定并返回 false。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::bindToInterface(const std::string &iface)
{
    // 先保存接口名称，再尝试 SO_BINDTODEVICE 限定出接口；
    // 失败记录原因并返回 false，由调用方决定是否保留地址绑定回退。
    if (!inited_ || sockfd_ < 0 || iface.empty())
        return false;
#ifdef SO_BINDTODEVICE
    if (setsockopt(sockfd_, SOL_SOCKET, SO_BINDTODEVICE,
                   iface.c_str(), iface.size() + 1) != 0)
    {
        fprintf(stderr, "[UdpComm] SO_BINDTODEVICE(%s) failed: %s; using IP binding only\n",
                iface.c_str(), strerror(errno));
        return false;
    }
    fprintf(stderr, "[UdpComm] socket bound to device %s\n", iface.c_str());
    return true;
#else
    fprintf(stderr, "[UdpComm] SO_BINDTODEVICE is unavailable; using IP binding only\n");
    return false;
#endif
}

// 对协议帧的特定区间求和后取反，作为校验和，供接收端做完整性检查。
/*
 * @brief 对协议帧指定区间求和并取反，计算一字节校验和。
 * @return 指定区间逐字节求和后，低 8 位取反得到的协议校验字节。
 */
uint8_t UdpComm::calcChecksum(const uint8_t* data, size_t offset, size_t length) {
    uint32_t sum = 0;
    for (size_t i = offset; i < offset + length; ++i) {
        sum += data[i];
    }
    return (uint8_t)(~((uint8_t)(sum & 0xFF)));
}

// ==================== 发送接口实现 =====================
// 发送 UDP 报文，优先使用已记录的 peer 地址，否则回退到配置中的 target 地址。
/*
 * @brief 发送到当前 peer；若尚未收到有效报文，则回退到 init() 配置的 target 地址。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::send(const uint8_t* data, size_t len) {
    if (!inited_ || sockfd_ < 0) {
        fprintf(stderr, "[UdpComm] send: not initialized or socket closed\n");
        return false;
    }
    // 这里不是固定发往配置中的目标，而是优先使用“最近收到合法报文的源地址”作为 peer。
    // 这样在主站端口/地址变化时，设备仍能将应答发回正确的通信端点。
    struct sockaddr_in destination;
    pthread_mutex_lock(&dispatch_mutex_);
    destination = peer_addr_valid_ ? peer_addr_ : target_addr_;
    pthread_mutex_unlock(&dispatch_mutex_);

    ssize_t sent = -1;
    int send_errno = 0;
    // 对于某些链路偶发的临时 EAGAIN / ENOBUFS，执行最多 3 次重试；
    // 这种情况通常发生在嵌入式网络栈瞬时拥塞时，重试能提升稳定性。
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        sent = sendto(sockfd_, data, len, 0,
                      (struct sockaddr*)&destination, sizeof(destination));
        if (sent >= 0)
            break;
        send_errno = errno;
        if (send_errno != EINTR && send_errno != EAGAIN &&
            send_errno != EWOULDBLOCK && send_errno != ENOBUFS &&
            send_errno != ENOMEM)
            break;
        usleep((attempt + 1) * 1000);
    }
    if (sent < 0) {
        fprintf(stderr, "[UdpComm] sendto failed: %s\n", strerror(send_errno));
        return false;
    }
    // sendto 可能只发送部分数据，UDP 是单包语义，因此必须要求全部长度都成功写出。
    if ((size_t)sent != len) {
        fprintf(stderr, "[UdpComm] send: partial send %zd/%zu\n", sent, len);
        return false;
    }
    if (len >= 8 && data[7] == 0x84)
    {
        struct sockaddr_in local_addr;
        socklen_t local_len = sizeof(local_addr);
        char local_ip[INET_ADDRSTRLEN] = "?";
        char destination_ip[INET_ADDRSTRLEN] = "?";
        memset(&local_addr, 0, sizeof(local_addr));
        if (getsockname(sockfd_, (struct sockaddr *)&local_addr, &local_len) == 0)
            inet_ntop(AF_INET, &local_addr.sin_addr, local_ip, sizeof(local_ip));
        inet_ntop(AF_INET, &destination.sin_addr, destination_ip, sizeof(destination_ip));
        fprintf(stderr, "[UdpComm] sent 84H %zu bytes from %s:%u to %s:%u\n",
                len, local_ip, ntohs(local_addr.sin_port), destination_ip,
                ntohs(destination.sin_port));
    }
    return true;
}


// 发送字符串
/*
 * @brief 发送到当前 peer；若尚未收到有效报文，则回退到 init() 配置的 target 地址。
 * @return 条件表达式 send((const uint8_t*)msg.c_str(), msg.size()) 的布尔结果。
 */
bool UdpComm::send(const std::string& msg) {
    return send((const uint8_t*)msg.c_str(), msg.size());
}

// 发送到指定地址
/*
 * @brief 忽略当前 peer，直接发送到指定 IPv4 地址。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::sendTo(const uint8_t* data, size_t len, const struct sockaddr_in* addr) {
    if (!inited_ || sockfd_ < 0) return false;
    ssize_t sent = sendto(sockfd_, data, len, 0,
                          (struct sockaddr*)addr, sizeof(*addr));
    return sent >= 0 && (size_t)sent == len;
}

// 注册处理函数
/*
 * @brief 为控制码注册或覆盖对应的异步业务处理回调。
 * @note 回调表依赖初始化/销毁顺序保护；不要与分发线程无同步地修改同一表。
 */
void UdpComm::registerHandler(uint8_t ctrl, HandlerCallback callback) {
    handlers_[ctrl] = callback;
    fprintf(stderr, "[UdpComm] registered handler for ctrl=0x%02X\n", ctrl);
}

/*
 * @brief 删除控制码对应的业务回调；后续收到该命令时只记录无 handler 日志。
 * @note 通常在 stopListen 后移除捕获对象指针的回调。
 */
void UdpComm::unregisterHandler(uint8_t ctrl) {
    auto it = handlers_.find(ctrl);
    if (it != handlers_.end()) {
        handlers_.erase(it);
        fprintf(stderr, "[UdpComm] unregistered handler for ctrl=0x%02X\n", ctrl);
    }
}

// 对收到的协议帧进行长度、起始/结束码、设备 ID、校验和校验，确认有效后分发到具体处理回调。
/*
 * @brief 内部解析分发
 * @note 这里只校验和入队；具体业务在分发线程执行，避免接收线程被耗时操作阻塞。
 */
void UdpComm::parseAndDispatch(const uint8_t* buf, size_t len, const struct sockaddr_in* src) {
    if (len < 12) {
        fprintf(stderr, "[UdpComm] frame too short: %zu bytes\n", len);
        return;
    }
    // 帧格式约定：第 0 字节为起始标志，固定 0x68；如果不匹配，说明这不是本协议数据包。
    if (buf[0] != START_CODE) {
        fprintf(stderr, "[UdpComm] invalid start code: 0x%02X, expected 0x68\n", buf[0]);
        return;
    }
    // 数据长度字段在 buf[8] 和 buf[9]，大端表示
    uint16_t data_len = ((uint16_t)buf[8] << 8) | buf[9];
    // 计算期望的总长度：1 + 6 + 1 + 2 + data_len + 2
    size_t check_len = 6 + 1 + 2 + data_len;
    // 期望的总长度 = 1（起始码） + 6（设备ID） + 1（控制码） + 2（数据长度字段） + data_len（数据域） + 2（校验和+结束码）
    size_t expected_len = 1 + check_len + 2;
    // 检查长度和结束码
    // 这里严格检查“理论长度”和“实际收到长度”是否一致，避免读取到半截报文或杂乱字节流。
    if (len != expected_len) {
        fprintf(stderr, "[UdpComm] frame length mismatch: actual=%zu, expected=%zu, data_len=%u\n",
                len, expected_len, data_len);
        return;
    }
    // 结束码固定为 0x16，放在最后一字节；如果不匹配，说明校验失败或协议版本不一致。
    if (buf[expected_len - 1] != END_CODE) {
        fprintf(stderr, "[UdpComm] invalid end code: 0x%02X, expected 0x16\n",
                buf[expected_len - 1]);
        return;
    }
    // 设备 ID 位于帧头第 1~6 字节，必须与本机保存的 device_id_ 完全一致，
    // 否则说明该包不是发给本设备，直接丢弃，避免串包造成误处理。
    if (memcmp(buf + 1, device_id_, sizeof(device_id_)) != 0) {
        fprintf(stderr, "[UdpComm] device ID mismatch, frame ignored\n");
        return;
    }
    // 校验和计算规则是：对设备ID + 控制码 + 长度字段 + 数据字段求和后取反。
    // 这一步能过滤掉随机噪声、半包损坏和传输中断带来的错误数据。
    uint8_t expected_cs = calcChecksum(buf, 1, check_len);
    if (expected_cs != buf[expected_len - 2]) {
        fprintf(stderr, "[UdpComm] checksum mismatch: calc=0x%02X, recv=0x%02X\n",
                expected_cs, buf[expected_len - 2]);
        return;
    }

    uint8_t ctrl = buf[7];
    const uint8_t* data = (data_len > 0) ? &buf[10] : nullptr;

    // 主站可能位于 NAT 或动态端口之后。合法帧到达后记录真实来源，
    // 后续应答优先回到该地址，不再依赖启动时的固定目标地址。
    if (src)
    {
        bool peer_changed = false;
        pthread_mutex_lock(&dispatch_mutex_);
        // 这段逻辑表示：当新的 src 地址和旧 peer 地址不一致时，说明主站端口/地址发生了变化，
        // 需要更新 peer_addr_，避免后续 send() 继续朝着旧地址发回包。
        peer_changed = !peer_addr_valid_ ||
                       peer_addr_.sin_addr.s_addr != src->sin_addr.s_addr ||
                       peer_addr_.sin_port != src->sin_port;
        peer_addr_ = *src;
        peer_addr_valid_ = true;
        pthread_mutex_unlock(&dispatch_mutex_);
        if (peer_changed)
        {
            fprintf(stderr, "[UdpComm] learned peer %s:%u\n",
                    inet_ntoa(src->sin_addr), ntohs(src->sin_port));
        }
    }

    // 仅在非文件传输控制命令下打印十六进制内容，避免大文件包日志刷屏导致系统卡顿。
    if (ctrl != CTRL_FILE_DATA)
    {
        fprintf(stderr, "[UdpComm] dispatch ctrl=0x%02X, data_len=%u, data: ", ctrl, data_len);
        for (size_t i = 0; i < data_len; ++i)
            fprintf(stderr, "%02X ", data[i]);
        fprintf(stderr, "\n");
    }

    PendingPacket packet;
    packet.data.assign(buf, buf + len);
    if (src)
        packet.source = *src;
    else
        memset(&packet.source, 0, sizeof(packet.source));

    pthread_mutex_lock(&dispatch_mutex_);
    // 这里做了队列容量保护，避免消息洪峰导致内存持续增长，保持处理线程稳定。
    if (dispatch_queue_.size() >= DISPATCH_QUEUE_CAPACITY)
    {
        fprintf(stderr, "[UdpComm] dispatch queue full, dropping ctrl=0x%02X\n", ctrl);
        pthread_mutex_unlock(&dispatch_mutex_);
        return;
    }
    dispatch_queue_.push_back(std::move(packet));
    pthread_cond_signal(&dispatch_cond_);
    pthread_mutex_unlock(&dispatch_mutex_);
}

// ===================== 监听线程实现 =====================

/*
 * @brief pthread 入口函数，转发到对应的成员循环。
 * @return 返回 NULL。
 */
void* UdpComm::listen_thread_func(void* arg) {
    UdpComm* self = (UdpComm*)arg;
    self->listen_loop();
    return NULL;
}

/*
 * @brief pthread 分发线程入口，将实例指针转交到 dispatch_loop。
 * @return 返回 NULL。
 */
void* UdpComm::dispatch_thread_func(void* arg) {
    UdpComm* self = (UdpComm*)arg;
    self->dispatch_loop();
    return NULL;
}

// 接收线程负责不断 recvfrom，并把合法数据包交给解析/分发线程，不直接执行业务逻辑。
/*
 * @brief 接收线程循环：recvfrom 收包并交给协议解析函数。
 */
void UdpComm::listen_loop() {
    // 设置接收超时 500ms，使线程能及时响应停止请求。
    // socket 保持阻塞模式，避免 O_NONBLOCK + 超时设置失效导致忙轮询。
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;  // 500ms
    if (setsockopt(sockfd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        perror("setsockopt SO_RCVTIMEO");
        // 继续，但超时可能不生效
    }

    fprintf(stderr, "[UdpComm] listen loop started\n");
    unsigned int recoverable_receive_errors = 0;
    while (!listen_thread_stop_) {
        uint8_t buf[2048];
        struct sockaddr_in src_addr;
        socklen_t addrlen = sizeof(src_addr);
        // recvfrom 是阻塞式接口，但设置了 500ms 的 SO_RCVTIMEO，因此线程可在超时后检查 stop 标志。
        ssize_t n = recvfrom(sockfd_, buf, sizeof(buf), 0,
                             (struct sockaddr*)&src_addr, &addrlen);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 超时，继续循环检查停止标志
                continue;
            }
            if (errno == EINTR)
                continue;
            // 这些错误通常为临时网络栈状态，说明链路或缓存短暂异常，不需要直接退出监听线程。
            if (errno == ENOBUFS || errno == ENOMEM ||
                errno == ENETDOWN || errno == ENETUNREACH || errno == EHOSTDOWN) {
                ++recoverable_receive_errors;
                if (recoverable_receive_errors <= 3 ||
                    (recoverable_receive_errors % 100) == 0) {
                    fprintf(stderr,
                            "[UdpComm] recvfrom buffer temporarily unavailable (%s), "
                            "continuing (count=%u)\n",
                            strerror(errno), recoverable_receive_errors);
                }
                usleep(1000);
                continue;
            }
            if (errno == EBADF || errno == ENOTSOCK || errno == EINVAL)
            {
                fprintf(stderr, "[UdpComm] recvfrom fatal error: %s\n", strerror(errno));
                break;
            }
            ++recoverable_receive_errors;
            if (recoverable_receive_errors <= 3 ||
                (recoverable_receive_errors % 100) == 0) {
                fprintf(stderr,
                        "[UdpComm] recvfrom transient error: %s, retrying (count=%u)\n",
                        strerror(errno), recoverable_receive_errors);
            }
            usleep(10000);
            continue;
        }
        recoverable_receive_errors = 0;
        // 0xF1 是文件数据帧，内容长度往往较大，此处减少完整包日志打印，避免影响文件收发性能。
        const bool is_file_data = (size_t)n > 7 && buf[7] == CTRL_FILE_DATA;
        // F1H 每包可超过 1 KiB；逐包日志会阻塞收包线程并导致文件传输丢包。
        if (!is_file_data)
        {
            fprintf(stderr, "[UdpComm] recv %zd bytes from %s:%u\n",
                    n, inet_ntoa(src_addr.sin_addr), ntohs(src_addr.sin_port));
            fprintf(stderr, "packet: ");
            for (ssize_t i = 0; i < n; ++i)
                fprintf(stderr, "%02X ", buf[i]);
            fprintf(stderr, "\n");
        }

        // 只要收到合法报文，就交由统一的 parseAndDispatch 入口做格式校验、来源更新和提交队列；
        // 监听线程本身不负责业务处理，保证职责单一。
        parseAndDispatch(buf, (size_t)n, &src_addr);
    }
    fprintf(stderr, "[UdpComm] listen loop exited\n");
}

// 分发线程从队列中取出经过校验的包，并按 ctrl 指令调用对应的回调处理函数。
/*
 * @brief 分发线程循环：从队列取包并调用控制码对应的回调。
 */
void UdpComm::dispatch_loop()
{
    fprintf(stderr, "[UdpComm] dispatch loop started\n");
    while (true)
    {
        PendingPacket packet;
        pthread_mutex_lock(&dispatch_mutex_);
        // 如果队列为空且线程没有收到停止信号，就进入等待状态；
        // 这样收包线程可以直接 push 包，分发线程在有信号时被唤醒。
        while (dispatch_queue_.empty() && !dispatch_thread_stop_)
            pthread_cond_wait(&dispatch_cond_, &dispatch_mutex_);
        if (dispatch_thread_stop_)
        {
            dispatch_queue_.clear();
            pthread_mutex_unlock(&dispatch_mutex_);
            break;
        }
        packet = std::move(dispatch_queue_.front());
        dispatch_queue_.pop_front();
        pthread_mutex_unlock(&dispatch_mutex_);

        const uint8_t ctrl = packet.data[7];
        const uint16_t data_len = ((uint16_t)packet.data[8] << 8) | packet.data[9];
        const uint8_t *data = data_len > 0 ? packet.data.data() + 10 : nullptr;
        auto it = handlers_.find(ctrl);
        // 使用 ctrl 作为分发索引，可以把不同功能的 UDP 命令路由到各自业务回调；
        // 如需新增命令，只需在业务层注册对应 handler 即可。
        if (it == handlers_.end())
        {
            fprintf(stderr, "[UdpComm] no handler for ctrl=0x%02X\n", ctrl);
            continue;
        }
        it->second(ctrl, data, data_len, &packet.source);
    }
    fprintf(stderr, "[UdpComm] dispatch loop exited\n");
}

// 启动两个线程：一个负责接收 UDP 包，一个负责把合法包按命令码分发到业务回调。
/*
 * @brief 启动接收线程和异步分发线程；调用前必须先成功执行 init()。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool UdpComm::startListen() {
    if (!inited_) {
        fprintf(stderr, "[UdpComm] cannot start listen, not initialized\n");
        return false;
    }
    // 线程启动前需要判断是否已经存在监听线程，避免重复创建造成资源泄漏和竞争条件。
    if (listen_thread_running_) {
        fprintf(stderr, "[UdpComm] listen thread already running\n");
        return true;
    }
    // dispatch_thread_ 可以单独维护队列和回调分发，先启动它再启动接收线程更合理。
    if (!dispatch_thread_running_)
    {
        pthread_mutex_lock(&dispatch_mutex_);
        dispatch_thread_stop_ = false;
        pthread_mutex_unlock(&dispatch_mutex_);
        if (pthread_create(&dispatch_thread_, NULL, dispatch_thread_func, this) != 0)
        {
            perror("pthread_create dispatch");
            return false;
        }
        dispatch_thread_running_ = true;
    }
    listen_thread_stop_ = false;
    if (pthread_create(&listen_thread_, NULL, listen_thread_func, this) != 0) {
        perror("pthread_create");
        // 如果监听线程创建失败，需要同步停止 dispatch 线程，并清空队列，以免残留状态影响下一次重试。
        pthread_mutex_lock(&dispatch_mutex_);
        dispatch_thread_stop_ = true;
        dispatch_queue_.clear();
        pthread_cond_broadcast(&dispatch_cond_);
        pthread_mutex_unlock(&dispatch_mutex_);
        pthread_join(dispatch_thread_, NULL);
        dispatch_thread_running_ = false;
        return false;
    }
    listen_thread_running_ = true;
    fprintf(stderr, "[UdpComm] listen thread started\n");
    return true;
}

// 停止收包线程和分发线程，并清理待处理队列，避免线程退出时残留未消费的报文。
/*
 * @brief 停止接收及分发线程，并清空尚未处理的报文队列。
 */
void UdpComm::stopListen() {
    if (listen_thread_running_)
    {
        listen_thread_stop_ = true;
        // 等待线程退出（由于有超时，最多等待几百毫秒）
        pthread_join(listen_thread_, NULL);
        listen_thread_running_ = false;
        fprintf(stderr, "[UdpComm] listen thread stopped\n");
    }
    if (dispatch_thread_running_)
    {
        // 通过条件变量唤醒分发线程，并让其退出循环，避免线程一直挂起等待新包。
        pthread_mutex_lock(&dispatch_mutex_);
        dispatch_thread_stop_ = true;
        pthread_cond_broadcast(&dispatch_cond_);
        pthread_mutex_unlock(&dispatch_mutex_);
        pthread_join(dispatch_thread_, NULL);
        dispatch_thread_running_ = false;
        pthread_mutex_lock(&dispatch_mutex_);
        dispatch_queue_.clear();
        pthread_mutex_unlock(&dispatch_mutex_);
        fprintf(stderr, "[UdpComm] dispatch thread stopped\n");
    }
}

// 关闭 UDP 通信：先结束线程，再清空回调和 socket，确保资源完全释放。
/*
 * @brief 停止线程、关闭 socket、清理 peer 状态和回调表。
 */
void UdpComm::close() {
    stopListen();          // 先停止线程
    handlers_.clear();     // 清空回调
    pthread_mutex_lock(&dispatch_mutex_);
    peer_addr_valid_ = false;
    memset(&peer_addr_, 0, sizeof(peer_addr_));
    pthread_mutex_unlock(&dispatch_mutex_);
    if (sockfd_ >= 0) {
        ::close(sockfd_);
        sockfd_ = -1;
    }
    inited_ = false;
}
