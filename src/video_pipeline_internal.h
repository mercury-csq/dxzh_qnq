/**
 * @file video_pipeline_internal.h
 * @brief RTSP 包队列、MPP 解码、NPU 工作线程与 VENC 内部资源管理。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef VIDEO_PIPELINE_INTERNAL_H
#define VIDEO_PIPELINE_INTERNAL_H

#include "video_pipeline.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <atomic>
#include <mutex>
#include <vector>
#include <pthread.h>
#include <signal.h>
#include "video_pipeline_rtp.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include "ss_mpi_sys.h"
#include "ss_mpi_sys_mem.h"
#include "ss_mpi_sys_bind.h"
#include "ss_mpi_vdec.h"
#include "ss_mpi_vpss.h"
#include "ss_mpi_vb.h"
#include "ss_mpi_venc.h"
#include "sample_common_svp_npu.h"
#include "sample_common_svp_npu_model.h"
}

struct MessageHandler;

/** @brief RTSP 压缩包队列最多持有的 AVPacket 数量。 */
static const size_t kRtspPacketQueueCapacity = 512;

/** @brief MPP 解码链路句柄和逐阶段成功标志，供部分失败回滚使用。 */
struct MppDecodeCtx
{
    /** @brief 所属硬件/推理模块是否已启用。 */
    int enabled;
    /** @brief VDEC 通道是否创建成功。 */
    int vdec_created;
    /** @brief VDEC 通道是否已开始接收码流。 */
    int vdec_started;
    /** @brief VPSS 组是否创建成功。 */
    int vpss_created;
    /** @brief VPSS 组是否已启动。 */
    int vpss_started;
    /** @brief VPSS 输出通道是否已启用。 */
    int vpss_chn_enabled;
    /** @brief VPSS 通道是否附加了外部 VB pool。 */
    int vpss_pool_attached;
    /** @brief VDEC 到 VPSS 的系统绑定是否已建立。 */
    int bound;
    /** @brief VDEC 模块缓冲池是否已初始化。 */
    int vdec_mod_pool_inited;
    /** @brief VDEC 通道号。 */
    ot_vdec_chn vdec_chn;
    /** @brief VPSS 组号。 */
    ot_vpss_grp vpss_grp;
    /** @brief VPSS 输出通道号。 */
    ot_vpss_chn vpss_chn;
    /** @brief 线性输出帧 Y 平面字节数。 */
    td_u32 linear_y_size;
    /** @brief 线性输出帧的总缓冲字节数。 */
    td_u32 linear_buf_size;
    /** @brief VDEC 图片缓冲区字节数。 */
    td_u32 vdec_pic_size;
    /** @brief VDEC 运动向量缓冲区字节数。 */
    td_u32 vdec_tmv_size;
    /** @brief 已提交压缩码流的递增序号。 */
    uint64_t stream_seq;
};

/** @brief 进程内 MPP VDEC/VPSS 解码链路上下文。 */
extern MppDecodeCtx g_mpp_decode_ctx;

/** @brief RTSP 有界压缩包队列；互斥量保护队列和停止/过载状态。 */
struct RtspPacketQueue
{
    /** @brief 借用或持有的 FFmpeg 解复用上下文，所有权由外层管线管理。 */
    AVFormatContext *fmt_ctx;
    /** @brief 选中的输入视频流索引。 */
    int video_stream_index;
    /** @brief 所属后台工作线程的 pthread 句柄。 */
    pthread_t thread;
    /** @brief 保护工作队列与线程共享状态的互斥量。 */
    pthread_mutex_t mutex;
    /** @brief 队列新增数据时唤醒消费者的条件变量。 */
    pthread_cond_t not_empty;
    /** @brief 队列空出容量时唤醒生产者的条件变量。 */
    pthread_cond_t not_full;
    /** @brief 队列拥有的 AVPacket 指针，消费或停止时释放。 */
    std::deque<AVPacket *> packets;
    /** @brief 后台线程停止请求标志。 */
    int stop;
    /** @brief 输入读取线程是否已经结束。 */
    int done;
    /** @brief 读取线程最后一次 FFmpeg 操作返回值。 */
    int read_ret;
    /** @brief 过载丢包后是否等待下一个关键帧。 */
    int drop_until_keyframe;
    /** @brief 消费者是否需要重置解码器以恢复参考链。 */
    int decoder_reset_pending;
    /** @brief 累计丢弃的压缩包数量。 */
    uint64_t dropped_packets;
    /** @brief 队列过载引发的恢复次数。 */
    uint64_t overload_resets;
    /** @brief 已观察到的包队列最大深度。 */
    size_t max_depth;
    /** @brief 管线停止请求，供 FFmpeg 中断或工作循环检测。 */
    std::atomic<bool> *stop_requested;
};

