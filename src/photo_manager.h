/**
 * @file photo_manager.h
 * @brief JPEG 抓拍、照片队列、PPM 转换及本地文件数量管理。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef PHOTO_MANAGER_H
#define PHOTO_MANAGER_H

#include <stdint.h>
#include <deque>
#include <string>
#include <pthread.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/avutil.h>
}

/** @brief JPEG 照片记录；data 的所有权依 capture_item、pop_photo 或 peek_photo 契约决定。 */
typedef struct {
    uint8_t *data;          ///< JPEG 数据，需 free
    /** @brief JPEG 数据的有效字节数。 */
    size_t size;
    /** @brief 照片生成时的毫秒时间戳。 */
    uint64_t timestamp_ms;
    bool uploaded;          ///< 是否已上传（由外部设置）
    std::string local_path; ///< 若保存本地，记录文件路径
} PhotoItem;

/** @brief 管理 JPEG 抓拍、内存队列和本地照片保留策略的单例。 */
class PhotoManager {
public:
    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static PhotoManager& instance();

    // 从 AVFrame 拍照，存入内存队列，可选保存本地文件
    /**
     * @brief 从 AVFrame 拍照，存入内存队列，可选保存本地文件
     * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
     * @param save_local 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
     * @return 0 表示成功生成并入队；-1 表示抓拍失败。
     */
    int capture(AVFrame *frame, bool save_local = true);

    // 从当前帧生成一张独立照片，由调用方负责 free(item.data)。
    /**
     * @brief 从当前帧生成一张独立照片，由调用方负责 free(item.data)。
     * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
     * @param item 输出独立 JPEG 照片记录，缓冲区所有权交给调用者。
     * @param save_local 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
     * @return 0 表示成功生成独立照片记录；-1 表示失败。
     * @note 成功后 item.data 归调用者所有，必须 free；不进入内部队列。
     */
    int capture_item(AVFrame *frame, PhotoItem &item, bool save_local = true);

    // 将当前帧转换为二进制 PPM(P6)，用于雷视 SDK 图像输入。
    /**
     * @brief 将当前帧转换为二进制 PPM(P6)，用于雷视 SDK 图像输入。
     * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
     * @param file_name 文件名、升级包名或 ZIP 条目名，不应包含未授权的路径成分。
     * @param output_path 输出最终生成的图像文件路径。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool save_frame_to_ppm(AVFrame *frame, const std::string &file_name,
                           std::string *output_path);

    /**
     * @brief 返回当前照片落盘目录的副本。
     * @return 返回 m_storage_dir。
     */
    std::string get_storage_path() const { return m_storage_dir; }

    // 获取并移除最早的一张照片（供上传模块使用）
    /**
     * @brief 获取并移除最早的一张照片（供上传模块使用）
     * @param item 输出被移除的队首记录及其 JPEG 所有权。
     * @return 取出并移除队首照片时返回 true；队列为空时返回 false。
     * @note 成功后 JPEG 所有权从队列转交调用者，使用完需 free(item.data)。
     */
    bool pop_photo(PhotoItem &item);

    // 查看最早照片（不移除）
    /**
     * @brief 查看最早照片（不移除）
     * @param item 输出队首记录的浅拷贝，JPEG 指针仍由队列拥有。
     * @return 队列非空时返回 true 并浅拷贝队首记录；否则返回 false。
     * @note 返回浅拷贝，不转移 JPEG 所有权；队列移除/清空后该指针可能失效，不得自行 free。
     */
    bool peek_photo(PhotoItem &item);

    // 设置本地存储路径和最大数量
    /**
     * @brief 设置本地存储路径和最大数量
     * @param path 文件或目录路径；具体用途见函数说明。
     * @param max_count 允许保留的最大本地照片数量。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool set_storage_path(const std::string &path, int max_count = 100);
    
    // 获取内存队列大小（非 const）
    /**
     * @brief 获取内存队列大小（非 const）
     * @return 当前内存照片队列的元素数量。
     */
    size_t queue_size();

    // 清空内存队列（不删除本地文件）
    /**
     * @brief 清空内存队列（不删除本地文件）
     */
    void clear_queue();

private:
    /**
     * @brief 照片队列需要线程同步，避免上传线程和捕获线程同时操作共享容器。
     */
    PhotoManager();
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~PhotoManager();

    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    PhotoManager(const PhotoManager&) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    PhotoManager& operator=(const PhotoManager&) = delete;

    // 将 AVFrame 编码为 JPEG 数据
    /**
     * @brief 将 AVFrame 编码为 JPEG 数据
     * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
     * @param out_data 输出新分配的 JPEG 缓冲区，由调用者 free。
     * @param out_size 输出 JPEG 实际字节数，不是输入容量。
     * @return 0 表示编码成功；-1 表示参数、分配、转换或编码失败。
     * @note 输出使用 malloc；调用者负责 free(*out_data)。临时 FFmpeg 对象在本函数内回收。
     */
    int encode_frame_to_jpeg(AVFrame *frame, uint8_t **out_data, size_t *out_size);
    // 保存 JPEG 数据到本地文件，返回文件路径
    /**
     * @brief 保存 JPEG 数据到本地文件，返回文件路径
     * @param data 输入数据；可访问范围由对应长度参数限定。
     * @param size 对应数据区的有效长度，单位为字节。
     * @return 实际构造的 JPEG 文件路径；存储路径未设置或打开文件失败时为空串。
     * @note 当前实现不校验 fwrite/fclose 的返回值；非空路径不能保证文件已完整持久化。
     */
    std::string save_to_file(const uint8_t *data, size_t size);
    // 删除本地文件以保持数量不超过 m_max_local_count
    /**
     * @brief 删除本地文件以保持数量不超过 m_max_local_count
     */
    void enforce_local_limit();

    // 递归创建目录
    /**
     * @brief 递归创建目录
     * @param path 文件或目录路径；具体用途见函数说明。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    static bool mkdir_recursive(const std::string& path);
    /** @brief 持有待上传 JPEG 数据的内存照片队列。 */
    std::deque<PhotoItem> m_queue;
    /** @brief 保护照片队列操作的 pthread 互斥量。 */
    pthread_mutex_t m_mutex;

    std::string m_storage_dir;          ///< 本地存储目录
    int m_max_local_count;              ///< 最大本地存储数量
    bool m_initialized;                 ///< 是否已初始化存储目录
};

#endif
