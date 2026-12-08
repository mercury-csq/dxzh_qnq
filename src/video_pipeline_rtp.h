/**
 * @file video_pipeline_rtp.h
 * @brief 主站 RTP 发送、RFC 4571 TCP 建链、NAL 分片和丢帧恢复。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef VIDEO_PIPELINE_RTP_H
#define VIDEO_PIPELINE_RTP_H

#include <cstddef>
#include <cstdint>

/// 查询主控或业务层是否允许继续发送 RTP 数据。
/// opaque 是注册回调时传入的业务对象指针。
typedef bool (*VideoRtpActiveCallback)(void *opaque);

/// 向业务层报告 RTP 建链、发送或网络状态异常。
/// opaque 是注册回调时传入的业务对象指针。
typedef void (*VideoRtpNetworkErrorCallback)(void *opaque);

// 配置一次 RTP 会话，并启动后台发送线程。
// tcp_mode 为 true 时使用 TCP/RFC4571，false 时使用 UDP；dest_ip 使用网络字节序。
/**
 * @brief 配置一次 RTP 会话，并启动后台发送线程。
 * @param tcp_mode true 使用 TCP，false 使用 UDP。
 * @param dest_ip 目标 IPv4 地址，采用网络字节序。
 * @param dest_port UDP/TCP 端口号，采用主机字节序。
 * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
 */
void video_rtp_configure(bool tcp_mode, uint32_t dest_ip, uint16_t dest_port,
                         uint32_t ssrc);

// 停止 RTP 会话，清空发送队列并关闭 TCP/UDP socket。
/**
 * @brief 停止 RTP 会话，清空发送队列并关闭 TCP/UDP socket。
 */
void video_rtp_stop();

// 注册 RTP 活跃状态和网络错误回调，opaque 由调用方管理生命周期。
/**
 * @brief 注册 RTP 活跃状态和网络错误回调，opaque 由调用方管理生命周期。
 * @param opaque 回调上下文指针；不转移对象所有权。
 * @param active_callback 业务回调；调用时机与生命周期见接口说明。
 * @param error_callback 业务回调；调用时机与生命周期见接口说明。
 */
void video_rtp_set_callbacks(void *opaque, VideoRtpActiveCallback active_callback,
                             VideoRtpNetworkErrorCallback error_callback);

// 设置 RTP 使用的本地网卡名称，例如 eth1；空名称不会修改当前配置。
/**
 * @brief 设置 RTP 使用的本地网卡名称，例如 eth1；空名称不会修改当前配置。
 * @param name 对象名称或网络接口名；调用方保证字符串有效。
 */
void video_rtp_set_interface_name(const char *name);

// 查询当前业务回调是否允许 RTP 发送。
/**
 * @brief 查询当前业务回调是否允许 RTP 发送。
 * @return 条件表达式 callback && callback(opaque) 的布尔结果。
 */
bool video_rtp_is_active();

// 更新 VENC 是否已初始化完成，只有 ready 为 true 时才会请求 IDR 关键帧。
/**
 * @brief 更新 VENC 是否已初始化完成，只有 ready 为 true 时才会请求 IDR 关键帧。
 * @param ready 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_rtp_set_venc_ready(bool ready);

// 更新当前 VENC 输出编码格式，RTP 负载类型和 NAL 分片规则随之切换。
/**
 * @brief 更新当前 VENC 输出编码格式，RTP 负载类型和 NAL 分片规则随之切换。
 * @param h264 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_rtp_set_codec(bool h264);

// 提交一个编码后的 H.264 访问单元到 RTP 发送队列。
// is_idr 标记该访问单元是否为关键帧，用于新会话或丢帧后的恢复。
/**
 * @brief 提交一个编码后的 H.264 访问单元到 RTP 发送队列。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_idr 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param timestamp90k RTP 时间戳，单位为 1/90000 秒。
 */
void video_rtp_push_access_unit(const uint8_t *data, size_t len, bool is_idr,
                               uint32_t timestamp90k);

#endif
