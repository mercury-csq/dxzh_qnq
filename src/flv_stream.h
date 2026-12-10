/**
 * @file flv_stream.h
 * @brief 低延迟 HTTP-FLV 输出：把 VENC 产出的 H.264 AU 打成 FLV 标签，
 *        通过内置的轻量 HTTP 服务（独立端口）推给网页播放器。
 */

#ifndef FLV_STREAM_H
#define FLV_STREAM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 HTTP-FLV 服务。
 * @param port 监听端口，0 表示使用默认 8080。
 * @return 0 成功，-1 失败。
 */
int flv_stream_start(int port);

/** @brief 停止服务，断开所有客户端。 */
void flv_stream_stop(void);

/** @brief 当前是否处于监听状态。 */
int flv_stream_is_active(void);

/**
 * @brief 写入一个完整访问单元（仅支持 H.264；H.265 直接忽略）。
 * @param data    Annex-B 码流（关键帧需含 SPS/PPS）。
 * @param len     字节数。
 * @param pts90k  90kHz 时间戳。
 * @param is_idr  是否关键帧。
 * @param is_hevc 非 0 表示 H.265，当前不输出。
 */
void flv_stream_write_access_unit(const uint8_t *data, size_t len,
                                  int64_t pts90k, int is_idr, int is_hevc);

#ifdef __cplusplus
}
#endif

#endif
