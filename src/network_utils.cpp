/**
 * @file network_utils.cpp
 * @brief Linux 网络接口存在性、IPv4 地址和管理启用状态查询。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "network_utils.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * @brief 判断指定网卡是否已经配置 IPv4 地址。
 * @return 接口具有 IPv4 地址时返回 true；查询失败或未配置时返回 false。
 */
bool network_interface_has_ipv4(const char *interface_name)
{
    // 空接口名无法参与 ioctl 查询，直接视为没有可用 IPv4。
    if (!interface_name || interface_name[0] == '\0')
        return false;

    // 使用数据报 socket 作为 ioctl 的控制句柄，不会建立实际网络连接。
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;

    struct ifreq ifr;
    std::memset(&ifr, 0, sizeof(ifr));
    // 复制接口名并强制补零，避免超长名称覆盖 ifreq 后续字段。
    std::strncpy(ifr.ifr_name, interface_name, IFNAMSIZ - 1);
    ifr.ifr_name[IFNAMSIZ - 1] = '\0';
    // 指定 IPv4 地址族，让 SIOCGIFADDR 返回该接口的 IPv4 地址信息。
    ifr.ifr_addr.sa_family = AF_INET;
    // SIOCGIFADDR 成功只表示接口已经配置 IPv4，不等同于链路一定可访问。
    const bool has_ipv4 = ioctl(fd, SIOCGIFADDR, &ifr) == 0;
    // ioctl 完成后立即释放控制 socket，避免监控线程周期查询造成 fd 泄漏。
    close(fd);
    return has_ipv4;
}

/*
 * @brief 判断指定网卡是否已经在内核/sysfs 中创建。
 * @return 接口已由内核创建时返回 true，否则返回 false。
 */
bool network_interface_exists(const char *interface_name)
{
    // 该函数只判断网卡是否已被内核创建，不判断是否 up 或是否已获得地址。
    if (!interface_name || interface_name[0] == '\0')
        return false;

    char path[IFNAMSIZ + sizeof("/sys/class/net/")];
    // sysfs 中每个网络接口对应 /sys/class/net/<name> 目录；同时检查 snprintf 是否截断。
    const int written = snprintf(path, sizeof(path), "/sys/class/net/%s", interface_name);
    // access(F_OK) 只检查路径是否存在，适用于区分驱动未创建接口和接口已出现的状态。
    return written > 0 && (size_t)written < sizeof(path) && access(path, F_OK) == 0;
}

/*
 * @brief 判断指定网卡是否处于 IFF_UP 管理启用状态。
 * @return 接口设置了 IFF_UP 时返回 true；查询失败或未启用时返回 false。
 */
bool network_interface_is_up(const char *interface_name)
{
    // 空接口名不能查询接口标志，直接返回 down。
    if (!interface_name || interface_name[0] == '\0')
        return false;

    // 通过 AF_INET 数据报 socket 获取网络接口控制句柄。
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;

    struct ifreq ifr;
    std::memset(&ifr, 0, sizeof(ifr));
    // ifreq 需要携带待查询的接口名，名称必须限制在 IFNAMSIZ 范围内。
    std::strncpy(ifr.ifr_name, interface_name, IFNAMSIZ - 1);
    ifr.ifr_name[IFNAMSIZ - 1] = '\0';
    // SIOCGIFFLAGS 读取接口管理标志；IFF_UP 表示接口被置为启用状态。
    const bool is_up = ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 &&
                       (ifr.ifr_flags & IFF_UP) != 0;
    // 查询结束后关闭临时 socket，保持周期性监控的资源使用稳定。
    close(fd);
    return is_up;
}
