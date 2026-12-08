/**
 * @file file_processor.cpp
 * @brief 接收文件的应用层分派、原子升级请求和告警音频包更新。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "file_processor.h"

#include "audio_alarm.h"

#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{

const char *const UPDATE_REQUEST_DIRECTORY = "./.update";
const char *const AUDIO_ALARM_AAC_PATH = "/opt/sample/svp/data/audio/alarm_audio.aac";
const char *const AUDIO_ALARM_MP3_PATH = "/opt/sample/svp/data/audio/alarm_audio.mp3";
const char *const AUDIO_ALARM_ZIP_NAME = "alarm_audio.zip";
const uint8_t FILE_TYPE_BIN = 3;
const uint16_t FILE_STATUS_SUCCESS = 0x0000;
const uint16_t FILE_STATUS_TIMEOUT = 0xFFFF;

/**
 * @brief 不区分大小写检查文件后缀，用于识别 BIN、OM 等接收文件类型。
 * @param file_name 文件名、升级包名或 ZIP 条目名，不应包含未授权的路径成分。
 * @param suffix 待解析、匹配或记录的文本/原始字段。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool fileNameHasSuffix(const std::string &file_name, const char *suffix)
{
    // 不区分大小写检查文件后缀，用于识别 BIN、OM 等接收文件类型。
    const size_t suffix_length = strlen(suffix);
    if (file_name.size() < suffix_length)
        return false;
    const size_t offset = file_name.size() - suffix_length;
    for (size_t i = 0; i < suffix_length; ++i)
    {
        if (std::tolower((unsigned char)file_name[offset + i]) !=
            std::tolower((unsigned char)suffix[i]))
            return false;
    }
    return true;
}

/**
 * @brief 循环处理 write 的短写和 EINTR，直到完整写入请求文件内容。
 * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param size 对应数据区的有效长度，单位为字节。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool writeAllBytes(int fd, const void *data, size_t size)
{
    // 循环处理 write 的短写和 EINTR，直到完整写入请求文件内容。
    const uint8_t *cursor = static_cast<const uint8_t *>(data);
    while (size > 0)
    {
        const ssize_t written = write(fd, cursor, size);
        if (written > 0)
        {
            cursor += written;
            size -= (size_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        return false;
    }
    return true;
}

/**
 * @brief 为升级包创建原子请求文件：先写临时文件并 fsync，再 rename 成固定请求名，
 * @param package_name 文件名、升级包名或 ZIP 条目名，不应包含未授权的路径成分。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool queueUpdateRequest(const std::string &package_name)
{
    // 为升级包创建原子请求文件：先写临时文件并 fsync，再 rename 成固定请求名，
    // 让守护脚本只能看到完整内容，避免设备重启时读到半截更新请求。
    if (package_name != "dxzh_qnq.zip" && package_name != "yolov8.zip")
        return false;
    if (mkdir(UPDATE_REQUEST_DIRECTORY, 0700) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "[file-update] cannot create %s: %s\n",
                UPDATE_REQUEST_DIRECTORY, strerror(errno));
        return false;
    }

    static std::atomic<unsigned long> sequence(0);
    char temporary_path[256];
    char request_path[256];
    const char *request_name = package_name == "dxzh_qnq.zip"
                                   ? "dxzh_qnq.pending"
                                   : "yolov8.pending";
    (void)snprintf(temporary_path, sizeof(temporary_path), "%s/.%s.%ld.%lu.tmp",
                   UPDATE_REQUEST_DIRECTORY, request_name, (long)getpid(),
                   sequence.fetch_add(1));
    (void)snprintf(request_path, sizeof(request_path), "%s/%s",
                   UPDATE_REQUEST_DIRECTORY, request_name);

    const int fd = open(temporary_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
    {
        fprintf(stderr, "[file-update] cannot create request %s: %s\n",
                temporary_path, strerror(errno));
        return false;
    }
    const std::string content = package_name + "\n";
    // 写入并同步临时文件，close 成功后再通过同文件系统 rename 发布。
    bool ok = writeAllBytes(fd, content.data(), content.size()) && fsync(fd) == 0;
    if (close(fd) != 0)
        ok = false;
    if (ok && rename(temporary_path, request_path) != 0)
        ok = false;
    if (!ok)
    {
        fprintf(stderr, "[file-update] cannot publish request %s: %s\n",
                request_path, strerror(errno));
        unlink(temporary_path);
        return false;
    }
    fprintf(stderr, "[file-update] queued atomic update: package=%s, request=%s\n",
            package_name.c_str(), request_path);
    return true;
}

// 返回 1 表示找到并提取，0 表示 ZIP 中没有该条目，-1 表示提取错误。
/**
 * @brief 从音频 ZIP 中提取指定条目到随机临时文件；返回 1 表示存在并成功提取，
 * @param archive_path 文件或目录路径；具体用途见函数说明。
 * @param entry_name 文件名、升级包名或 ZIP 条目名，不应包含未授权的路径成分。
 * @param extension 提取临时音频文件所用的扩展名。
 * @param temporary_path 文件或目录路径；具体用途见函数说明。
 * @return 1 表示找到且提取成功；0 表示条目不存在或 unzip 失败；-1 表示临时文件或校验失败。
 */