/** @brief 异步推理线程及双缓冲帧，过载时替换尚未处理的旧帧。 */
struct YoloV8InferWorker
{
    /** @brief 所属后台工作线程的 pthread 句柄。 */
    pthread_t thread;
    /** @brief 保护工作队列与线程共享状态的互斥量。 */
    pthread_mutex_t mutex;
    /** @brief 唤醒推理工作线程的条件变量。 */
    pthread_cond_t cond;
    /** @brief 推理线程当前正在处理的独立帧。 */
    AVFrame *work_frame;
    /** @brief 尚未处理且可被新提交替换的独立帧。 */
    AVFrame *pending_frame;
    /** @brief 推理线程是否已经创建。 */
    int started;
    /** @brief 后台线程停止请求标志。 */
    int stop;
    /** @brief 是否存在等待推理的帧。 */
    int pending;
    /** @brief 累计提交到异步推理队列的帧数。 */
    uint64_t submitted;
    /** @brief 为降低延迟而替换的旧待处理帧数。 */
    uint64_t replaced;
};

/** @brief VENC 输入 VB 的队列深度及对齐约束。 */
enum
{
    kYolov8VencPendingBlockMax = 8,
    kYolov8VencFrameBufRatioMin = 70,
    kYolov8VencUvAddrAlign = 0x400
};

/** @brief 编码路径本地错误码，用于区分参数、初始化和缓冲故障。 */
enum
{
    VENC_LOCAL_ERR_NULL_FRAME = -1001,
    VENC_LOCAL_ERR_INIT = -1002,
    VENC_LOCAL_ERR_FORMAT = -1003,
    VENC_LOCAL_ERR_NO_VB = -1004,
    VENC_LOCAL_ERR_MMAP = -1005
};

/** @brief 与每个检测矩形配套的类别及可用置信度。 */
struct YoloV8DetectionMeta
{
    /** @brief 模型输出的类别编号。 */
    td_u16 class_id;
    /** @brief 模型后处理得到的置信度。 */
    td_float score;
    /** @brief 是否存在可用且经过校验的置信度。 */
    td_bool score_valid;
};

