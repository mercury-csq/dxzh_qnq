/**
 * @file network_utils.h
 * @brief Linux 网络接口存在性、IPv4 地址和管理启用状态查询。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_NETWORK_UTILS_H
#define ONVIF_NETWORK_UTILS_H

// 判断指定网卡是否已经配置 IPv4 地址。
/**
 * @brief 判断指定网卡是否已经配置 IPv4 地址。
 * @param interface_name Linux 网卡名称，调用方保证字符串有效。
 * @return 接口具有 IPv4 地址时返回 true；查询失败或未配置时返回 false。
 */
bool network_interface_has_ipv4(const char *interface_name);
// 判断指定网卡是否已经在内核/sysfs 中创建。
/**
 * @brief 判断指定网卡是否已经在内核/sysfs 中创建。
 * @param interface_name Linux 网卡名称，调用方保证字符串有效。
 * @return 接口已由内核创建时返回 true，否则返回 false。
 */
bool network_interface_exists(const char *interface_name);
// 判断指定网卡是否处于 IFF_UP 管理启用状态。
/**
 * @brief 判断指定网卡是否处于 IFF_UP 管理启用状态。
 * @param interface_name Linux 网卡名称，调用方保证字符串有效。
 * @return 接口设置了 IFF_UP 时返回 true；查询失败或未启用时返回 false。
 */
bool network_interface_is_up(const char *interface_name);

#endif