int extractAlarmAudioEntry(const std::string &archive_path,
                           const char *entry_name,
                           const char *extension,
                           std::string *temporary_path)
{
    // 从音频 ZIP 中提取指定条目到随机临时文件；返回 1 表示存在并成功提取，
    // 0 表示条目不存在或 unzip 失败，-1 表示临时文件或输出校验发生错误。
    const char *audio_dir = "/opt/sample/svp/data/audio";
    char path_template[256];
    (void)snprintf(path_template, sizeof(path_template), "%s/.alarm_audio%s.part.XXXXXX",
                   audio_dir, extension);
    const int output_fd = mkstemp(path_template);
    if (output_fd < 0)
    {
        fprintf(stderr, "[audio-update] cannot create temporary audio file: %s\n", strerror(errno));
        return -1;
    }

    const pid_t child = fork();
    if (child == 0)
    {
        // 子进程把 unzip -p 的标准输出重定向到临时文件，父进程只负责等待并校验结果。
        if (dup2(output_fd, STDOUT_FILENO) < 0)
            _exit(126);
        close(output_fd);
        execlp("unzip", "unzip", "-p", archive_path.c_str(), entry_name, (char *)NULL);
        _exit(127);
    }
    if (child < 0)
    {
        close(output_fd);
        unlink(path_template);
        fprintf(stderr, "[audio-update] cannot start unzip: %s\n", strerror(errno));
        return -1;
    }

    int wait_status = 0;
    const bool waited = waitpid(child, &wait_status, 0) == child;
    struct stat extracted_stat = {};
    if (!waited || !WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0)
    {
        close(output_fd);
        unlink(path_template);
        return 0;
    }
    bool ok = fsync(output_fd) == 0 && fstat(output_fd, &extracted_stat) == 0 &&
              extracted_stat.st_size > 0;
    if (close(output_fd) != 0)
        ok = false;
    if (!ok)
    {
        unlink(path_template);
        fprintf(stderr, "[audio-update] failed to extract %s from %s\n", entry_name,
                archive_path.c_str());
        return -1;
    }
    *temporary_path = path_template;
    return 1;
}

/**
 * @brief 音频替换任一步失败时，将已创建的 .bak 文件恢复到原始路径。
 * @param paths 需要恢复的目标文件路径或备份路径数组。
 * @param backups 需要恢复的目标文件路径或备份路径数组。
 * @return 条件表达式 ok 的布尔结果。
 */
bool restoreAudioBackups(const char *const paths[], const char *const backups[])
{
    // 音频替换任一步失败时，将已创建的 .bak 文件恢复到原始路径。
    bool ok = true;
    for (size_t i = 0; i < 2; ++i)
    {
        if (access(backups[i], F_OK) == 0 && rename(backups[i], paths[i]) != 0)
            ok = false;
    }
    return ok;
}

/**
 * @brief 校验音频 ZIP，只允许 AAC 或 MP3 其中一种；完成备份、安装、reload，失败时恢复旧文件。
 * @param archive_path 文件或目录路径；具体用途见函数说明。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool extractAlarmAudioZip(const std::string &archive_path)
{
    // 校验音频 ZIP，只允许 AAC 或 MP3 其中一种；完成备份、安装、reload，失败时恢复旧文件。
    const char *const audio_paths[] = {AUDIO_ALARM_AAC_PATH, AUDIO_ALARM_MP3_PATH};
    const char *const backup_paths[] = {"/opt/sample/svp/data/audio/alarm_audio.aac.bak",
                                        "/opt/sample/svp/data/audio/alarm_audio.mp3.bak"};
    const char *const entry_names[] = {"alarm_audio.aac", "alarm_audio.mp3"};
    const char *const extensions[] = {".aac", ".mp3"};
    std::string temporary_paths[2];
    int extracted[2] = {0, 0};
    for (size_t i = 0; i < 2; ++i)
        extracted[i] = extractAlarmAudioEntry(archive_path, entry_names[i], extensions[i],
                                              &temporary_paths[i]);
    // 必须恰好提取出一个音频格式，避免 AAC/MP3 同时存在时产生不明确的播放选择。
    if (extracted[0] < 0 || extracted[1] < 0 || extracted[0] + extracted[1] != 1)
    {
        for (size_t i = 0; i < 2; ++i)
            if (!temporary_paths[i].empty())
                unlink(temporary_paths[i].c_str());
        fprintf(stderr, "[audio-update] ZIP must contain exactly one of alarm_audio.aac or "
                        "alarm_audio.mp3\n");
        return false;
    }

    const size_t selected = extracted[0] == 1 ? 0 : 1;
    const AudioAlarm::Format format = selected == 0 ? AudioAlarm::Format::AAC
                                                     : AudioAlarm::Format::MP3;
    if (!AudioAlarm::validate_file(temporary_paths[selected], format))
    {
        unlink(temporary_paths[selected].c_str());
        fprintf(stderr, "[audio-update] invalid %s audio stream\n", entry_names[selected]);
        return false;
    }

    for (size_t i = 0; i < 2; ++i)
    {
        // 先将现有音频改名为备份，待新文件安装并 reload 成功后再删除备份。
        unlink(backup_paths[i]);
        struct stat old_stat = {};
        if (stat(audio_paths[i], &old_stat) == 0)
        {
            if (!S_ISREG(old_stat.st_mode) || rename(audio_paths[i], backup_paths[i]) != 0)
            {
                restoreAudioBackups(audio_paths, backup_paths);
                unlink(temporary_paths[selected].c_str());
                fprintf(stderr, "[audio-update] cannot backup %s: %s\n", audio_paths[i],
                        strerror(errno));
                return false;
            }
        }
        else if (errno != ENOENT)
        {
            restoreAudioBackups(audio_paths, backup_paths);
            unlink(temporary_paths[selected].c_str());
            return false;
        }
    }

    if (rename(temporary_paths[selected].c_str(), audio_paths[selected]) != 0)
    {
        restoreAudioBackups(audio_paths, backup_paths);
        unlink(temporary_paths[selected].c_str());
        fprintf(stderr, "[audio-update] cannot install %s: %s\n", audio_paths[selected],
                strerror(errno));
        return false;
    }
    // AudioAlarm::reload() 成功后新文件才真正生效；失败则删除新文件并恢复旧文件。
    if (!AudioAlarm::instance().reload())
    {
        unlink(audio_paths[selected]);
        restoreAudioBackups(audio_paths, backup_paths);
        (void)AudioAlarm::instance().reload();
        fprintf(stderr, "[audio-update] audio reload failed; old file restored\n");
        return false;
    }
    for (size_t i = 0; i < 2; ++i)
        unlink(backup_paths[i]);
    fprintf(stderr, "[audio-update] installed %s\n", audio_paths[selected]);
    return true;
}

} // namespace

/*
 * @brief 文件已由 MessageHandler 完整发布后执行对应的应用层操作。
 * @return 0x0000 表示业务操作成功或无需额外处理；0xFFFF 表示更新或处理失败。
 */