/** @brief NPU 模型、后处理、VENC 与输入 VB 的共享运行上下文。 */
struct YoloV8InferCtx
{
    /** @brief 所属硬件/推理模块是否已启用。 */
    int enabled;
    /** @brief ACL 运行环境是否初始化成功。 */
    int acl_inited;
    /** @brief NPU 模型是否加载成功。 */
    int model_loaded;
    /** @brief NPU 推理任务是否初始化成功。 */
    int task_inited;
    /** @brief SDK NPU 推理任务及其输入输出资源。 */
    sample_svp_npu_task_info task;
    /** @brief NPU 输入缓冲区虚拟地址。 */
    td_u8 *input_addr;
    /** @brief NPU 输入缓冲区容量，单位为字节。 */
    td_u32 input_size;
    /** @brief NPU 输入图像行跨度，单位为字节。 */
    td_u32 input_stride;
    /** @brief SDK 模型索引。 */
    td_u32 model_idx;
    /** @brief 检测后处理参数是否就绪。 */
    int postproc_ready;
    /** @brief SDK 检测后处理结构。 */
    sample_svp_npu_detection_info detection_info;
    /** @brief YOLO 检测置信度等阈值配置。 */
    sample_svp_npu_threshold yolo_threshold;
    /** @brief 最近一次后处理输出的检测矩形。 */
    ot_sample_svp_rect_info rect_info;
    /** @brief 与检测矩形逐项对应的类别和置信度。 */
    YoloV8DetectionMeta detection_meta[OT_SVP_RECT_NUM];
    /** @brief 每次更新检测结果递增的代次。 */
    uint64_t detection_generation;
    /** @brief 是否已输出模型张量布局诊断信息。 */
    int output_layout_logged;
    /** @brief 累计检测框数量。 */
    uint64_t total_boxes;
    /** @brief 累计推理帧数量。 */
    uint64_t total_frames;
    /** @brief 累计推理耗时，单位为毫秒。 */
    uint64_t total_ms;
    /** @brief 编码器配置是否就绪。 */
    int enc_ready;
    /** @brief VENC 通道是否可接收输入帧。 */
    int venc_ready;
    /** @brief VENC 所需 SYS/VB 系统是否初始化成功。 */
    int venc_sys_inited;
    /** @brief 当前模块是否拥有编码 VB pool 的释放责任。 */
    int venc_vb_owned;
    /** @brief 编码通道号。 */
    ot_venc_chn venc_chn;
    /** @brief 当前 H.264/H.265 编码 payload 类型。 */
    ot_payload_type venc_payload;
    /** @brief VENC 输入图像行跨度，单位为字节。 */
    td_u32 venc_stride;
    /** @brief VENC 输入图像总缓冲字节数。 */
    td_u32 venc_buf_size;
    /** @brief VENC 输入图像 Y 平面字节数。 */
    td_u32 venc_y_size;
    /** @brief 每个编码输入 VB block 的申请字节数。 */
    td_u32 venc_vb_blk_size;
    /** @brief 专用于编码输入的 VB pool 句柄。 */
    ot_vb_pool venc_vb_pool;
    /** @brief 编码器尚未确认消费的输入 VB block 队列。 */
    ot_vb_blk pending_vb_blk[kYolov8VencPendingBlockMax];
    /** @brief 待回收输入 VB block 的虚拟映射数组。 */
    td_u8 *pending_vb_virt[kYolov8VencPendingBlockMax];
    /** @brief 当前等待回收的输入 VB block 数量。 */
    td_u32 pending_vb_count;
    /** @brief 可选的原始编码码流输出文件。 */
    FILE *dump_fp;
    /** @brief 可选的编码发送诊断文件。 */
    FILE *trace_fp;
    /** @brief 是否已向编码器请求关键帧。 */
    int venc_idr_requested;
    /** @brief 已记录 pack 布局诊断的输出帧数。 */
    int venc_trace_frames;
    /** @brief 源视频宽度，单位为像素。 */
    int src_width;
    /** @brief 源视频高度，单位为像素。 */
    int src_height;
    /** @brief 源视频有理数帧率。 */
    AVRational fps;
    /** @brief 编码输入帧的递增时间戳。 */
    int64_t encode_pts;
};

/** @brief 编码 AU、关键帧、码率和 RTP 队列的窗口统计。 */
struct H264RuntimeStats
{
    /** @brief 编码统计窗口的起始毫秒时刻。 */
    uint64_t window_start_ms;
    /** @brief 当前统计窗口的编码访问单元数量。 */
    uint64_t frame_count;
    /** @brief 当前统计窗口的 IDR 访问单元数量。 */
    uint64_t idr_count;
    /** @brief 当前统计窗口累计的压缩字节数。 */
    uint64_t encoded_bytes;
    /** @brief 当前统计窗口最大的访问单元字节数。 */
    size_t max_au_bytes;
    /** @brief 当前统计窗口 RTP 队列深度峰值。 */
    size_t rtp_queue_high_water;
    /** @brief 当前统计窗口 RTP 队列溢出次数。 */
    uint64_t rtp_queue_overflow_count;
};

