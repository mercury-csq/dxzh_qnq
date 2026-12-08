/**
 * @file video_pipeline_yolo.cpp
 * @brief YOLO 模型加载、输入转换、检测后处理及 YUV 文字绘制。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "video_pipeline_internal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>

/** @brief 保护检测矩形、类别和结果代次的互斥量。 */
pthread_mutex_t g_yolov8_rect_mutex = PTHREAD_MUTEX_INITIALIZER;

// 显示 YOLOv8 推理性能统计信息
/**
 * @brief 显示 YOLOv8 推理性能统计信息
 */
static void yolov8_show_perf_stats(void)
{
    // 仅在已启用推理且帧数非零时计算累计平均耗时与吞吐量；
    // 读取总帧数、总耗时和总框数进行打印，此函数不重置统计窗口。
    if (!g_yolov8_ctx.enabled || g_yolov8_ctx.total_frames == 0)
    {
        return;
    }
    uint64_t avg_ms = g_yolov8_ctx.total_ms / g_yolov8_ctx.total_frames;
    uint64_t secs = g_yolov8_ctx.total_ms / 1000ULL;
    double fps = (double)g_yolov8_ctx.total_frames / (double)(secs > 0 ? secs : 1);
    printf("\n========== YOLOv8 Inference Statistics ==========\n");
    printf("Total frames: %llu\n", (unsigned long long)g_yolov8_ctx.total_frames);
    printf("Total time: %llu ms (%llu seconds)\n",
           (unsigned long long)g_yolov8_ctx.total_ms,
           (unsigned long long)secs);
    printf("Average frame time: %llu ms\n", (unsigned long long)avg_ms);
    printf("Average FPS: %.2f\n", fps);
    printf("Total boxes: %llu\n", (unsigned long long)g_yolov8_ctx.total_boxes);
    printf("=================================================\n\n");
}

// 限制整数值在指定范围内
/**
 * @brief 限制整数值在指定范围内
 * @param v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param lo 数值限制的下界或上界。
 * @param hi 数值限制的下界或上界。
 * @return 限制到闭区间 [lo, hi] 的输入值。
 */
