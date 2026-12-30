/**
 * @file cellular_manager.h
 * @brief 蜂窝调制解调器 AT 配置、网络注册和 ECM IPv4 启动。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_CELLULAR_MANAGER_H
#define ONVIF_CELLULAR_MANAGER_H

#include <functional>
#include <string>

// 蜂窝网络管理器：负责 Modem AT 配置、ECM 网卡发现、DHCP 获取地址和 IPv4 兜底。
/** @brief 负责 Modem AT 配置及 ECM 数据网络启动的单例。 */
class CellularManager
{
public:
    /// 返回 true 表示当前业务仍允许继续执行蜂窝网络初始化。
    using RunningCallback = std::function<bool()>;

    // 获取进程内唯一的蜂窝网络管理器实例。
    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static CellularManager &instance();

    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    CellularManager(const CellularManager &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    CellularManager &operator=(const CellularManager &) = delete;

    // 设置启动等待和 Modem 配置期间使用的运行状态回调。
    /**
     * @brief 设置启动等待和 Modem 配置期间使用的运行状态回调。
     * @param callback 业务回调；调用时机与生命周期见接口说明。
     */
    void setRunningCallback(RunningCallback callback);

    // 执行蜂窝网络启动流程；成功时 interfaceName() 应能取得可用网卡。
    /**
     * @brief 执行蜂窝网络启动流程；成功时 interfaceName() 应能取得可用网卡。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool start();

    // 返回当前识别到的 ECM/蜂窝网络接口名称。
    /**
     * @brief 返回当前识别到的 ECM/蜂窝网络接口名称。
     * @return 返回 interface_name_。
     */
    const std::string &interfaceName() const { return interface_name_; }

    // 返回 Modem AT 响应中解析出的 IPv4 地址。
    /**
     * @brief 返回 Modem AT 响应中解析出的 IPv4 地址。
     * @return 返回 modem_ipv4_。
     */
    const std::string &modemIpv4() const { return modem_ipv4_; }

    // 返回平台使用的 AT 串口设备路径。
    /**
     * @brief 返回平台使用的 AT 串口设备路径。
     * @return 借用的结果数据指针；空值处理与有效期见实现及调用方约定。
     */
    static const char *atDevicePath();

    // 查询已打开串口的 ECM 拨号状态，返回 1、0 或 -1（未知）。
    static int queryDialState(int fd);

private:
    // 私有构造函数，配合 instance() 实现单例。
    /**
     * @brief 私有构造函数，配合 instance() 实现单例。
     */
    CellularManager();

    // 查询上层运行状态，决定等待或配置流程是否继续。
    /**
     * @brief 查询上层运行状态，决定等待或配置流程是否继续。
     * @return 条件表达式 running_callback_ ? running_callback_() : true 的布尔结果。
     */
    bool running() const;

    // 打开 AT 串口，配置 USB ECM 模式、APN 并激活 Modem 数据面。
    /**
     * @brief 打开 AT 串口，配置 USB ECM 模式、APN 并激活 Modem 数据面。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool configureModem();

    // 轮询 Modem 的 CEREG/CGREG/CREG 状态，等待网络注册完成。
    /**
     * @brief 轮询 Modem 的 CEREG/CGREG/CREG 状态，等待网络注册完成。
     * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool waitRegistration(int fd);

    // 等待 ECM 激活后 Linux 创建对应网卡。
    /**
     * @brief 等待 ECM 激活后 Linux 创建对应网卡。
     * @return 条件表达式 !interface_name_.empty() 的布尔结果。
     */
    bool waitForInterface();

    // 停止旧 udhcpc 进程并重新启动 DHCP 客户端。
    /**
     * @brief 停止旧 udhcpc 进程并重新启动 DHCP 客户端。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool restartDhcp();

    // DHCP 失败时使用 Modem 返回的 IPv4 地址配置网卡和默认路由。
    /**
     * @brief DHCP 失败时使用 Modem 返回的 IPv4 地址配置网卡和默认路由。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool configureIpv4Fallback();

    // 记录网卡 operstate 和 carrier 状态，辅助诊断链路问题。
    /**
     * @brief 记录网卡 operstate 和 carrier 状态，辅助诊断链路问题。
     */
    void logLinkState() const;

    // 按配置优先级和网卡名称特征查找蜂窝/ECM 接口。
    /**
     * @brief 按配置优先级和网卡名称特征查找蜂窝/ECM 接口。
     * @return 处理得到的文本结果；未得到有效内容时可能为空串。
     */
    std::string findInterface() const;

    /// ECM/蜂窝网络接口名称。
    std::string interface_name_;

    /// Modem AT 响应中的 IPv4 地址及 DNS 配置。
    std::string modem_ipv4_;
    /** @brief Modem 返回的主 DNS IPv4 地址。 */
    std::string modem_dns1_;
    /** @brief Modem 返回的备用 DNS IPv4 地址。 */
    std::string modem_dns2_;

    /// 上层停止控制回调；为空时由实现视为持续运行。
    RunningCallback running_callback_;
};

#endif
