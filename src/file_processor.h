/**
 * @file file_processor.h
 * @brief 接收文件的应用层分派、原子升级请求和告警音频包更新。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_FILE_PROCESSOR_H
#define ONVIF_FILE_PROCESSOR_H

#include <cstdint>
#include <string>

/** @brief 完整接收文件的应用层处理入口，不保存实例状态。 */
class FileProcessor
{
public:
    // 文件已由 MessageHandler 完整发布后执行对应的应用层操作。
    /**
     * @brief 文件已由 MessageHandler 完整发布后执行对应的应用层操作。
     * @param file_name 文件名、升级包名或 ZIP 条目名，不应包含未授权的路径成分。
     * @param file_path 文件或目录路径；具体用途见函数说明。
     * @param file_type 协议文件类型，影响接收后的业务分派。
     * @return 0x0000 表示业务操作成功或无需额外处理；0xFFFF 表示更新或处理失败。
     */
    static uint16_t handleReceivedFile(const std::string &file_name,
                                       const std::string &file_path,
                                       uint8_t file_type);

private:
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    FileProcessor() = delete;
};

#endif
