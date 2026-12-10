/**
 * @file hls_writer.h
 * @brief 把编码后的 H.264/H.265 AU 写成 HLS 分片，供 lighttpd 静态托管给网页预览。
 */

#ifndef HLS_WRITER_H
#define HLS_WRITER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 HLS 输出并清理上次残留的分片。
 * @param dir 分片输出目录，通常为 /tmp/hls（tmpfs，避免写 Flash）。
 * @return 0 成功，-1 失败。
 */
int hls_writer_start(const char *dir);

/** @brief 停止 HLS 输出，写完 m3u8 trailer 并释放 FFmpeg 上下文。 */
void hls_writer_stop(void);

/**
 * @brief 写入一个完整访问单元。
 * @param data         Annex-B 格式码流（含 SPS/PPS/VPS）。
 * @param len          字节数。
 * @param pts90k       90kHz 时间戳。
 * @param is_idr       是否为关键帧（会等待第一个关键帧后再建 muxer）。
 * @param is_hevc      0=H.264，非 0=H.265。
 */
void hls_writer_write_access_unit(const uint8_t *data, size_t len,
                                  int64_t pts90k, int is_idr, int is_hevc);

/** @brief 当前是否处于输出状态。 */
int hls_writer_is_active(void);

/**
 * @brief 记录一次观看心跳（由网页周期性上报）。
 *
 * 无心跳超过内部空闲阈值后停止封装 HLS；收到新心跳后等下一个关键帧恢复，
 * 避免无人观看时白白占用 CPU 与内存带宽。
 */
void hls_writer_touch_viewer(void);

#ifdef __cplusplus
}
#endif

#endif
