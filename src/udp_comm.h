/**
 * @file udp_comm.h
 * @brief 控制帧 UDP 收发、协议校验、来源学习和异步业务分发。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef UDP_COMM_H
#define UDP_COMM_H

#include <string>
#include <cstdint>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <functional>
#include <unordered_map>
#include <deque>
#include <vector>
#include <pthread.h>

/** @brief 拥有控制 UDP socket、接收线程和有界业务分发队列的通信单例。 */
class UdpComm
{
public:
    /// UDP 控制命令回调：ctrl 为协议控制码，data/data_len 为数据区，src 为报文来源地址。
    /// 回调在异步分发线程中执行，不应长时间阻塞，否则会拖慢后续报文处理。
    using HandlerCallback = std::function<void(uint8_t ctrl, const uint8_t *data, size_t data_len, const struct sockaddr_in *src)>;

    // 获取全局 UDP 通信单例，确保各业务模块共享同一 socket 和回调表。
    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static UdpComm &getInstance();

    // UDP socket、线程和互斥量属于独占资源，因此禁止复制通信对象。
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    UdpComm(const UdpComm &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    UdpComm &operator=(const UdpComm &) = delete;

    // ---------- 初始化 ----------
    // 创建并绑定本地 UDP socket，同时设置固定目标地址和本机设备 ID。
    // iface_ip 为空时绑定所有本地 IPv4 地址；device_id 为空时不执行设备 ID 更新。
    /**
     * @brief 创建并绑定 UDP 控制 socket，保存主站地址和终端号。
     * @param local_port UDP/TCP 端口号，采用主机字节序。
     * @param target_ip IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
     * @param target_port UDP/TCP 端口号，采用主机字节序。
     * @param iface_ip IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
     * @param device_id 6 字节终端编号，或初始化接口接受的编号文本。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool init(uint16_t local_port,
              const std::string &target_ip,
              uint16_t target_port,
              const std::string &iface_ip = "",
              const std::string &device_id = "");
    // 从配置文件读取目标 IP/端口、网卡名和设备编号并完成初始化。
    // 文件不存在或内容无效时使用传入默认值，并将有效配置写回文件。
    /**
     * @brief 从配置文件读取目标 IP/端口、网卡名和设备编号并完成初始化。
     * @param local_port UDP/TCP 端口号，采用主机字节序。
     * @param config_path 文件或目录路径；具体用途见函数说明。
     * @param default_target_ip IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
     * @param default_target_port UDP/TCP 端口号，采用主机字节序。
     * @param default_iface_name 对象名称或网络接口名；调用方保证字符串有效。
     * @param default_device_id 配置缺失时采用的默认终端编号文本。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool initFromConfig(uint16_t local_port,
                        const std::string &config_path,
                        const std::string &default_target_ip,
                        uint16_t default_target_port,
                        const std::string &default_iface_name = "",
                        const std::string &default_device_id = "");
    // 强制该 UDP socket 使用指定网卡；失败时保留 IP 绑定并返回 false。
    // 该接口依赖 Linux 的 SO_BINDTODEVICE 能力，通常需要相应权限。
    /**
     * @brief 强制该 UDP socket 使用指定网卡；失败时保留 IP 绑定并返回 false。
     * @param iface 对象名称或网络接口名；调用方保证字符串有效。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool bindToInterface(const std::string &iface);

    // ---------- 发送接口 ----------
    // 发送到当前 peer；若尚未收到有效报文，则回退到 init() 配置的 target 地址。
    /**
     * @brief 发送到当前 peer；若尚未收到有效报文，则回退到 init() 配置的 target 地址。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param len 对应数据区的有效长度，单位为字节。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool send(const uint8_t *data, size_t len);
    // 发送字符串内容，不包含末尾的 '\0'。
    /**
     * @brief 发送字符串内容，不包含末尾的 '\0'。
     * @param msg 待发送的字符串；发送不包含末尾 NUL。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool send(const std::string &msg);
    // 忽略当前 peer，直接发送到指定 IPv4 地址。
    /**
     * @brief 忽略当前 peer，直接发送到指定 IPv4 地址。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param len 对应数据区的有效长度，单位为字节。
     * @param addr 目标 socket 地址，结构由调用方保持有效。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool sendTo(const uint8_t *data, size_t len, const struct sockaddr_in *addr);

    // ---------- 回调注册 ----------
    // 为控制码注册或覆盖对应的异步业务处理回调。
    /**
     * @brief 为控制码注册或覆盖对应的异步业务处理回调。
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @param callback 业务回调；调用时机与生命周期见接口说明。
     * @note 回调表依赖初始化/销毁顺序保护；不要与分发线程无同步地修改同一表。
     */
    void registerHandler(uint8_t ctrl, HandlerCallback callback);
    // 删除控制码对应的业务回调；后续收到该命令时只记录无 handler 日志。
    /**
     * @brief 删除控制码对应的业务回调；后续收到该命令时只记录无 handler 日志。
     * @param ctrl 控制字，用于识别协议操作或对应应答。
     * @note 通常在 stopListen 后移除捕获对象指针的回调。
     */
    void unregisterHandler(uint8_t ctrl);

    // ---------- 监听线程控制 ----------
    // 启动接收线程和异步分发线程；调用前必须先成功执行 init()。
    /**
     * @brief 启动接收线程和异步分发线程；调用前必须先成功执行 init()。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool startListen();
    // 停止接收及分发线程，并清空尚未处理的报文队列。
    /**
     * @brief 停止接收及分发线程，并清空尚未处理的报文队列。
     */
    void stopListen();
    // 返回接收线程当前是否处于运行状态。
    /**
     * @brief 返回接收线程当前是否处于运行状态。
     * @return 接收线程当前是否已启动。
     */
    bool isListening() const { return listen_thread_running_; }

    // ---------- 工具函数 ----------
    // 返回配置的固定目标地址；实际发送可能优先使用已学习到的 peer 地址。
    /**
     * @brief 返回配置的固定目标地址；实际发送可能优先使用已学习到的 peer 地址。
     * @return 返回 target_addr_。
     */
    const struct sockaddr_in &getTargetAddr() const { return target_addr_; }
    // 返回本机协议设备 ID 的 6 字节二进制表示。
    /**
     * @brief 返回本机协议设备 ID 的 6 字节二进制表示。
     * @return 返回 device_id_。
     */
    const uint8_t *getDeviceId() const { return device_id_; }
    // 返回配置中使用的网卡名称。
    /**
     * @brief 返回配置中使用的网卡名称。
     * @return 返回 iface_name_。
     */
    const std::string &getInterfaceName() const { return iface_name_; }

    // 停止线程、关闭 socket、清理 peer 状态和回调表。
    /**
     * @brief 停止线程、关闭 socket、清理 peer 状态和回调表。
     */
    void close();
    // 析构时自动调用 close() 释放通信资源。
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~UdpComm();

    // 根据网卡名称查询其 IPv4 地址。
    /**
     * @brief 根据网卡名称查询其 IPv4 地址。
     * @param iface 对象名称或网络接口名；调用方保证字符串有效。
     * @param ip 输出网卡的 IPv4 文本。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool getIfaceIPv4(const std::string &iface, std::string &ip);
    // 对协议帧指定区间求和并取反，计算一字节校验和。
    /**
     * @brief 对协议帧指定区间求和并取反，计算一字节校验和。
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param offset 校验起点，单位为字节。
     * @param length 从 offset 起参与求和的字节数。
     * @return 指定区间逐字节求和后，低 8 位取反得到的协议校验字节。
     */
    static uint8_t calcChecksum(const uint8_t *data, size_t offset, size_t length);

private:
    /**
     * @brief 初始化 UdpComm 的状态和资源句柄；实际资源申请由后续初始化接口完成。
     */
    UdpComm();

    /// UDP socket 文件描述符，-1 表示尚未创建或已关闭。
    int sockfd_;
    /// 启动配置中的固定目标地址。
    struct sockaddr_in target_addr_;
    /// 最近收到合法报文的来源地址，用于 NAT 或动态端口场景下的应答。
    struct sockaddr_in peer_addr_;
    /// peer_addr_ 是否已经被有效报文学习过。
    bool peer_addr_valid_;
    /// 本地 socket 的绑定地址。
    struct sockaddr_in local_addr_;
    /// socket 和基础参数是否初始化完成。
    bool inited_;
    /// 协议帧中用于过滤报文的本机 6 字节设备 ID。
    uint8_t device_id_[6];
    /// 配置中的本地网卡名称。
    std::string iface_name_;

    /// 按控制码索引的异步业务回调表。
    std::unordered_map<uint8_t, HandlerCallback> handlers_;

    /// 监听线程相关
    /// 接收 UDP 数据的线程句柄。
    pthread_t listen_thread_;
    /// 接收线程是否已启动；volatile 保留用于线程间的轻量状态读取。
    volatile bool listen_thread_running_;
    /// 接收线程退出请求标志。
    volatile bool listen_thread_stop_;

    /** @brief 已通过基础校验的完整协议帧及其来源地址。 */
    struct PendingPacket
    {
        /// 已通过基础协议校验、等待业务分发的完整报文。
        std::vector<uint8_t> data;
        /// 报文来源地址，传给业务回调用于应答或来源识别。
        struct sockaddr_in source;
    };

    /// 按控制码分发报文的线程句柄。
    pthread_t dispatch_thread_;
    /// 分发线程是否正在运行。
    bool dispatch_thread_running_;
    /// 分发线程退出请求标志。
    bool dispatch_thread_stop_;
    /// 保护分发队列、peer 地址和线程停止条件的互斥量。
    pthread_mutex_t dispatch_mutex_;
    /// 新报文入队后唤醒分发线程。
    pthread_cond_t dispatch_cond_;
    /// 接收线程与业务线程之间的有界报文队列。
    std::deque<PendingPacket> dispatch_queue_;
    /// 队列容量上限，超过后丢弃新报文以保护内存和处理延迟。
    static const size_t DISPATCH_QUEUE_CAPACITY = 2048;

    // pthread 入口函数，转发到对应的成员循环。
    /**
     * @brief pthread 入口函数，转发到对应的成员循环。
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    static void *listen_thread_func(void *arg);
    /**
     * @brief pthread 分发线程入口，将实例指针转交到 dispatch_loop。
     * @param arg 回调上下文指针；不转移对象所有权。
     * @return 返回 NULL。
     */
    static void *dispatch_thread_func(void *arg);
    // 接收线程循环：recvfrom 收包并交给协议解析函数。
    /**
     * @brief 接收线程循环：recvfrom 收包并交给协议解析函数。
     */
    void listen_loop();
    // 分发线程循环：从队列取包并调用控制码对应的回调。
    /**
     * @brief 分发线程循环：从队列取包并调用控制码对应的回调。
     */
    void dispatch_loop();

    // 内部解析分发
    // 校验报文格式、设备 ID、长度和校验和，通过后提交异步分发队列。
    /**
     * @brief 内部解析分发
     * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
     * @param len 对应数据区的有效长度，单位为字节。
     * @param src 收到控制报文的来源地址；部分非网络接口则表示源数据。
     * @note 这里只校验和入队；具体业务在分发线程执行，避免接收线程被耗时操作阻塞。
     */
    void parseAndDispatch(const uint8_t *buf, size_t len, const struct sockaddr_in *src);

    // 将配置字符串解析成 6 字节设备 ID，支持十六进制、十进制和 ASCII 形式。
    /**
     * @brief 将配置字符串解析成 6 字节设备 ID，支持十六进制、十进制和 ASCII 形式。
     * @param str 待解析、匹配或记录的文本/原始字段。
     * @param out 至少 6 字节的输出缓冲区。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool parseDeviceId(const std::string &str, uint8_t *out);
};

#endif // UDP_COMM_H