/** @brief YOLO 模型、后处理与 VENC 共享上下文。 */
extern YoloV8InferCtx g_yolov8_ctx;
/** @brief 保护检测矩形、类别和结果代次的互斥量。 */
extern pthread_mutex_t g_yolov8_rect_mutex;
/** @brief 编码输出和 RTP 队列的当前统计窗口。 */
extern H264RuntimeStats g_h264_stats;
/** @brief 保护 H.264/H.265 参数集缓存的互斥量。 */
extern std::mutex g_h264_parameter_set_mutex;
/** @brief 带 Annex B 起始码的 H.264 SPS 缓存。 */
extern std::vector<uint8_t> g_h264_sps_annexb;
/** @brief 带 Annex B 起始码的 H.264 PPS 缓存。 */
extern std::vector<uint8_t> g_h264_pps_annexb;
/** @brief 带 Annex B 起始码的 H.265 VPS 缓存。 */
extern std::vector<uint8_t> g_h265_vps_annexb;
/** @brief 带 Annex B 起始码的 H.265 SPS 缓存。 */
extern std::vector<uint8_t> g_h265_sps_annexb;
/** @brief 带 Annex B 起始码的 H.265 PPS 缓存。 */
extern std::vector<uint8_t> g_h265_pps_annexb;

// 获取当前单调时间的毫秒值，用于超时判断、帧率统计和推理间隔控制。
/**
 * @brief 返回系统时钟的毫秒时间，用于现有视频统计和调度。
 * @return 用于当前超时或调度流程的毫秒时间值。
 */
uint64_t now_ms(void);

// 将 RTSP 地址中的用户名和密码应用到输出地址，供 FFmpeg 建立认证连接。
/**
 * @brief 将 RTSP 地址中的用户名和密码应用到输出地址，供 FFmpeg 建立认证连接。
 * @param in_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param out_url 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param out_len 对应输出缓冲区的容量，单位为字节；字符串容量应包含终止符。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int apply_rtsp_credentials(const char *in_url, char *out_url, size_t out_len);

// 打开 RTSP 输入、探测视频流参数，并启动后台线程读取压缩视频包。
/**
 * @brief 打开 RTSP 输入、探测视频流参数，并启动后台线程读取压缩视频包。
 * @param rtsp_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
 * @param fmt_ctx FFmpeg 解析器、解码器、解复用上下文或视频流参数。
 * @param video_stream_index 视频流索引，或用于接收该索引的输出指针。
 * @param codecpar FFmpeg 解析器、解码器、解复用上下文或视频流参数。
 * @param packet_queue RTSP 有界包队列，访问需遵循其 mutex/condition 约定。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int rtsp_pull_stream(const char *rtsp_url, AVFormatContext **fmt_ctx,
                     int *video_stream_index, AVCodecParameters **codecpar,
                     RtspPacketQueue *packet_queue);

// 从 RTSP 有界队列取出一个压缩包，同时返回是否需要重置解码器。
/**
 * @brief 从 RTSP 有界队列取出一个压缩包，同时返回是否需要重置解码器。
 * @param queue RTSP 有界包队列，访问需遵循其 mutex/condition 约定。
 * @param packet 待填充的 AVPacket 或 RTP 包数据，具体类型以声明为准。
 * @param reset_decoder 输出是否需要因队列过载或码流失步重置解码器。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int rtsp_packet_queue_pop(RtspPacketQueue *queue, AVPacket *packet,
                          int *reset_decoder);

// 停止 RTSP 读取线程，唤醒等待者并释放队列中尚未消费的 AVPacket。
/**
 * @brief 停止 RTSP 读取线程，唤醒等待者并释放队列中尚未消费的 AVPacket。
 * @param queue RTSP 有界包队列，访问需遵循其 mutex/condition 约定。
 */
