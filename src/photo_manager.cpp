/**
 * @file photo_manager.cpp
 * @brief JPEG 抓拍、照片队列、PPM 转换及本地文件数量管理。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "photo_manager.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#include <chrono>
#include <string>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * @brief 照片队列需要线程同步，避免上传线程和捕获线程同时操作共享容器。
 */
PhotoManager::PhotoManager() : m_max_local_count(100), m_initialized(false)
{
    // 照片队列需要线程同步，避免上传线程和捕获线程同时操作共享容器。
    pthread_mutex_init(&m_mutex, NULL);
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
PhotoManager::~PhotoManager()
{
    // 释放互斥锁和尚未处理完的照片缓存，避免内存泄漏。
    pthread_mutex_destroy(&m_mutex);
    for (auto &item : m_queue)
    {
        if (item.data)
            free(item.data);
    }
    m_queue.clear();
}

/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
PhotoManager &PhotoManager::instance()
{
    // 单例模式，保证所有模块共享同一张照片缓存与上传队列。
    static PhotoManager mgr;
    return mgr;
}

// 将 AVFrame 转成 JPEG 二进制数据，供上传/推送/缓存使用。
/*
 * @brief 将 AVFrame 编码为 JPEG 数据
 * @return 0 表示编码成功；-1 表示参数、分配、转换或编码失败。
 * @note 输出使用 malloc；调用者负责 free(*out_data)。临时 FFmpeg 对象在本函数内回收。
 */
int PhotoManager::encode_frame_to_jpeg(AVFrame *frame, uint8_t **out_data, size_t *out_size)
{
    if (!frame || !out_data || !out_size)
        return -1;

    // 通过 FFmpeg MJPEG 编码器生成 JPEG，适合保存到本地或上传到云端。
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec)
        return -1;

    // 分配编码器上下文，并按当前帧尺寸、像素格式设置输出参数。
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return -1;

    ctx->width = frame->width;
    ctx->height = frame->height;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P; // 标准 YUV420P
    ctx->time_base = (AVRational){1, 25};
    ctx->flags |= AV_CODEC_FLAG_QSCALE;
    ctx->global_quality = 85 * FF_QP2LAMBDA; // 质量 85

    // 允许非全范围 YUV（消除警告），兼容一些外部采集帧格式。
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "strict", "unofficial", 0);
    if (avcodec_open2(ctx, codec, &opts) < 0)
    {
        av_dict_free(&opts);
        avcodec_free_context(&ctx);
        return -1;
    }
    av_dict_free(&opts);

    // 统一转换为 YUV420P，确保编码器输入格式稳定，兼容不同来源的 AVFrame。
    AVFrame *tmp = av_frame_alloc();
    if (!tmp)
    {
        avcodec_free_context(&ctx);
        return -1;
    }
    tmp->format = AV_PIX_FMT_YUV420P;
    tmp->width = frame->width;
    tmp->height = frame->height;
    if (av_frame_get_buffer(tmp, 32) < 0)
    {
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }

    // 使用软件缩放器把输入图像转换成 MJPEG 编码器要求的 YUV420P。
    struct SwsContext *sws = sws_getContext(
        frame->width, frame->height, (AVPixelFormat)frame->format,
        frame->width, frame->height, AV_PIX_FMT_YUV420P,
        SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws)
    {
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }
    sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
              tmp->data, tmp->linesize);
    sws_freeContext(sws);

    // 不再显式设置 color_range，由 strict unofficial 处理

    AVPacket *pkt = av_packet_alloc();
    if (!pkt)
    {
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }

    int ret = avcodec_send_frame(ctx, tmp);
    if (ret < 0)
    {
        av_packet_free(&pkt);
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }
    ret = avcodec_receive_packet(ctx, pkt);
    if (ret < 0)
    {
        av_packet_free(&pkt);
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }

    *out_data = (uint8_t *)malloc(pkt->size);
    if (!*out_data)
    {
        av_packet_free(&pkt);
        av_frame_free(&tmp);
        avcodec_free_context(&ctx);
        return -1;
    }
    memcpy(*out_data, pkt->data, pkt->size);
    *out_size = pkt->size;

    av_packet_free(&pkt);
    av_frame_free(&tmp);
    avcodec_free_context(&ctx);
    return 0;
}

// 把 JPEG 二进制数据写入本地目录，文件名按时间生成，便于检索和回放。
/*
 * @brief 保存 JPEG 数据到本地文件，返回文件路径
 * @return 实际构造的 JPEG 文件路径；存储路径未设置或打开文件失败时为空串。
 * @note 当前实现不校验 fwrite/fclose 的返回值；非空路径不能保证文件已完整持久化。
 */
