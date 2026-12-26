/**
 * @file record_writer.h
 * @brief 手动录像：把 VENC 产出的 Annex-B AU 转封装为 MPEG-TS 文件，由网页按键控制开始/停止。
 * @details 与 HLS 共用同一套“等关键帧建流、按 90kHz pts 写包”的思路；
 *          选择 MPEG-TS 是因为无需构造 hvcC/avcC，H.264/H.265 都能直接封装且可被通用播放器打开。
 */

#ifndef RECORD_WRITER_H
#define RECORD_WRITER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化录像目录，准备手动录像所需的运行环境。
 * @param dir 录像保存目录；为 NULL 或空串时使用 /data/records，创建失败时回退 ./records。
 * @return 0 表示目录可用，-1 表示目录不可用（后续 begin 会失败）。
 */
int record_writer_init(const char *dir);

/** @brief 程序退出时调用：若仍在录像则写完 trailer 并关闭文件。 */
void record_writer_deinit(void);

/**
 * @brief 请求开始录像。
 * @return 0 表示已受理（等下一个关键帧正式建文件）；
 *         -1 表示已在录像中；-2 表示目录不可用。
 */
int record_writer_begin(void);

/**
 * @brief 结束录像并写完文件尾部。
 * @return 0 成功；-1 表示当前未在录像。
 */
int record_writer_end(void);

/** @brief 返回是否处于录像状态（含等待首个关键帧的阶段）。 */
int record_writer_is_recording(void);

/**
 * @brief 取出当前录像文件路径。
 * @param buf 输出缓冲区。
 * @param size 缓冲区字节数。
 * @return 0 表示已拷贝路径；-1 表示未在录像或缓冲区不足。
 */
int record_writer_current_file(char *buf, size_t size);

/** @brief 返回本次录像已持续的毫秒数，未在录像时返回 0。 */
unsigned int record_writer_elapsed_ms(void);

/**
 * @brief 写入一个完整访问单元，与 hls_writer_write_access_unit 在同一码流分发点调用。
 * @param data Annex-B 码流。
 * @param len 字节数。
 * @param pts90k 90kHz 时间戳。
 * @param is_idr 是否关键帧。
 * @param is_hevc 0=H.264，非 0=H.265。
 */
void record_writer_write_access_unit(const uint8_t *data, size_t len,
                                     int64_t pts90k, int is_idr, int is_hevc);

#ifdef __cplusplus
}
#endif

#endif // RECORD_WRITER_H