static inline int clamp_int(int v, int lo, int hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

// 检查像素格式是否为平面 YUV420 格式
/**
 * @brief 判断 FFmpeg 像素格式是否为 YUV420P 或 YUVJ420P。
 * @param fmt FFmpeg AVPixelFormat 的整数值。
 * @return 返回 (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P)。
 */
static int is_planar_420_format(int fmt)
{
    return (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P);
}

/// YOLO 模型类别名称表；类别下标必须与模型输出的 class_id 保持一致（当前仅“鸟”一类）。
static const char *const g_coco_labels[] = {
    "Bird",
};
/** @brief 与模型类别顺序对应的 GB2312 标签字节。 */
static const unsigned char g_coco_labels_gb2312[][32] = {
    {0xC4, 0xF1, 0x00}  ///< 鸟
};
/** @brief 模型类别标签总数。 */
static int g_coco_labels_count = sizeof(g_coco_labels_gb2312) / sizeof(g_coco_labels_gb2312[0]);

/*
 * @brief 根据类别 ID 返回对应的中文或英文类别名称。
 * @param class_id 检测类别、矩形元数据、推理结果代次或命中标志。
 * @return 类别名称；越界类别使用通用 object 标签。
 */
const char *yolov8_get_class_label(int class_id)
{
    // 检测结果可能包含越界类别，统一返回 object，避免使用非法数组下标。
    if (class_id < 0 || class_id >= g_coco_labels_count)
        return "object";
    return g_coco_labels[class_id];
}

/**
 * @brief 返回 5x7 ASCII 点阵；中文字符不在这里处理，而是由 HZK16 字库读取点阵。
 * @param ch 协议通道号，从 1 开始计数。
 * @return 借用的结果数据指针；空值处理与有效期见实现及调用方约定。
 */
static const td_u8 *yolov8_get_glyph(char ch)
{
    // 返回 5x7 ASCII 点阵；中文字符不在这里处理，而是由 HZK16 字库读取点阵。
    static const td_u8 digits[10][7] = {
        {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31}, {30, 1, 1, 14, 1, 1, 30}, {2, 6, 10, 18, 31, 2, 2}, {31, 16, 16, 30, 1, 1, 30}, {14, 16, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8}, {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 1, 14}};
    static const td_u8 letters[26][7] = {
        {0, 0, 14, 1, 15, 17, 15}, {16, 16, 30, 17, 17, 17, 30}, {0, 0, 15, 16, 16, 16, 15}, {1, 1, 15, 17, 17, 17, 15}, {0, 0, 14, 17, 31, 16, 14}, {6, 8, 30, 8, 8, 8, 8}, {0, 0, 15, 17, 15, 1, 14}, {16, 16, 30, 17, 17, 17, 17}, {4, 0, 12, 4, 4, 4, 14}, {2, 0, 6, 2, 2, 18, 12}, {16, 16, 18, 20, 24, 20, 18}, {12, 4, 4, 4, 4, 4, 14}, {0, 0, 26, 21, 21, 21, 21}, {0, 0, 30, 17, 17, 17, 17}, {0, 0, 14, 17, 17, 17, 14}, {0, 0, 30, 17, 30, 16, 16}, {0, 0, 15, 17, 15, 1, 1}, {0, 0, 22, 24, 16, 16, 16}, {0, 0, 15, 16, 14, 1, 30}, {8, 8, 30, 8, 8, 8, 6}, {0, 0, 17, 17, 17, 19, 13}, {0, 0, 17, 17, 17, 10, 4}, {0, 0, 17, 17, 21, 21, 10}, {0, 0, 17, 10, 4, 10, 17}, {0, 0, 17, 17, 15, 1, 14}, {0, 0, 31, 2, 4, 8, 31}};
    // .
    static const td_u8 dot[7] = {0, 0, 0, 0, 0, 12, 12};
    // %
    static const td_u8 percent[7] = {25, 26, 4, 8, 22, 19, 0};
    // :
    static const td_u8 colon[7] = {0, 0, 12, 12, 0, 12, 12};

    if (ch >= '0' && ch <= '9')
        return digits[ch - '0'];
    if (ch >= 'A' && ch <= 'Z')
        ch = (char)(ch - 'A' + 'a');
    if (ch >= 'a' && ch <= 'z')
        return letters[ch - 'a'];
    if (ch == '.')
        return dot;
    if (ch == '%')
        return percent;
    if (ch == ':')
        return colon;
    return NULL;
}

/** @brief 已打开的 HZK16 点阵字体文件，退出时关闭。 */
static FILE *g_hzk16_fp = NULL;

/*
 * @brief 加载 16 点阵汉字字体文件，供图像中文水印和检测标签绘制使用。
 * @param path 文件或目录路径；具体用途见函数说明。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_load_hzk16(const char *path)
{
    // 只打开一次 HZK16 字库，后续中文绘制通过 fseek/fread 定位对应区位码。
    if (g_hzk16_fp)
        return 0;
    g_hzk16_fp = fopen(path, "rb");
    if (!g_hzk16_fp)
    {
        fprintf(stderr, "[yolov8] Failed to open HZK16: %s\n", path);
        return -1;
    }
    return 0;
}

/**
 * @brief 根据 GB2312 区位码计算 HZK16 文件偏移，并读取一个 16x16 字模的 32 字节数据。
 * @param buf 输出缓冲区或结果指针；容量由对应长度参数提供。
 * @param qh GB2312 汉字区号或位号，用于定位 HZK16 点阵。
 * @param wh GB2312 汉字区号或位号，用于定位 HZK16 点阵。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int get_hzk16_bitmap(unsigned char *buf, unsigned char qh, unsigned char wh)
{
    // 根据 GB2312 区位码计算 HZK16 文件偏移，并读取一个 16x16 字模的 32 字节数据。
    if (!g_hzk16_fp)
        return -1;
    unsigned long offset = ((qh - 0xa1) * 94UL + (wh - 0xa1)) * 32UL;
    if (fseek(g_hzk16_fp, offset, SEEK_SET) != 0)
        return -1;
    return (fread(buf, 32, 1, g_hzk16_fp) == 1) ? 0 : -1;
}


/**
 * @brief 按 AVFrame 的实际像素格式写入一个 YUV 像素；UV 平面按 4:2:0 共享采样点更新。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param x 图像坐标，单位为像素。
 * @param y 图像坐标，单位为像素。
 * @param luma 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param u 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 */
static void yolov8_set_yuv_pixel(AVFrame *frame, int x, int y, td_u8 luma, td_u8 u, td_u8 v)
{
    // 按 AVFrame 的实际像素格式写入一个 YUV 像素；UV 平面按 4:2:0 共享采样点更新。
    if (!frame || x < 0 || y < 0 || x >= frame->width || y >= frame->height || !frame->data[0])
        return;
    frame->data[0][y * frame->linesize[0] + x] = luma;
    if (frame->format == AV_PIX_FMT_NV21 && frame->data[1])
    {
        td_u8 *vu = frame->data[1] + (y / 2) * frame->linesize[1] + (x & ~1);
        vu[0] = v;
        vu[1] = u;
    }
    else if (frame->format == AV_PIX_FMT_NV12 && frame->data[1])
    {
        td_u8 *uv = frame->data[1] + (y / 2) * frame->linesize[1] + (x & ~1);
        uv[0] = u;
        uv[1] = v;
    }
    else if (is_planar_420_format(frame->format) && frame->data[1] && frame->data[2])
    {
        frame->data[1][(y / 2) * frame->linesize[1] + x / 2] = u;
        frame->data[2][(y / 2) * frame->linesize[2] + x / 2] = v;
    }
}

// =================== 绘制矩形和文本到 YUV 帧 ====================
/**
 * @brief 将矩形区域裁剪到图像边界后逐像素填充，供文字笔画和背景标记使用。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param x1 图像坐标，单位为像素。
 * @param y1 图像坐标，单位为像素。
 * @param x2 图像坐标，单位为像素。
 * @param y2 图像坐标，单位为像素。
 * @param luma 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param u 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 */
static void yolov8_fill_yuv(AVFrame *frame, int x1, int y1, int x2, int y2,
                            td_u8 luma, td_u8 u, td_u8 v)
{
    // 将矩形区域裁剪到图像边界后逐像素填充，供文字笔画和背景标记使用。
    x1 = clamp_int(x1, 0, frame->width - 1);
    y1 = clamp_int(y1, 0, frame->height - 1);
    x2 = clamp_int(x2, 0, frame->width - 1);
    y2 = clamp_int(y2, 0, frame->height - 1);
    if (x1 > x2 || y1 > y2)
        return;
    // VPSS 映射是非缓存内存，逐像素重复写同一个 UV 会显著增加总线访问。
    // Y 按行填充，每个 2x2 色度块只写一次，保持原有像素结果不变。
    for (int y = y1; y <= y2; ++y)
        memset(frame->data[0] + y * frame->linesize[0] + x1, luma, x2 - x1 + 1);
    for (int y = y1 / 2; y <= y2 / 2; ++y)
    {
        if ((frame->format == AV_PIX_FMT_NV12 || frame->format == AV_PIX_FMT_NV21) && frame->data[1])
        {
            td_u8 *uv = frame->data[1] + y * frame->linesize[1];
            for (int x = x1 / 2; x <= x2 / 2; ++x)
            {
                uv[2 * x] = frame->format == AV_PIX_FMT_NV12 ? u : v;
                uv[2 * x + 1] = frame->format == AV_PIX_FMT_NV12 ? v : u;
            }
        }
        else if (is_planar_420_format(frame->format) && frame->data[1] && frame->data[2])
        {
            const int count = x2 / 2 - x1 / 2 + 1;
            memset(frame->data[1] + y * frame->linesize[1] + x1 / 2, u, count);
            memset(frame->data[2] + y * frame->linesize[2] + x1 / 2, v, count);
        }
    }
}

// =================== 绘制文本到 YUV 帧 ====================
/*
 * @brief 在 NV21/YUV 图像上绘制文本，支持中文点阵和 ASCII 字符缩放。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param x 图像坐标，单位为像素。
 * @param y 图像坐标，单位为像素。
 * @param text 待解析、匹配或记录的文本/原始字段。
 * @param text_luma 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param text_u 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param text_v 数值或 YUV 色彩分量，图像绘制通常使用 8 位取值。
 * @param chinese_scale 中文点阵缩放倍数。
 * @param ascii_scale ASCII 点阵缩放倍数。
 */
void yolov8_draw_text(AVFrame *frame, int x, int y, const char *text,
                             td_u8 text_luma, td_u8 text_u, td_u8 text_v,
                             int chinese_scale, int ascii_scale)
{
    // 先计算整段文本宽度并调整起点，再按 GB2312 双字节或 ASCII 单字节逐个绘制，避免文字超出画面。
    if (!frame || !text || !frame->data[0])
        return;
    chinese_scale = chinese_scale < 1 ? 1 : chinese_scale;
    ascii_scale = ascii_scale < 1 ? 1 : ascii_scale;
    int total_width = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p)
    {
        if (*p >= 0x81 && *p <= 0xFE && *(p + 1) >= 0x40 && *(p + 1) <= 0xFE)
        {
            total_width += 16 * chinese_scale;
            p += 2;
        }
        else if (*p >= 0x20 && *p < 0x7F)
        {
            total_width += 6 * ascii_scale;
            p++;
        }
        else
        {
            p++;
        }
    }
    if (x + total_width >= frame->width)
        x = frame->width - total_width - 1;
    x = clamp_int(x, 0, frame->width - 1);
    y = clamp_int(y, 0, frame->height - 16 * chinese_scale - 1);
    int cur_x = x;
    p = (const unsigned char *)text;
    while (*p)
    {
        if (*p >= 0x81 && *p <= 0xFE && *(p + 1) >= 0x40 && *(p + 1) <= 0xFE)
        {
            unsigned char hzk_buf[32];
            if (get_hzk16_bitmap(hzk_buf, *p, *(p + 1)) == 0)
            {
                for (int row = 0; row < 16; ++row)
                {
                    for (int col = 0; col < 16; ++col)
                    {
                        int byte_idx = col / 8;
                        int bit_idx = 7 - (col % 8);
                        int bit = (hzk_buf[row * 2 + byte_idx] >> bit_idx) & 0x1;
                        if (bit)
                        {
                            int px1 = cur_x + col * chinese_scale;
                            int py1 = y + row * chinese_scale;
                            int px2 = px1 + chinese_scale - 1;
                            int py2 = py1 + chinese_scale - 1;
                            yolov8_fill_yuv(frame, px1, py1, px2, py2, text_luma, text_u, text_v);
                        }
                    }
                }
            }
            cur_x += 16 * chinese_scale;
            p += 2;
        }
        else if (*p >= 0x20 && *p < 0x7F)
        {
            const td_u8 *glyph = yolov8_get_glyph((char)*p);
            if (glyph)
            {
                for (int row = 0; row < 7; ++row)
                {
                    for (int col = 0; col < 5; ++col)
                    {
                        if ((glyph[row] & (1U << (4 - col))) != 0)
                        {
                            int px1 = cur_x + col * ascii_scale;
                            int py1 = y + row * ascii_scale;
                            int px2 = px1 + ascii_scale - 1;
                            int py2 = py1 + ascii_scale - 1;
                            yolov8_fill_yuv(frame, px1, py1, px2, py2, text_luma, text_u, text_v);
                        }
                    }
                }
            }
            cur_x += 6 * ascii_scale;
            p++;
        }
        else
        {
            p++;
        }
    }
}

