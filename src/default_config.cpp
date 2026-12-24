/**
 * @file default_config.cpp
 * @brief 集中管理四类默认配置，使用独立临时文件完成写入和空文件修复。
 */
#include "default_config.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace default_config {
namespace {
/** @brief 检查已有配置；目录或设备节点不能作为配置文件覆盖。 */
bool inspect(const std::string &path, struct stat &info, bool &exists)
{
    exists = stat(path.c_str(), &info) == 0;
    if (!exists)
        return errno == ENOENT;
    if (!S_ISREG(info.st_mode))
    {
        errno = EINVAL;
        return false;
    }
    return true;
}

/** @brief 根据替换策略完整写入临时文件，失败时回收临时资源并保留 errno。 */
bool publish(const std::string &path, const std::string &content, mode_t permissions, bool only_empty)
{
    if (path.empty() || content.empty())
    {
        errno = EINVAL;
        return false;
    }
    struct stat info = {};
    bool exists = false;
    if (!inspect(path, info, exists))
        return false;
    if (only_empty && exists && info.st_size > 0)
        return true;
    if (exists)
        permissions = info.st_mode & 0777;

    // 同目录创建唯一临时文件，确保原子替换且避免多个进程互相截断临时内容。
    const std::string pattern = path + ".tmp.XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int fd = mkstemp(temporary.data());
    if (fd < 0)
        return false;
    int error = 0;
    size_t offset = 0;
    while (offset < content.size())
    {
        const ssize_t count = write(fd, content.data() + offset, content.size() - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
        {
            error = count < 0 ? errno : EIO;
            break;
        }
        offset += static_cast<size_t>(count);
    }
    // 临时文件写完后再设置最终权限；全部内容落盘并成功关闭后才允许发布。
    if (!error && fchmod(fd, permissions) != 0)
        error = errno;
    if (!error && fsync(fd) != 0)
        error = errno;
    if (close(fd) != 0 && !error)
        error = errno;
    if (!error && only_empty)
    {
        // 写入期间若其他初始化路径已生成非空配置，保留其内容。
        if (!inspect(path, info, exists))
            error = errno;
        else if (exists && info.st_size > 0)
        {
            unlink(temporary.data());
            return true;
        }
    }
    if (!error && rename(temporary.data(), path.c_str()) != 0)
        error = errno;
    if (error)
    {
        unlink(temporary.data());
        errno = error;
        return false;
    }
    return true;
}
}

const char *path(File file)
{
    switch (file)
    {
        case File::Alarm: return "/opt/sample/svp/alarm.conf";
        case File::Device: return "./device.conf";
        case File::RtspAuth: return "./rtsp_auth.conf";
        case File::UdpOnline: return "./udp_online.conf";
    }
    return "";
}

std::string contents(File file, const UdpSettings &udp)
{
    switch (file)
    {
        case File::Alarm:
            return "# 音频报警与广播配置\n# 修改后由程序自动加载，无需重启。\n"
                   "audio_enabled true\nvolume_db 0\nalarm_window_minutes 20\n"
                   "alarm_max_count 10\ntarget_clear_seconds 60\n";
        case File::Device:
            return "# 设备配置\npassword 1234\nheartbeat_interval 1\ncollect_interval 20\n"
                   "sleep_duration 0\nonline_duration 5\nrestart_day 0\nrestart_hour 0\n"
                   "restart_minute 0\ncipher 1234\nhttps_ca_file -\nphoto_channel 1\nphoto_group_count 0\n";
        case File::RtspAuth:
            return "user=admin\npass=abcd1234\n";
        case File::UdpOnline:
        {
            if (udp.target_ip.empty() || !udp.target_port)
                return std::string();
            std::ostringstream result;
            result << "target_ip=" << udp.target_ip << "\ntarget_port=" << udp.target_port
                   << "\niface_name=" << udp.iface_name << "\ndevice_id=" << udp.device_id << "\n";
            return result.str();
        }
    }
    return std::string();
}

bool ensure(File file, const std::string &override_path, const UdpSettings &udp)
{
    const std::string target = override_path.empty() ? path(file) : override_path;
    const mode_t permissions = file == File::RtspAuth ? 0600 : 0644;
    const bool ok = publish(target, contents(file, udp), permissions, true);
    if (!ok)
    {
        const int error = errno;
        std::fprintf(stderr, "[default-config] cannot ensure %s: errno=%d (%s)\n",
                     target.c_str(), error, std::strerror(error));
        errno = error;
    }
    return ok;
}

bool write_atomic(const std::string &path, const std::string &content, mode_t permissions)
{
    return publish(path, content, permissions, false);
}
}