void rtsp_packet_queue_stop(RtspPacketQueue *queue);

// 将 RTSP 压缩包通过 FFmpeg parser 拆成 AU，送入 VDEC，并尝试取出一帧 VPSS 输出。
/**
 * @brief 将 RTSP 压缩包通过 FFmpeg parser 拆成 AU，送入 VDEC，并尝试取出一帧 VPSS 输出。
 * @param packet_queue RTSP 有界包队列，访问需遵循其 mutex/condition 约定。
 * @param parser_ctx FFmpeg 解析器、解码器、解复用上下文或视频流参数。
 * @param dec_ctx FFmpeg 解析器、解码器、解复用上下文或视频流参数。
 * @param dec_frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param mpp_frame_info MPP 视频帧描述，使用后须由所属模块归还底层帧。
 * @param reset_decoder 输出是否需要因队列过载或码流失步重置解码器。
 * @return 1 表示取得一帧；0 表示暂未取得帧；负值表示失败或输入结束，按调用路径处理。
 */
int mpp_decode_frame(RtspPacketQueue *packet_queue, AVCodecParserContext *parser_ctx,
                     AVCodecContext *dec_ctx, AVFrame *dec_frame,
                     ot_video_frame_info *mpp_frame_info, int *reset_decoder);

// 解除 AVFrame 对 MPP 映射地址的引用，并把 VPSS 帧归还到底层缓冲池。
/**
 * @brief 解除 AVFrame 对 MPP 映射地址的引用，并把 VPSS 帧归还到底层缓冲池。
 * @param frame_info MPP 视频帧描述，使用后须由所属模块归还底层帧。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void mpp_decoder_release_frame(ot_video_frame_info *frame_info, AVFrame *frame);

// 初始化 VDEC、VPSS、模块缓冲池以及 VDEC 到 VPSS 的 MPP 绑定链路。
/**
 * @brief 初始化 VDEC、VPSS、模块缓冲池以及 VDEC 到 VPSS 的 MPP 绑定链路。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param type 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @param venc_vb_pool 编码专用 VB pool，可供解码/VPSS 链路复用。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
td_s32 mpp_decoder_init(td_u32 width, td_u32 height, ot_payload_type type,
                        ot_vb_pool venc_vb_pool);

// 按初始化的逆序停止并销毁 VDEC、VPSS、模块池和系统绑定。
/**
 * @brief 按初始化的逆序停止并销毁 VDEC、VPSS、模块池和系统绑定。
 */
void mpp_decoder_deinit();

// 初始化 VENC 所需的 VB/SYS 系统资源，并计算编码帧的 stride 和 buffer 大小。
/**
 * @brief 初始化 VENC 所需的 VB/SYS 系统资源，并计算编码帧的 stride 和 buffer 大小。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param hw_decoder 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param type 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
td_s32 video_pipeline_platform_init_venc_system(td_u32 width, td_u32 height,
                                                int hw_decoder,
                                                ot_payload_type type);

// 返回平台适配层创建的 VENC 专用 VB pool，供 VPSS 用户通道复用。
/**
 * @brief 返回平台适配层创建的 VENC 专用 VB pool，供 VPSS 用户通道复用。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
ot_vb_pool video_pipeline_platform_get_venc_vb_pool();

// 初始化 YOLO 推理运行环境、模型任务和输入输出资源。
/**
 * @brief 初始化 YOLO 推理运行环境、模型任务和输入输出资源。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_platform_infer_init();

// 释放平台适配层持有的 YOLO 推理资源。
/**
 * @brief 释放平台适配层持有的 YOLO 推理资源。
 */
void video_pipeline_platform_infer_deinit();

