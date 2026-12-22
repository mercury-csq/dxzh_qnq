/**
 * @file ptz_cli.cpp
 * @brief 云台控制 Unix domain socket 的本机客户端，供 CGI 脚本 ptz.sh 调用。
 * @details 板上 BusyBox 的 nc 多数版本不支持 -U（Unix domain socket），
 *          因此随程序一起编译该小工具，保证 CGI 侧一定能把指令送进主程序。
 *
 * 用法：ptz_cli 'action=move&dir=up&speed=4'
 *       成功时把服务端返回的一行响应写到标准输出，退出码为 0；
 *       连接或读写失败时退出码非 0，标准输出为空。
 * socket 路径可用环境变量 PTZ_SOCKET 覆盖，默认 /tmp/dxzh_qnq_ptz.sock。
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

/** @brief 未指定 PTZ_SOCKET 时使用的默认路径，需与主程序保持一致。 */
const char *kDefaultSocketPath = "/tmp/dxzh_qnq_ptz.sock";
/** @brief 连接与读写的超时时间，避免 CGI 长时间挂起。 */
const int kTimeoutMs = 3000;

/**
 * @brief 打开带超时的 Unix domain socket 连接。
 * @param path socket 文件路径。
 * @return 成功返回描述符，失败返回 -1。
 */
int connectToServer(const char *path)
{
    if (!path || path[0] == '\0')
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        return -1;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    struct timeval timeout;
    timeout.tv_sec = kTimeoutMs / 1000;
    timeout.tv_usec = (kTimeoutMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] == '\0')
    {
        fprintf(stderr, "usage: ptz_cli 'action=...&dir=...'\n");
        return 2;
    }

    const char *path = getenv("PTZ_SOCKET");
    if (!path || path[0] == '\0')
        path = kDefaultSocketPath;

    int fd = connectToServer(path);
    if (fd < 0)
    {
        fprintf(stderr, "ptz_cli: cannot connect %s: %s\n", path, strerror(errno));
        return 3;
    }

    // 请求以换行结尾，服务端按一行解析；指令都很短，一次写满即可。
    char request[600];
    int request_len = snprintf(request, sizeof(request), "%s\n", argv[1]);
    if (request_len <= 0 || (size_t)request_len >= sizeof(request))
    {
        fprintf(stderr, "ptz_cli: request too long\n");
        close(fd);
        return 4;
    }
    if (write(fd, request, (size_t)request_len) != request_len)
    {
        fprintf(stderr, "ptz_cli: write failed: %s\n", strerror(errno));
        close(fd);
        return 5;
    }

    // 服务端回写一行响应后关闭连接，读到 EOF 即结束。
    char response[600];
    ssize_t received = read(fd, response, sizeof(response) - 1);
    close(fd);
    if (received <= 0)
        return 6;

    response[received] = '\0';
    fputs(response, stdout);
    return 0;
}