/**
 * @brief 在 YUV 帧上绘制固定颜色的矩形边框，用于标出检测目标位置。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param x1 图像坐标，单位为像素。
 * @param y1 图像坐标，单位为像素。
 * @param x2 图像坐标，单位为像素。
 * @param y2 图像坐标，单位为像素。
 * @param thickness ASCII/中文点阵缩放倍数或边框厚度，按像素绘制。
 */
static void draw_rect_on_frame_yuv(AVFrame *frame, int x1, int y1, int x2, int y2, int thickness)
{
    // 在 YUV 帧上绘制固定颜色的矩形边框，用于标出检测目标位置。
    int w = frame->width, h = frame->height;
    if (w <= 0 || h <= 0 || !frame->data[0] || frame->linesize[0] <= 0)
        return;
    x1 = clamp_int(x1, 0, w - 1);
    y1 = clamp_int(y1, 0, h - 1);
    x2 = clamp_int(x2, 0, w - 1);
    y2 = clamp_int(y2, 0, h - 1);
    if (x2 <= x1 || y2 <= y1)
        return;
    for (int line = 0; line < thickness; ++line)
    {
        int yt = y1 + line, yb = y2 - line;
        if (yt < h)
            for (int x = x1; x <= x2; ++x)
                yolov8_set_yuv_pixel(frame, x, yt, 82, 90, 240);
        if (yb >= 0)
            for (int x = x1; x <= x2; ++x)
                yolov8_set_yuv_pixel(frame, x, yb, 82, 90, 240);
    }
    for (int line = 0; line < thickness; ++line)
    {
        int xl = x1 + line, xr = x2 - line;
        if (xl < w)
            for (int y = y1; y <= y2; ++y)
                yolov8_set_yuv_pixel(frame, xl, y, 82, 90, 240);
        if (xr >= 0)
            for (int y = y1; y <= y2; ++y)
                yolov8_set_yuv_pixel(frame, xr, y, 82, 90, 240);
    }
}