// 获取当前编码帧率控制值，供 VENC GOP、码率和输出节奏使用。
/**
 * @brief 获取当前编码帧率控制值，供 VENC GOP、码率和输出节奏使用。
 * @return 计算或读取到的无符号数值，具体单位及特殊值见上述说明。
 */
td_u32 video_pipeline_platform_get_rc_fps();

// 设置当前源视频的宽高和帧率，供编码与推理模块读取。
/**
 * @brief 设置当前源视频的宽高和帧率，供编码与推理模块读取。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param fps 视频帧率，以有理数表示。
 */
void video_pipeline_platform_set_source(int width, int height, AVRational fps);

// 返回当前保存的源视频帧率。
/**
 * @brief 返回当前保存的源视频帧率。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
AVRational video_pipeline_platform_get_source_fps();

// 查询平台编码器是否已经打开并可使用。
/**
 * @brief 查询平台编码器是否已经打开并可使用。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool video_pipeline_platform_encoder_ready();

// 释放平台编码器、VENC 通道、VB pool 及相关日志资源。
/**
 * @brief 释放平台编码器、VENC 通道、VB pool 及相关日志资源。
 */
void video_pipeline_platform_free_encoder();

// 根据输入编码类型和帧率打开平台编码器。
/**
 * @brief 根据输入编码类型和帧率打开平台编码器。
 * @param codec_id 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @param fps 视频帧率，以有理数表示。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_platform_open_encoder(enum AVCodecID codec_id, AVRational fps);

// 查询当前是否启用了 YOLO 推理功能。
/**
 * @brief 查询当前是否启用了 YOLO 推理功能。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool video_pipeline_platform_inference_enabled();

// 使用当前推理模型处理一帧图像，返回 0 表示推理成功。
/**
 * @brief 使用当前推理模型处理一帧图像，返回 0 表示推理成功。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_platform_run_inference(const AVFrame *frame);

// 对推理输出进行后处理，并把检测框、标签等结果绘制到图像上。
/**
 * @brief 对推理输出进行后处理，并把检测框、标签等结果绘制到图像上。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void video_pipeline_platform_postprocess_and_draw(AVFrame *frame);

// 记录一次推理耗时，用于运行时性能统计。
/**
 * @brief 记录一次推理耗时，用于运行时性能统计。
 * @param elapsed_ms 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
 */
void video_pipeline_platform_record_inference(uint64_t elapsed_ms);

// 为当前线程设置 NPU/ACL 设备上下文。
/**
 * @brief 为当前线程设置 NPU/ACL 设备上下文。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_platform_set_acl_device();

// 清理当前线程使用的 NPU/ACL 设备上下文。
/**
 * @brief 清理当前线程使用的 NPU/ACL 设备上下文。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_platform_reset_acl_device();

// 更新平台层的 VENC 就绪状态，供本地推流和业务层判断编码链路是否可用。
/**
 * @brief 更新平台层的 VENC 就绪状态，供本地推流和业务层判断编码链路是否可用。
 * @param ready 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_pipeline_platform_set_venc_ready(bool ready);

// 让本地 RTSP session 使用与 VENC 相同的编码格式。
/**
 * @brief 让本地 RTSP session 使用与 VENC 相同的编码格式。
 * @param h264 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
void video_pipeline_platform_set_venc_codec(bool h264);

// 将一个完整 H264/H265 访问单元推送到本地 RTSP 客户端。
/**
 * @brief 将一个完整 H264/H265 访问单元推送到本地 RTSP 客户端。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_key 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool video_pipeline_platform_push_local_rtsp(const uint8_t *data, size_t len,
                                              bool is_key);

// 将一个完整访问单元送入 RTP/UDP 发送链路。
/**
 * @brief 将一个完整访问单元送入 RTP/UDP 发送链路。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @param is_idr 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param timestamp90k RTP 时间戳，单位为 1/90000 秒。
 */
void video_pipeline_platform_push_rtp(const uint8_t *data, size_t len, bool is_idr,
                                      uint32_t timestamp90k);

