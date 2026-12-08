/**
 * @file default_config.h
 * @brief 设备默认配置的路径、内容及原子生成接口。
 */
#ifndef ONVIF_DEFAULT_CONFIG_H
#define ONVIF_DEFAULT_CONFIG_H

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace default_config {
/** @brief 由统一模块负责生成的配置文件类型。 */
enum class File { Alarm, Device, RtspAuth, UdpOnline, Nanoradar };

/** @brief 由设备启动参数提供的 UDP 默认值，避免固化部署网络信息。 */
struct UdpSettings
{
    std::string target_ip;
    uint16_t target_port = 0;
    std::string iface_name;
    std::string device_id;
};

/** @brief 返回原有部署路径；相对路径仍以进程工作目录为基准。 */
const char *path(File file);
/** @brief 返回完整默认内容；UDP 类型必须传入有效的部署参数。 */
std::string contents(File file, const UdpSettings &udp = UdpSettings());
/**
 * @brief 生成缺失或零字节配置，保留现有非空文件及其权限。
 * @param file 配置类型，用于选择默认内容和新文件权限。
 * @param override_path 非空时指定实际路径，便于兼容现有调用和独立测试。
 * @param udp UDP 配置使用的启动默认值，其他类型忽略。
 * @return 成功返回 true；失败时打印路径和 errno，不发布残缺文件。
 */
bool ensure(File file, const std::string &override_path = std::string(),
            const UdpSettings &udp = UdpSettings());
/**
 * @brief 原子写入完整内容；用于业务模块保存已解析的 UDP 配置。
 * @param permissions 新文件权限；替换已有普通文件时保留原有访问权限。
 * @return 写入、同步、关闭及重命名均成功时返回 true。
 */
bool write_atomic(const std::string &path, const std::string &content, mode_t permissions);
}

#endif