// ================== 绘制缓存的检测矩形到 YUV 帧 ====================
/*
 * @brief 绘制缓存的 YOLO 检测框和类别标签。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void yolov8_draw_cached_rects(AVFrame *frame)
{
    // 在互斥锁保护下复制检测结果快照，解锁后再绘制，减少与推理线程争用共享状态的时间。
    ot_sample_svp_rect_info rect_info;
    YoloV8DetectionMeta detection_meta[OT_SVP_RECT_NUM];
    if (!frame)
        return;
    pthread_mutex_lock(&g_yolov8_rect_mutex);
    rect_info = g_yolov8_ctx.rect_info;
    memcpy(detection_meta, g_yolov8_ctx.detection_meta, sizeof(detection_meta));
    pthread_mutex_unlock(&g_yolov8_rect_mutex);
    for (td_u16 i = 0; i < rect_info.num; ++i)
    {
        int x1 = rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_LEFT_TOP].x;
        int y1 = rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_LEFT_TOP].y;
        int x2 = rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_RIGHT_BOTTOM].x;
        int y2 = rect_info.rect[i].point[SAMPLE_SVP_NPU_RECT_RIGHT_BOTTOM].y;
        const td_u16 class_id = detection_meta[i].class_id;
        const char *label = (class_id < g_coco_labels_count) ? (const char *)g_coco_labels_gb2312[class_id] : "object";
        char display_text[64];
        if (detection_meta[i].score_valid)
        {
            (void)snprintf(display_text, sizeof(display_text), "%s %.2f", label, detection_meta[i].score);
        }
        else
        {
            (void)snprintf(display_text, sizeof(display_text), "%s", label);
        }
        draw_rect_on_frame_yuv(frame, x1, y1, x2, y2, 2);
        yolov8_draw_text(frame, x1, y1 >= 18 ? y1 - 18 : y1, display_text);
    }
}

/**
 * @brief 从 ACL 输出 dataset 中读取每个检测框对应的类别和置信度。
 * @param rect_info 检测矩形集合，坐标与 NPU 后处理输出相对应。
 * @param detection_meta 输出与检测矩形逐项对应的类别、置信度元数据。
 */