// 按时间间隔调度一次 YOLO 推理，可选择提交到后台推理线程。
/**
 * @brief 按时间间隔调度一次 YOLO 推理，可选择提交到后台推理线程。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param worker 异步 YOLO 工作线程上下文，调用方负责启动与停止配对。
 * @param infer_interval_ms 两次推理调度之间的最小间隔，单位为毫秒。
 * @param next_inference_ms 计时值或下一次调度时刻；毫秒与时钟来源以接口流程为准。
 */
void yolov8_infer_frame(AVFrame *frame, YoloV8InferWorker *worker,
                        int infer_interval_ms, uint64_t *next_inference_ms);

// 初始化 YOLO 推理工作线程及其双缓冲 AVFrame。
/**
 * @brief 初始化 YOLO 推理工作线程及其双缓冲 AVFrame。
 * @param worker 异步 YOLO 工作线程上下文，调用方负责启动与停止配对。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_infer_worker_start(YoloV8InferWorker *worker, int width, int height);

// 停止 YOLO 推理工作线程，并释放双缓冲帧和同步对象。
/**
 * @brief 停止 YOLO 推理工作线程，并释放双缓冲帧和同步对象。
 * @param worker 异步 YOLO 工作线程上下文，调用方负责启动与停止配对。
 */
void yolov8_infer_worker_stop(YoloV8InferWorker *worker);

// 加载 16 点阵汉字字体文件，供图像中文水印和检测标签绘制使用。
/**
 * @brief 加载 16 点阵汉字字体文件，供图像中文水印和检测标签绘制使用。
 * @param path 文件或目录路径；具体用途见函数说明。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_load_hzk16(const char *path);

// 根据类别 ID 返回对应的中文或英文类别名称。
/**
 * @brief 根据类别 ID 返回对应的中文或英文类别名称。
 * @param class_id 检测类别、矩形元数据、推理结果代次或命中标志。
 * @return 借用的结果数据指针；空值处理与有效期见实现及调用方约定。
 */
const char *yolov8_get_class_label(int class_id);

// 在 NV21/YUV 图像上绘制文本，支持中文点阵和 ASCII 字符缩放。
/**
 * @brief 在 NV21/YUV 图像上绘制文本，支持中文点阵和 ASCII 字符缩放。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param x 图像坐标，单位为像素。
 * @param y 图像坐标，单位为像素。
 * @param text 待解析、匹配或记录的文本/原始字段。
 * @param text_luma 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param text_u 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param text_v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param chinese_scale ASCII/中文点阵缩放倍数或边框厚度，按像素绘制。
 * @param ascii_scale ASCII/中文点阵缩放倍数或边框厚度，按像素绘制。
 */
void yolov8_draw_text(AVFrame *frame, int x, int y, const char *text,
                      td_u8 text_luma = 82, td_u8 text_u = 90, td_u8 text_v = 240,
                      int chinese_scale = 2, int ascii_scale = 2);

// 绘制设备联网、报警等运行状态水印。
/**
 * @brief 绘制设备联网、报警等运行状态水印。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param message_handler 共享协议处理器，供查询状态、告警上报或照片上传使用。
 */
void draw_device_status_watermark(AVFrame *frame, const MessageHandler &message_handler);

// 绘制缓存的 YOLO 检测框和类别标签。
/**
 * @brief 绘制缓存的 YOLO 检测框和类别标签。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void yolov8_draw_cached_rects(AVFrame *frame);

// 绘制融合后的检测结果、状态信息或其他业务叠加层。
/**
 * @brief 绘制融合后的检测结果、状态信息或其他业务叠加层。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void draw_fusion_overlay_results(AVFrame *frame);

// 根据 AI 检测结果触发抓拍、告警或相关业务处理。
/**
 * @brief 根据 AI 检测结果触发抓拍、告警或相关业务处理。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param message_handler 借用的协议处理器，供告警上报或照片上传使用。
 */