std::string PhotoManager::save_to_file(const uint8_t *data, size_t size)
{
    if (m_storage_dir.empty())
        return "";
    struct stat st;
    if (stat(m_storage_dir.c_str(), &st) != 0)
    {
        // 目录不存在则尝试创建，确保照片能落盘。
        mkdir(m_storage_dir.c_str(), 0755);
    }
    // 文件名设置为日期时分秒，便于按时间顺序排序与查找。
    char filename[256];
    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);

    struct tm tm_buf;
    localtime_r(&now_c, &tm_buf); // 线程安全

    char time_str[20];
    strftime(time_str, sizeof(time_str), "%Y%m%d_%H%M%S", &tm_buf);

    snprintf(filename, sizeof(filename), "%s/photo_%s.jpg", m_storage_dir.c_str(), time_str);
    FILE *f = fopen(filename, "wb");
    if (!f)
        return "";
    fwrite(data, 1, size, f);
    fclose(f);
    return std::string(filename);
}

// 维持本地照片数量上限，避免存储空间被持续占满。
/*
 * @brief 删除本地文件以保持数量不超过 m_max_local_count
 */
void PhotoManager::enforce_local_limit()
{
    // 只收集普通 JPEG 文件并按文件名排序；
    // 超过数量上限时删除排序最前的文件，内存照片队列不受本次清理影响。
    if (m_storage_dir.empty())
        return;
    DIR *dir = opendir(m_storage_dir.c_str());
    if (!dir)
        return;
    std::vector<std::string> files;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
    {
        if (entry->d_type == DT_REG)
        {
            std::string name = entry->d_name;
            if (name.find(".jpg") != std::string::npos)
            {
                files.push_back(name);
            }
        }
    }
    closedir(dir);
    if (files.size() <= (size_t)m_max_local_count)
        return;
    std::sort(files.begin(), files.end());
    size_t to_delete = files.size() - m_max_local_count;
    for (size_t i = 0; i < to_delete; ++i)
    {
        std::string path = m_storage_dir + "/" + files[i];
        unlink(path.c_str());
    }
}

// 对当前帧抓拍照片，并将生成的 JPEG 放入内存队列；可同步保存本地文件。
/*
 * @brief 从 AVFrame 拍照，存入内存队列，可选保存本地文件
 * @return 0 表示成功生成并入队；-1 表示抓拍失败。
 */
int PhotoManager::capture(AVFrame *frame, bool save_local)
{
    PhotoItem item;
    if (capture_item(frame, item, save_local) != 0)
        return -1;

    pthread_mutex_lock(&m_mutex);
    m_queue.push_back(item);
    // 控制内存队列大小，最多保留 30 张，避免长时间运行占用过多内存。
    if (m_queue.size() > 30)
    {
        PhotoItem &old = m_queue.front();
        if (old.data)
            free(old.data);
        m_queue.pop_front();
    }
    pthread_mutex_unlock(&m_mutex);
    return 0;
}

// 生成一张独立照片对象，返回数据指针和元信息，供上传线程消费。
/*
 * @brief 从当前帧生成一张独立照片，由调用方负责 free(item.data)。
 * @return 0 表示成功生成独立照片记录；-1 表示失败。
 * @note 成功后 item.data 归调用者所有，必须 free；不进入内部队列。
 */
int PhotoManager::capture_item(AVFrame *frame, PhotoItem &item, bool save_local)
{
    if (!frame)
        return -1;
    item = PhotoItem();
    uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;
    if (encode_frame_to_jpeg(frame, &jpeg_data, &jpeg_size) != 0)
    {
        return -1;
    }

    // 记录 JPEG 内容、大小、时间戳和是否已上传，方便外部上传逻辑处理。
    item.data = jpeg_data;
    item.size = jpeg_size;
    item.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    item.uploaded = false;
    item.local_path = "";

    if (save_local)
    {
        std::string path = save_to_file(jpeg_data, jpeg_size);
        if (!path.empty())
        {
            item.local_path = path;
            enforce_local_limit();
        }
    }

    return 0;
}