static void yolov8_read_detection_meta(const ot_sample_svp_rect_info *rect_info,
                                       YoloV8DetectionMeta detection_meta[OT_SVP_RECT_NUM])
{
    // 从 ACL 输出 dataset 中读取每个检测框对应的类别和置信度。
    // output0 保存类别数量，ROI 输出可能额外包含 score/class 两个 plane，因此需要根据 stride 判断布局。
    sample_svp_npu_model_info *model_info = sample_common_svp_npu_get_model_info(g_yolov8_ctx.model_idx);
    svp_acl_mdl_io_dims num_dims;
    svp_acl_data_buffer *num_buffer, *roi_buffer;
    td_float *class_counts, *scores = NULL, *class_ids = NULL;
    size_t num_idx, roi_idx, roi_stride, roi_size;
    td_u32 rect_index = 0, roi_offset = 0;
    td_u32 start_class = g_yolov8_ctx.detection_info.has_background == TD_TRUE ? 1U : 0U;
    td_bool log_samples = g_yolov8_ctx.output_layout_logged == 0 ? TD_TRUE : TD_FALSE;
    memset(detection_meta, 0, sizeof(YoloV8DetectionMeta) * OT_SVP_RECT_NUM);
    if (!model_info || !model_info->model_desc ||
        svp_acl_mdl_get_output_index_by_name(model_info->model_desc,
                                             g_yolov8_ctx.detection_info.num_name, &num_idx) != SVP_ACL_SUCCESS ||
        svp_acl_mdl_get_output_index_by_name(model_info->model_desc,
                                             g_yolov8_ctx.detection_info.roi_name, &roi_idx) != SVP_ACL_SUCCESS ||
        svp_acl_mdl_get_output_dims(model_info->model_desc, num_idx, &num_dims) != SVP_ACL_SUCCESS ||
        num_dims.dim_count == 0)
    {
        return;
    }
    num_buffer = svp_acl_mdl_get_dataset_buffer(g_yolov8_ctx.task.output_dataset, num_idx);
    roi_buffer = svp_acl_mdl_get_dataset_buffer(g_yolov8_ctx.task.output_dataset, roi_idx);
    if (!num_buffer || !roi_buffer)
        return;
    class_counts = (td_float *)svp_acl_get_data_buffer_addr(num_buffer);
    roi_stride = svp_acl_get_data_buffer_stride(roi_buffer);
    roi_size = svp_acl_get_data_buffer_size(roi_buffer);
    if (!class_counts || roi_stride == 0)
        return;
    if (roi_size >= roi_stride * 5U)
    {
        scores = (td_float *)((td_u8 *)svp_acl_get_data_buffer_addr(roi_buffer) + roi_stride * 4U);
    }
    if (roi_size >= roi_stride * 6U)
    {
        class_ids = (td_float *)((td_u8 *)svp_acl_get_data_buffer_addr(roi_buffer) + roi_stride * 5U);
    }
    if (!g_yolov8_ctx.output_layout_logged)
    {
        fprintf(stderr, "[yolov8] roi output size=%zu stride=%zu score_plane=%s class_plane=%s\n",
                roi_size, roi_stride, scores ? "yes" : "no", class_ids ? "yes" : "no");
    }
    if (start_class != 0)
        roi_offset = (td_u32)class_counts[0];
    const td_u32 class_count = (td_u32)num_dims.dims[num_dims.dim_count - 1];
    for (td_u32 class_id = start_class; class_id < class_count && rect_index < rect_info->num; ++class_id)
    {
        td_u32 count = (td_u32)class_counts[class_id];
        for (td_u32 index = 0; index < count && rect_index < rect_info->num; ++index)
        {
            td_u32 detected_class = class_id - start_class;
            if (class_ids)
            {
                td_float raw_class = class_ids[roi_offset + index];
                if (raw_class >= 0.0f && raw_class < (td_float)(sizeof(g_coco_labels) / sizeof(g_coco_labels[0])))
                {
                    detected_class = (td_u32)(raw_class + 0.5f);
                }
            }
            detection_meta[rect_index].class_id = (td_u16)detected_class;
            if (scores)
            {
                td_float score = scores[roi_offset + index];
                if (score >= 0.0f && score <= 1.0f)
                {
                    detection_meta[rect_index].score = score;
                    detection_meta[rect_index].score_valid = TD_TRUE;
                }
            }
            if (log_samples == TD_TRUE && rect_index < 5)
            {
                fprintf(stderr, "[yolov8] detection[%u] class=%u score=%.3f\n", rect_index,
                        detection_meta[rect_index].class_id,
                        detection_meta[rect_index].score_valid ? detection_meta[rect_index].score : -1.0f);
            }
            ++rect_index;
        }
        roi_offset += count;
    }
    g_yolov8_ctx.output_layout_logged = 1;
}

// ================== 后处理检测结果并绘制到 YUV 帧 ====================
/*
 * @brief 对输入帧执行推理后处理，并绘制检测结果及业务叠加信息。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 */
void yolov8_postprocess_and_draw(AVFrame *frame)
{
    // 将模型输出的 ROI 坐标映射回原始视频分辨率，缓存类别/置信度后绘制检测框和标签。
    td_s32 ret;
    ot_video_frame_info proc_frame, show_frame;
    ot_sample_svp_rect_info rect_info;
    YoloV8DetectionMeta detection_meta[OT_SVP_RECT_NUM];
    ot_size input_res = {0};
    if (!g_yolov8_ctx.postproc_ready || !frame)
        return;
    memset(&proc_frame, 0, sizeof(proc_frame));
    memset(&show_frame, 0, sizeof(show_frame));
    memset(&rect_info, 0, sizeof(rect_info));
    if (sample_common_svp_npu_get_input_resolution(g_yolov8_ctx.model_idx, 0, &input_res) != TD_SUCCESS ||
        input_res.width == 0 || input_res.height == 0)
    {
        input_res.width = (td_u32)frame->width;
        input_res.height = (td_u32)frame->height;
    }
    proc_frame.video_frame.width = input_res.width;
    proc_frame.video_frame.height = input_res.height;
    proc_frame.video_frame.stride[0] = input_res.width;
    show_frame.video_frame.width = (td_u32)frame->width;
    show_frame.video_frame.height = (td_u32)frame->height;
    show_frame.video_frame.stride[0] = (td_u32)(frame->linesize[0] > 0 ? frame->linesize[0] : frame->width);
    ret = sample_common_svp_npu_roi_to_rect(&g_yolov8_ctx.task,
                                            &g_yolov8_ctx.detection_info, &proc_frame, &show_frame, &rect_info);
    if (ret != TD_SUCCESS)
        return;
    yolov8_read_detection_meta(&rect_info, detection_meta);
    pthread_mutex_lock(&g_yolov8_rect_mutex);
    g_yolov8_ctx.rect_info = rect_info;
    memcpy(g_yolov8_ctx.detection_meta, detection_meta, sizeof(detection_meta));
    ++g_yolov8_ctx.detection_generation;
    pthread_mutex_unlock(&g_yolov8_rect_mutex);
    g_yolov8_ctx.total_boxes += rect_info.num;
    yolov8_draw_cached_rects(frame);
}