void handle_ai_detection_capture(AVFrame *frame, MessageHandler &message_handler);

// 执行一次真实的 YOLO 推理，输入为当前视频帧。
/**
 * @brief 执行一次真实的 YOLO 推理，输入为当前视频帧。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
td_s32 yolov8_run_inference_real(const AVFrame *frame);

// 初始化 YOLO 模型、ACL 资源和后处理状态。
/**
 * @brief 初始化 YOLO 模型、ACL 资源和后处理状态。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_infer_init(void);

// 释放 YOLO 模型、ACL 任务和推理输入输出资源。
/**
 * @brief 释放 YOLO 模型、ACL 任务和推理输入输出资源。
 */
void yolov8_infer_deinit(void);

// 对输入帧执行推理后处理，并绘制检测结果及业务叠加信息。
/**
 * @brief 对输入帧执行推理后处理，并绘制检测结果及业务叠加信息。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void yolov8_postprocess_and_draw(AVFrame *frame);

// 将 AVFrame 的 YUV 数据复制到 VENC VB，并编码后推送到 RTSP/RTP 链路。
/**
 * @brief 将 AVFrame 的 YUV 数据复制到 VENC VB，并编码后推送到 RTSP/RTP 链路。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 0 表示成功；VENC_LOCAL_ERR_* 表示本地参数或资源错误，其他非零值来自 SDK。
 */
int yolov8_encode_and_push_frame(AVFrame *frame);

// 直接把 MPP 输出帧送入 VENC；非法参数时回退到 AVFrame 转换路径。
/**
 * @brief 直接把 MPP 输出帧送入 VENC；非法参数时回退到 AVFrame 转换路径。
 * @param mpp_frame MPP 视频帧描述，使用后须由所属模块归还底层帧。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_encode_and_push_mpp_frame(ot_video_frame_info *mpp_frame, AVFrame *frame);

// 初始化 VENC 系统、公共 VB 配置和编码专用 VB pool。
/**
 * @brief 初始化 VENC 系统、公共 VB 配置和编码专用 VB pool。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param hw_decoder 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param type 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
td_s32 yolov8_init_venc_system(td_u32 width, td_u32 height, int hw_decoder,
                               ot_payload_type type);

// 获取终端固定的编码目标帧率。
/**
 * @brief 获取终端固定的编码目标帧率。
 * @return 25 FPS。
 */
td_u32 yolov8_get_rc_fps(void);

// 停止 VENC、释放待处理 VB block、销毁 VB pool 并清理编码状态。
/**
 * @brief 停止 VENC、释放待处理 VB block、销毁 VB pool 并清理编码状态。
 */
void yolov8_free_encoder(void);

// 打开编码器相关的 H264 dump 和 VENC trace 文件。
/**
 * @brief 打开编码器相关的 H264 dump 和 VENC trace 文件。
 * @param codec_id 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @param fps 视频帧率，以有理数表示。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_open_encoder(enum AVCodecID codec_id, AVRational fps);

// 初始化整个视频硬件链路，并按需启动 VENC、VDEC、VPSS 和 YOLO 推理模块。
/**
 * @brief 初始化整个视频硬件链路，并按需启动 VENC、VDEC、VPSS 和 YOLO 推理模块。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @param hw_decoder 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param codec_id 媒体编码格式、SDK payload 类型或其他当前操作类型。
 * @param source_fps 视频帧率，以有理数表示。
 * @param decode_only 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param output_fps 输出经校验或计算的处理帧率。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_initialize_hardware(int width, int height, int hw_decoder,
                                       enum AVCodecID codec_id, AVRational source_fps,
                                       int decode_only, int *output_fps);

// 发送 VDEC EOS、停止解码链路并释放编码器与推理资源。
/**
 * @brief 发送 VDEC EOS、停止解码链路并释放编码器与推理资源。
 */
void video_pipeline_cleanup_hardware();

#endif