uint16_t FileProcessor::handleReceivedFile(const std::string &file_name,
                                           const std::string &file_path,
                                           uint8_t file_type)
{
    // 根据协议文件类型和文件名分发接收结果：升级包、音频包、BIN、OM 或普通文件。
    // 返回协议状态码，调用方据此回复发送端是否处理成功。
    if (file_type != FILE_TYPE_BIN)
        return FILE_STATUS_TIMEOUT;

    if (file_name == "dxzh_qnq.zip" || file_name == "yolov8.zip")
    {
        // 升级包只校验为非空普通文件，随后发布 pending 请求，由外部升级脚本负责实际安装。
        struct stat package_stat;
        if (stat(file_path.c_str(), &package_stat) != 0)
        {
            fprintf(stderr, "[file-update] cannot stat update package %s: %s\n",
                    file_path.c_str(), strerror(errno));
            return FILE_STATUS_TIMEOUT;
        }
        if (!S_ISREG(package_stat.st_mode) || package_stat.st_size == 0)
        {
            fprintf(stderr, "[file-update] invalid update package %s: not a non-empty file\n",
                    file_path.c_str());
            return FILE_STATUS_TIMEOUT;
        }
        return queueUpdateRequest(file_name) ? FILE_STATUS_SUCCESS : FILE_STATUS_TIMEOUT;
    }

    if (file_name == AUDIO_ALARM_ZIP_NAME)
    {
        // 音频包在当前进程内完成解压、格式校验和热加载，不直接交给升级脚本。
        struct stat package_stat;
        if (stat(file_path.c_str(), &package_stat) != 0 || !S_ISREG(package_stat.st_mode) ||
            package_stat.st_size == 0)
        {
            fprintf(stderr, "[audio-update] invalid package: %s\n", file_path.c_str());
            return FILE_STATUS_TIMEOUT;
        }
        return extractAlarmAudioZip(file_path) ? FILE_STATUS_SUCCESS : FILE_STATUS_TIMEOUT;
    }

    if (fileNameHasSuffix(file_name, ".bin"))
    {
        // BIN 文件落盘后赋予可执行权限，便于后续脚本或启动流程直接使用。
        if (chmod(file_path.c_str(), 0750) != 0)
        {
            fprintf(stderr, "[file-update] chmod failed for %s: %s\n",
                    file_path.c_str(), strerror(errno));
            return FILE_STATUS_TIMEOUT;
        }
        fprintf(stderr, "[file-update] BIN package staged: %s\n", file_path.c_str());
        return FILE_STATUS_SUCCESS;
    }

    if (fileNameHasSuffix(file_name, ".om"))
    {
        // OM 是离线模型文件，只确认已经接收并暂存，不在此处加载模型。
        fprintf(stderr, "[file-update] OM model staged: %s\n", file_path.c_str());
        return FILE_STATUS_SUCCESS;
    }

    fprintf(stderr, "[file-update] generic file staged: %s (name=%s)\n",
            file_path.c_str(), file_name.c_str());
    return FILE_STATUS_SUCCESS;
}