// ================== 清理 ACL 资源 ====================
/**
 * @brief 按创建顺序的逆序释放工作缓冲、任务、输入输出、模型和 ACL 设备资源。
 */
static void yolov8_cleanup_acl(void)
{
    // 按创建顺序的逆序释放工作缓冲、任务、输入输出、模型和 ACL 设备资源。
    // 每个状态位都单独判断，使初始化失败发生在任意阶段时都能安全回滚。
    if (g_yolov8_ctx.task_inited)
    {
        sample_common_svp_npu_destroy_work_buf(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_task_buf(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_input(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_output(&g_yolov8_ctx.task);
        memset(&g_yolov8_ctx.task, 0, sizeof(g_yolov8_ctx.task));
        g_yolov8_ctx.task_inited = 0;
    }
    if (g_yolov8_ctx.model_loaded)
    {
        sample_common_svp_npu_unload_model(g_yolov8_ctx.model_idx);
        g_yolov8_ctx.model_loaded = 0;
    }
    if (g_yolov8_ctx.acl_inited)
    {
        sample_common_svp_npu_acl_deinit(0);
        g_yolov8_ctx.acl_inited = 0;
    }
}

// ================== 将 AVFrame 数据拷贝到 YOLOv8 输入缓冲区 ====================
/**
 * @brief 将输入帧缩放采样到模型输入尺寸，并统一整理为模型需要的 YUV 半平面布局。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param dst 目标数据缓冲区，由调用者分配。
 * @param dst_stride 目标图像每行跨度，单位为字节。
 * @param dst_size 目标缓冲区容量，单位为字节。
 * @param dst_width 图像尺寸，单位为像素。
 * @param dst_height 图像尺寸，单位为像素。
 */
static void yolov8_copy_frame_to_input(const AVFrame *frame, td_u8 *dst, td_u32 dst_stride,
                                       td_u32 dst_size, td_u32 dst_width, td_u32 dst_height)
{
    // 将输入帧缩放采样到模型输入尺寸，并统一整理为模型需要的 YUV 半平面布局。
    // 这里采用近邻采样，避免在实时推理路径中引入额外的浮点插值开销。
    td_u32 y_h = dst_height, uv_h = dst_height / 2;
    td_u32 dst_y_size = dst_stride * y_h;
    memset(dst, 0, dst_size);
    for (td_u32 y = 0; y < y_h; ++y)
    {
        td_u32 src_y = (td_u32)((uint64_t)y * (td_u32)frame->height / dst_height);
        td_u8 *dst_line = dst + y * dst_stride;
        const td_u8 *src_line = frame->data[0] + src_y * frame->linesize[0];
        for (td_u32 x = 0; x < dst_width; ++x)
        {
            td_u32 src_x = (td_u32)((uint64_t)x * (td_u32)frame->width / dst_width);
            dst_line[x] = src_line[src_x];
        }
    }
    if ((size_t)dst_y_size >= dst_size)
        return;
    td_u8 *dst_uv = dst + dst_y_size;
    if (frame->format == AV_PIX_FMT_NV12)
    {
        for (td_u32 y = 0; y < uv_h; ++y)
        {
            td_u32 src_y = (td_u32)((uint64_t)y * ((td_u32)frame->height / 2) / uv_h);
            td_u8 *dst_line = dst_uv + y * dst_stride;
            const td_u8 *src_line = frame->data[1] + src_y * frame->linesize[1];
            for (td_u32 x = 0; x < dst_width; x += 2)
            {
                td_u32 src_x = ((td_u32)((uint64_t)x * (td_u32)frame->width / dst_width)) & ~1U;
                dst_line[x] = src_line[src_x];
                dst_line[x + 1] = src_line[src_x + 1];
            }
        }
    }
    else if (frame->format == AV_PIX_FMT_NV21)
    {
        for (td_u32 y = 0; y < uv_h; ++y)
        {
            td_u32 src_y = (td_u32)((uint64_t)y * ((td_u32)frame->height / 2) / uv_h);
            td_u8 *dst_line = dst_uv + y * dst_stride;
            const td_u8 *src_line = frame->data[1] + src_y * frame->linesize[1];
            for (td_u32 x = 0; x < dst_width; x += 2)
            {
                td_u32 src_x = ((td_u32)((uint64_t)x * (td_u32)frame->width / dst_width)) & ~1U;
                dst_line[x] = src_line[src_x + 1];
                dst_line[x + 1] = src_line[src_x];
            }
        }
    }
    else if (frame->format == AV_PIX_FMT_YUV420P)
    {
        td_u32 uv_w = dst_width / 2;
        for (td_u32 y = 0; y < uv_h; ++y)
        {
            td_u32 src_y = (td_u32)((uint64_t)y * ((td_u32)frame->height / 2) / uv_h);
            td_u8 *dst_line = dst_uv + y * dst_stride;
            const td_u8 *u = frame->data[1] + src_y * frame->linesize[1];
            const td_u8 *v = frame->data[2] + src_y * frame->linesize[2];
            for (td_u32 x = 0; x < uv_w; ++x)
            {
                td_u32 src_x = (td_u32)((uint64_t)x * ((td_u32)frame->width / 2) / uv_w);
                dst_line[2 * x] = u[src_x];
                dst_line[2 * x + 1] = v[src_x];
            }
        }
    }
}

// ================== 执行 YOLOv8 推理 ====================
/*
 * @brief 执行一次真实的 YOLO 推理，输入为当前视频帧。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
td_s32 yolov8_run_inference_real(const AVFrame *frame)
{
    // 获取 ACL 输入 buffer，完成 AVFrame 到模型输入的格式转换，然后提交一次离线模型推理任务。
    td_s32 ret;
    td_u32 size = 0, stride = 0;
    ot_size input_res = {0};
    td_u32 dst_w, dst_h;
    // ---------- 获取模型输入缓冲区信息 ----------
    ret = sample_common_svp_npu_get_input_data_buffer_info(&g_yolov8_ctx.task, 0,
                                                           &g_yolov8_ctx.input_addr, &size, &stride);
    if (ret != TD_SUCCESS || g_yolov8_ctx.input_addr == TD_NULL || size == 0 || stride == 0)
    {
        return TD_FAILURE;
    }
    g_yolov8_ctx.input_size = size;
    g_yolov8_ctx.input_stride = stride;
    // ACL 返回的 stride/size 是设备输入缓冲区的真实布局，拷贝时必须以它们为准，不能直接假设 width*height。
    // --------- 获取模型输入分辨率 ----------
    if (sample_common_svp_npu_get_input_resolution(g_yolov8_ctx.model_idx, 0, &input_res) != TD_SUCCESS ||
        input_res.width == 0 || input_res.height == 0)
    {
        dst_w = (td_u32)frame->width;
        dst_h = (td_u32)frame->height;
    }
    else
    {
        dst_w = input_res.width;
        dst_h = input_res.height;
    }
    // --------- 将 AVFrame 数据拷贝到 YOLOv8 输入缓冲区 ----------
    yolov8_copy_frame_to_input(frame, g_yolov8_ctx.input_addr, g_yolov8_ctx.input_stride,
                               g_yolov8_ctx.input_size, dst_w, dst_h);
    // 模型执行 API 会读取已填充的 task input，并把结果写入 task.output_dataset，供后处理阶段解析。
    ret = sample_common_svp_npu_model_execute(&g_yolov8_ctx.task);
    return ret;
}

/**
 * @brief 初始化 YOLOv8 推理引擎（ACL 模式）
 *
 * 此函数完成以下步骤：
 * 1. 初始化 AscendCL 设备
 * 2. 加载离线模型文件（固定路径：./data/model/yolov8.om）
 * 3. 创建模型输入/输出/任务/工作缓冲区
 * 4. 设置检测参数（阈值、类别数等）
 * 5. 启用推理功能
 *
 * 若任何步骤失败，则清理已分配资源并禁用推理。
 *
 * @return 0 成功，-1 失败
 */
/*
 * @brief 初始化 YOLO 模型、ACL 资源和后处理状态。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_infer_init(void)
{
    // 初始化 ACL、加载 OM 模型、创建输入输出任务缓冲，并配置检测阈值和输出节点名称。
    // ---------- 固定模型路径（不可通过环境变量覆盖） ----------
    const char *model_path = "./data/model/yolov8.om";
    td_s32 ret;

    // ---------- 初始化 YOLOv8 上下文结构 ----------
    g_yolov8_ctx.model_idx = 0; // 模型索引（仅单模型）
    memset(&g_yolov8_ctx.task, 0, sizeof(g_yolov8_ctx.task));
    memset(&g_yolov8_ctx.detection_info, 0, sizeof(g_yolov8_ctx.detection_info));
    memset(&g_yolov8_ctx.yolo_threshold, 0, sizeof(g_yolov8_ctx.yolo_threshold));
    memset(&g_yolov8_ctx.rect_info, 0, sizeof(g_yolov8_ctx.rect_info));           // 存放检测框结果
    memset(&g_yolov8_ctx.detection_meta, 0, sizeof(g_yolov8_ctx.detection_meta)); // 类别/置信度元数据
    g_yolov8_ctx.output_layout_logged = 0;                                        // 输出布局日志标志（仅打印一次）

    // ---------- 初始化 AscendCL 设备 ----------
    // 参数 "" 表示使用默认配置，0 为设备 ID
    ret = sample_common_svp_npu_acl_init("", 0);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] sample_common_svp_npu_acl_init failed, inference disabled\n");
        goto fail;
    }
    g_yolov8_ctx.acl_inited = 1; // 标记 ACL 已初始化

    // ---------- 加载离线模型文件 ----------
    // 第三个参数 TD_FALSE 表示不从文件系统缓存加载
    ret = sample_common_svp_npu_load_model(model_path, g_yolov8_ctx.model_idx, TD_FALSE);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] load model failed: %s\n", model_path);
        goto fail;
    }
    g_yolov8_ctx.model_loaded = 1; // 标记模型已加载

    // ---------- 配置模型任务参数 ----------
    g_yolov8_ctx.task.cfg.max_batch_num = 1;     // 单 batch
    g_yolov8_ctx.task.cfg.dynamic_batch_num = 1; // 动态 batch 设为 1
    g_yolov8_ctx.task.cfg.total_t = 0;           // 总帧数（内部使用）
    g_yolov8_ctx.task.cfg.is_cached = TD_TRUE;   // 启用缓存以加速
    g_yolov8_ctx.task.cfg.model_idx = g_yolov8_ctx.model_idx;

    // ---------- 创建输入缓冲区（用于存放待推理图像） ----------
    ret = sample_common_svp_npu_create_input(&g_yolov8_ctx.task);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] create input failed\n");
        goto fail;
    }

    // ---------- 创建输出缓冲区（用于存放推理结果） ----------
    ret = sample_common_svp_npu_create_output(&g_yolov8_ctx.task);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] create output failed\n");
        sample_common_svp_npu_destroy_input(&g_yolov8_ctx.task); // 清理已创建输入
        goto fail;
    }

    // ---------- 创建任务管理缓冲区（用于管理推理任务） ----------
    ret = sample_common_svp_npu_create_task_buf(&g_yolov8_ctx.task);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] create task buf failed\n");
        sample_common_svp_npu_destroy_input(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_output(&g_yolov8_ctx.task);
        goto fail;
    }

    // ---------- 创建工作缓冲区（用于中间计算） ----------
    ret = sample_common_svp_npu_create_work_buf(&g_yolov8_ctx.task);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] create work buf failed\n");
        sample_common_svp_npu_destroy_task_buf(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_input(&g_yolov8_ctx.task);
        sample_common_svp_npu_destroy_output(&g_yolov8_ctx.task);
        goto fail;
    }
    g_yolov8_ctx.task_inited = 1; // 标记任务已初始化

    // ---------- 设置后处理检测信息 ----------
    g_yolov8_ctx.detection_info.num_name = (td_char *)"output0";  // 输出节点名称（数量）
    g_yolov8_ctx.detection_info.roi_name = (td_char *)"output0_"; // 输出节点名称（ROI）
    g_yolov8_ctx.detection_info.has_background = TD_FALSE;        // 无背景类别
    g_yolov8_ctx.detection_info.roi_offset = 0;                   // ROI 偏移量

    // ---------- 设置置信度阈值和 NMS 参数 ----------
    g_yolov8_ctx.yolo_threshold.nms_threshold = 0.45f;         // NMS 交并比阈值
    g_yolov8_ctx.yolo_threshold.score_threshold = 0.5f;      // 置信度阈值（低于此值被过滤）
    g_yolov8_ctx.yolo_threshold.min_height = 1.0f;            // 最小检测框高度（像素）
    g_yolov8_ctx.yolo_threshold.min_width = 1.0f;             // 最小检测框宽度（像素）
    g_yolov8_ctx.yolo_threshold.name = (td_char *)"rpn_data"; // 阈值名称（内部使用）

    // ---------- 将阈值应用到任务中 ----------
    ret = sample_common_svp_npu_set_threshold(&g_yolov8_ctx.yolo_threshold, 1, &g_yolov8_ctx.task);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] set threshold failed, postprocess disabled\n");
        g_yolov8_ctx.postproc_ready = 0; // 后处理不可用（但仍可推理，只是不绘制）
    }
    else
    {
        g_yolov8_ctx.postproc_ready = 1; // 后处理就绪
    }

    // ---------- 重置统计信息 ----------
    g_yolov8_ctx.total_frames = 0;
    g_yolov8_ctx.total_ms = 0;
    g_yolov8_ctx.total_boxes = 0;

    // ---------- 启用推理 ----------
    g_yolov8_ctx.enabled = 1;
    fprintf(stderr, "[yolov8] ACL inference enabled, model=%s\n", model_path);
    return 0;

fail:
    // 任何步骤失败时，清理所有已分配资源并禁用推理
    yolov8_cleanup_acl();
    g_yolov8_ctx.enabled = 0;
    return -1;
}

/*
 * @brief 释放 YOLO 模型、ACL 任务和推理输入输出资源。
 */
void yolov8_infer_deinit(void)
{
    // 输出性能统计并释放 YOLO/ACL 资源；重复调用时保持幂等。
    if (!g_yolov8_ctx.enabled)
        return;
    yolov8_show_perf_stats();
    yolov8_cleanup_acl();
    g_yolov8_ctx.enabled = 0;
}