// 将当前帧保存成 PPM/P6 图像，通常供雷视 SDK 或其他外部组件直接读取。
/*
 * @brief 将当前帧转换为二进制 PPM(P6)，用于雷视 SDK 图像输入。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool PhotoManager::save_frame_to_ppm(AVFrame *frame, const std::string &file_name,
                                     std::string *output_path)
{
    if (!frame || file_name.empty() || file_name.find('/') != std::string::npos ||
        m_storage_dir.empty())
    {
        return false;
    }

    // PPM 需要 RGB24 格式，因此先创建临时 RGB 帧并做格式转换。
    AVFrame *rgb = av_frame_alloc();
    if (!rgb)
        return false;
    rgb->format = AV_PIX_FMT_RGB24;
    rgb->width = frame->width;
    rgb->height = frame->height;
    if (av_frame_get_buffer(rgb, 32) < 0)
    {
        av_frame_free(&rgb);
        return false;
    }

    struct SwsContext *sws = sws_getContext(
        frame->width, frame->height, (AVPixelFormat)frame->format,
        frame->width, frame->height, AV_PIX_FMT_RGB24,
        SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws)
    {
        av_frame_free(&rgb);
        return false;
    }
    const int scaled = sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
                                 rgb->data, rgb->linesize);
    sws_freeContext(sws);
    if (scaled != frame->height)
    {
        av_frame_free(&rgb);
        return false;
    }

    // 先写入临时文件，完成 fsync 后再 rename，确保写入原子性，避免半写文件。
    const std::string final_path = m_storage_dir + "/" + file_name;
    const std::string temporary_path = final_path + ".tmp." + std::to_string((long long)getpid());
    FILE *file = fopen(temporary_path.c_str(), "wb");
    bool ok = file != NULL;
    if (ok && fprintf(file, "P6\n%d %d\n255\n", frame->width, frame->height) < 0)
        ok = false;
    for (int y = 0; ok && y < frame->height; ++y)
    {
        if (fwrite(rgb->data[0] + y * rgb->linesize[0], 1,
                   (size_t)frame->width * 3U, file) != (size_t)frame->width * 3U)
        {
            ok = false;
        }
    }
    if (file)
    {
        if (ok && fflush(file) != 0)
            ok = false;
        if (ok && fsync(fileno(file)) != 0)
            ok = false;
        if (fclose(file) != 0)
            ok = false;
    }
    if (ok && rename(temporary_path.c_str(), final_path.c_str()) != 0)
        ok = false;
    if (!ok)
        unlink(temporary_path.c_str());
    av_frame_free(&rgb);

    if (ok && output_path)
        *output_path = final_path;
    return ok;
}

// 弹出并删除最早的一张照片，供上传线程消费。
/*
 * @brief 获取并移除最早的一张照片（供上传模块使用）
 * @return 取出并移除队首照片时返回 true；队列为空时返回 false。
 * @note 成功后 JPEG 所有权从队列转交调用者，使用完需 free(item.data)。
 */
bool PhotoManager::pop_photo(PhotoItem &item)
{
    pthread_mutex_lock(&m_mutex);
    if (m_queue.empty())
    {
        pthread_mutex_unlock(&m_mutex);
        return false;
    }
    item = m_queue.front();
    m_queue.pop_front();
    pthread_mutex_unlock(&m_mutex);
    return true;
}

// 仅查看最早的一张照片，不从队列中移除，适合轮询状态检查。
/*
 * @brief 查看最早照片（不移除）
 * @return 队列非空时返回 true 并浅拷贝队首记录；否则返回 false。
 * @note 返回浅拷贝，不转移 JPEG 所有权；队列移除/清空后该指针可能失效，不得自行 free。
 */
bool PhotoManager::peek_photo(PhotoItem &item)
{
    pthread_mutex_lock(&m_mutex);
    if (m_queue.empty())
    {
        pthread_mutex_unlock(&m_mutex);
        return false;
    }
    item = m_queue.front();
    pthread_mutex_unlock(&m_mutex);
    return true;
}

// 返回当前缓存照片数量，供外部观察队列状态。
/*
 * @brief 获取内存队列大小（非 const）
 * @return 当前内存照片队列的元素数量。
 */
size_t PhotoManager::queue_size()
{
    pthread_mutex_lock(&m_mutex);
    size_t sz = m_queue.size();
    pthread_mutex_unlock(&m_mutex);
    return sz;
}

// 清空缓存队列，通常用于重置状态或异常恢复。
/*
 * @brief 清空内存队列（不删除本地文件）
 */
void PhotoManager::clear_queue()
{
    pthread_mutex_lock(&m_mutex);
    for (auto &item : m_queue)
    {
        if (item.data)
            free(item.data);
    }
    m_queue.clear();
    pthread_mutex_unlock(&m_mutex);
}

// 配置照片存储目录和本地保留上限，初始化目录树后即可写入图片文件。
/*
 * @brief 设置本地存储路径和最大数量
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool PhotoManager::set_storage_path(const std::string &path, int max_count)
{
    m_storage_dir = path;
    m_max_local_count = max_count;
    if (!mkdir_recursive(m_storage_dir))
    {
        fprintf(stderr, "[PhotoManager] Failed to create storage directory: %s\n", m_storage_dir.c_str());
        return false;
    }
    fprintf(stderr, "[PhotoManager] Storage directory ready: %s\n", m_storage_dir.c_str());
    // 可选清理旧照片（如果实现了）
    // clean_old_photos();
    return true;
}

// 递归创建多级目录，避免上层目录不存在导致保存失败。
/*
 * @brief 递归创建目录
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool PhotoManager::mkdir_recursive(const std::string &path)
{
    if (path.empty())
        return false;
    struct stat st;
    if (stat(path.c_str(), &st) == 0)
    {
        return S_ISDIR(st.st_mode); // 已存在且是目录
    }
    size_t pos = path.find_last_of('/');
    if (pos != std::string::npos && pos > 0)
    {
        std::string parent = path.substr(0, pos);
        if (!mkdir_recursive(parent))
            return false;
    }
    if (mkdir(path.c_str(), 0755) == 0)
    {
        return true;
    }
    else if (errno == EEXIST)
    {
        return true; // 可能被其他进程创建
    }
    else
    {
        perror("mkdir");
        return false;
    }
}
