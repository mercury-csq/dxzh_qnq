/**
 * @file cellular_manager.cpp
 * @brief 蜂窝调制解调器 AT 配置、网络注册和 ECM IPv4 启动。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "cellular_manager.h"

#include "network_utils.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <ifaddrs.h>
#include <net/if.h>
#include <sstream>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
const char *const kAtDevice = "/dev/ttyUSB0";
const char *const kDefaultInterface = "eth1";
const char *const kDefaultApn = "CHN-TELECOM";
const char *const kApnConfig = "/opt/sample/svp/cellular.conf";

bool validApn(const std::string &apn)
{
    return !apn.empty() && apn.size() <= 100 &&
           apn.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == std::string::npos;
}

void publishApn(const std::string &apn)
{
    char temporary[] = "/tmp/4g_apn.XXXXXX";
    const int fd = mkstemp(temporary);
    if (fd < 0)
        return;
    const std::string line = apn + "\n";
    const bool written = write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()) &&
                         fchmod(fd, 0644) == 0;
    if (close(fd) != 0 || !written || rename(temporary, "/tmp/4g_apn") != 0)
        unlink(temporary);
}

void publishIccid(const std::string &iccid)
{
    if (iccid.empty())
        return;
    char temporary[] = "/tmp/4g_iccid.XXXXXX";
    const int fd = mkstemp(temporary);
    if (fd < 0)
        return;
    const std::string line = iccid + "\n";
    const bool written = write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()) &&
                         fchmod(fd, 0644) == 0;
    if (close(fd) != 0 || !written || rename(temporary, "/tmp/4g_iccid") != 0)
        unlink(temporary);
}

std::string savedApn()
{
    std::ifstream config(kApnConfig);
    std::string line;
    if (std::getline(config, line) && line.compare(0, 4, "APN=") == 0 && validApn(line.substr(4)))
        return line.substr(4);
    return {};
}
const unsigned int kTtyWaitSec = 10U;
const unsigned int kAtSettleMs = 1000U;
const unsigned int kEcmSettleMs = 2000U;
const unsigned int kInterfaceWaitSec = 20U;
const unsigned int kIpv4WaitSec = 30U;
const unsigned int kRegistrationWaitSec = 30U;
const unsigned int kDhcpStopSettleMs = 300U;
const int kEcmMode = 74;

/**
 * @brief 只允许安全的网卡名字符，避免网卡名被拼接进 ip/ifconfig 命令时引入非法参数。
 * @param name 对象名称或网络接口名；调用方保证字符串有效。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool validInterfaceName(const char *name)
{
    // 只允许安全的网卡名字符，避免网卡名被拼接进 ip/ifconfig 命令时引入非法参数。
    if (!name || name[0] == '\0' || strlen(name) >= IFNAMSIZ)
        return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
    {
        if (!std::isalnum(*p) && *p != '_' && *p != '-')
            return false;
    }
    return true;
}

/**
 * @brief 校验字符串是否为有效且非 0.0.0.0 的 IPv4 地址。
 * @param value 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool isIpv4Text(const std::string &value)
{
    // 校验字符串是否为有效且非 0.0.0.0 的 IPv4 地址。
    struct in_addr address;
    return inet_pton(AF_INET, value.c_str(), &address) == 1 &&
           address.s_addr != htonl(INADDR_ANY);
}

/**
 * @brief 从 AT+GTUSBMODE? 响应中提取当前 USB 工作模式。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @param mode 调制解调器 USB 模式或对应解析输出。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool parseUsbMode(const std::string &response, int *mode)
{
    // 从 AT+GTUSBMODE? 响应中提取当前 USB 工作模式。
    const size_t pos = response.find("+GTUSBMODE:");
    return pos != std::string::npos && mode &&
           sscanf(response.c_str() + pos, "+GTUSBMODE: %d", mode) == 1;
}

/**
 * @brief 从 AT+GTRNDIS? 响应判断 ECM/RNDIS 数据面是否已经激活。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool dataPlaneActive(const std::string &response)
{
    // 从 AT+GTRNDIS? 响应判断 ECM/RNDIS 数据面是否已经激活。
    const size_t pos = response.find("+GTRNDIS:");
    int state = 0;
    return pos != std::string::npos &&
           sscanf(response.c_str() + pos, "+GTRNDIS: %d", &state) == 1 && state == 1;
}

std::string extractIccid(const std::string &response)
{
    const size_t marker = response.find("+CCID:") != std::string::npos ?
                          response.find("+CCID:") : response.find("+ICCID:");
    if (marker != std::string::npos)
    {
        const size_t line_end = response.find('\n', marker);
        const std::string line = response.substr(marker, line_end == std::string::npos ?
                                                  std::string::npos : line_end - marker);
        std::string digits;
        for (char c : line)
            if (std::isdigit(static_cast<unsigned char>(c)))
                digits.push_back(c);
        if (digits.size() >= 18 && digits.size() <= 22)
            return digits;
    }
    for (size_t i = 0; i < response.size(); )
    {
        while (i < response.size() && !std::isdigit(static_cast<unsigned char>(response[i])))
            ++i;
        const size_t begin = i;
        while (i < response.size() && std::isdigit(static_cast<unsigned char>(response[i])))
            ++i;
        const size_t length = i - begin;
        if (length >= 18 && length <= 22)
            return response.substr(begin, length);
    }
    return {};
}

bool readAtResponse(int fd, const char *command, std::string &response, unsigned int timeoutMs);

std::string queryIccid(int fd)
{
    std::string response;
    (void)readAtResponse(fd, "AT+CCID\r", response, 3000);
    std::string iccid = extractIccid(response);
    if (iccid.empty())
    {
        response.clear();
        (void)readAtResponse(fd, "AT+ICCID\r", response, 3000);
        iccid = extractIccid(response);
    }
    return iccid;
}

/**
 * @brief 解析 CEREG/CGREG/CREG 注册状态；1 表示本地注册，5 表示漫游注册。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @param prefix 待解析、匹配或记录的文本/原始字段。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool registrationReady(const std::string &response, const char *prefix)
{
    // 解析 CEREG/CGREG/CREG 注册状态；1 表示本地注册，5 表示漫游注册。
    const size_t pos = response.find(prefix);
    if (pos == std::string::npos)
        return false;
    int first = -1;
    int second = -1;
    const int count = sscanf(response.c_str() + pos, "%*[^:]: %d,%d", &first, &second);
    const int status = count == 2 ? second : (count == 1 ? first : -1);
    return status == 1 || status == 5;
}

/**
 * @brief 向 Modem 串口完整写入 AT 命令，并使用 select 在超时时间内收集响应。
 * @param fd 已经打开的文件或 socket 描述符；借用期间由调用方保持有效。
 * @param command AT 命令文本，末尾结束符由串口查询流程处理。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @param timeoutMs 超时或等待间隔，单位为毫秒。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool readAtResponse(int fd, const char *command, std::string &response, unsigned int timeoutMs)
{
    // 向 Modem 串口完整写入 AT 命令，并使用 select 在超时时间内收集响应。
    // 收到 OK/ERROR 后提前结束，避免固定等待完整 timeout。
    response.clear();
    const size_t commandLen = strlen(command);
    size_t sent = 0;
    while (sent < commandLen)
    {
        const ssize_t written = write(fd, command + sent, commandLen - sent);
        if (written > 0)
            sent += (size_t)written;
        else if (written < 0 && errno == EINTR)
            continue;
        else
            return false;
    }
    // tcdrain 确保命令已经从串口发送出去，再开始计算响应等待时间。
    (void)tcdrain(fd);

    const uint64_t startMs = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const uint64_t deadline = startMs + timeoutMs;
    char buffer[256];
    while (true)
    {
        const uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now >= deadline)
            break;
        const uint64_t remaining = deadline - now;
        struct timeval tv;
        tv.tv_sec = (long)(remaining / 1000U);
        tv.tv_usec = (long)((remaining % 1000U) * 1000U);
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(fd, &readSet);
        const int selected = select(fd + 1, &readSet, NULL, NULL, &tv);
        if (selected < 0 && errno == EINTR)
            continue;
        if (selected <= 0)
            break;
        const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
        if (length > 0)
        {
            buffer[length] = '\0';
            response.append(buffer, (size_t)length);
            if (response.find("\nOK") != std::string::npos ||
                response.find("\r\nOK\r\n") != std::string::npos ||
                response.find("ERROR") != std::string::npos)
                break;
        }
    }
    return response.find("OK") != std::string::npos &&
           response.find("ERROR") == std::string::npos;
}

/**
 * @brief 打开并初始化 AT 串口为 115200、8N1 原始模式，返回可用于 AT 通信的文件描述符。
 * @return 有效文件描述符（非负值）；失败返回 -1，由调用者在使用后关闭。
 */
int openAtPort()
{
    // 打开并初始化 AT 串口为 115200、8N1 原始模式，返回可用于 AT 通信的文件描述符。
    const int fd = open(kAtDevice, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0)
    {
        fprintf(stderr, "[4g] cannot open %s: %s\n", kAtDevice, strerror(errno));
        return -1;
    }
    struct termios tty;
    if (tcgetattr(fd, &tty) != 0)
    {
        fprintf(stderr, "[4g] tcgetattr(%s) failed: %s\n", kAtDevice, strerror(errno));
        close(fd);
        return -1;
    }
    cfmakeraw(&tty);
    cfsetispeed(&tty, B115200);
    cfsetospeed(&tty, B115200);
    tty.c_cflag &= ~(CSIZE | CSTOPB | PARENB | CRTSCTS);
    tty.c_cflag |= CS8 | CLOCAL | CREAD;
    tty.c_cc[VMIN] = 0;
    tty.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &tty) != 0)
    {
        fprintf(stderr, "[4g] tcsetattr(%s) failed: %s\n", kAtDevice, strerror(errno));
        close(fd);
        return -1;
    }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

std::string queryApn(int fd)
{
    std::string response;
    if (!readAtResponse(fd, "AT+CGDCONT?\r\n", response, 2000))
        return {};
    std::istringstream lines(response);
    std::string line;
    while (std::getline(lines, line))
    {
        char apn[101] = {};
        if (sscanf(line.c_str(), "+CGDCONT: 1,\"%*[^\"]\",\"%100[^\"]", apn) == 1 && validApn(apn))
            return apn;
    }
    return {};
}

/**
 * @brief 解析 +GTRNDIS 响应中的 IPv4、主 DNS 和备用 DNS 字段，供 DHCP 失败时进行地址兜底。
 * @param response 待解析、匹配或记录的文本/原始字段。
 * @param ipv4 IPv4 地址文本、网络地址值或对应输出字段，类型以声明为准。
 * @param dns1 Modem 响应中的主/备 DNS IPv4 地址输出。
 * @param dns2 Modem 响应中的主/备 DNS IPv4 地址输出。
 */
void parseIpv4Response(const std::string &response, std::string *ipv4,
                       std::string *dns1, std::string *dns2)
{
    // 解析 +GTRNDIS 响应中的 IPv4、主 DNS 和备用 DNS 字段，供 DHCP 失败时进行地址兜底。
    ipv4->clear();
    dns1->clear();
    dns2->clear();
    const size_t pos = response.find("+GTRNDIS:");
    if (pos == std::string::npos)
        return;
    const std::string fields = response.substr(pos + strlen("+GTRNDIS:"));
    std::vector<std::string> values;
    size_t start = 0;
    while (start <= fields.size())
    {
        const size_t end = fields.find(',', start);
        std::string value = fields.substr(start, end == std::string::npos ? std::string::npos : end - start);
        value.erase(std::remove(value.begin(), value.end(), '"'), value.end());
        value.erase(std::remove(value.begin(), value.end(), '\r'), value.end());
        value.erase(std::remove(value.begin(), value.end(), '\n'), value.end());
        while (!value.empty() && isspace((unsigned char)value.front()))
            value.erase(value.begin());
        while (!value.empty() && isspace((unsigned char)value.back()))
            value.pop_back();
        values.push_back(value);
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    if (values.size() >= 3 && isIpv4Text(values[2]))
        *ipv4 = values[2];
    if (values.size() >= 4 && isIpv4Text(values[3]))
        *dns1 = values[3];
    if (values.size() >= 5 && isIpv4Text(values[4]))
        *dns2 = values[4];
}
}

/*
 * @brief 获取所属模块的进程内唯一实例。
 * @return 进程内唯一实例的引用；调用者不负责 delete。
 */
CellularManager &CellularManager::instance()
{
    // 返回进程内唯一的蜂窝网络管理器实例。
    static CellularManager manager;
    return manager;
}

/*
 * @brief 私有构造函数，配合 instance() 实现单例。
 */
CellularManager::CellularManager()
    : running_callback_([]() { return true; })
{
    // 默认认为业务处于运行状态；上层可通过回调接入统一退出控制。
}

/*
 * @brief 返回平台使用的 AT 串口设备路径。
 * @return 借用的结果数据指针；空值处理与有效期见实现及调用方约定。
 */
const char *CellularManager::atDevicePath()
{
    // 返回当前平台使用的 Modem AT 串口设备路径。
    return kAtDevice;
}

/*
 * @brief 设置启动等待和 Modem 配置期间使用的运行状态回调。
 */
void CellularManager::setRunningCallback(RunningCallback callback)
{
    // 设置启动等待期间使用的运行状态回调，空回调恢复为始终运行。
    running_callback_ = callback ? callback : RunningCallback([]() { return true; });
}

/*
 * @brief 查询上层运行状态，决定等待或配置流程是否继续。
 * @return 条件表达式 running_callback_ ? running_callback_() : true 的布尔结果。
 */
bool CellularManager::running() const
{
    // 查询蜂窝初始化是否仍允许继续执行。
    return running_callback_ ? running_callback_() : true;
}

/*
 * @brief 按配置优先级和网卡名称特征查找蜂窝/ECM 接口。
 * @return 处理得到的文本结果；未得到有效内容时可能为空串。
 */
std::string CellularManager::findInterface() const
{
    // 按环境变量、默认网卡、已保存网卡和系统接口枚举顺序寻找 ECM 网络接口。
    const char *configured = getenv("CELLULAR_IFACE");
    if (validInterfaceName(configured) && network_interface_exists(configured))
        return configured;
    if (network_interface_exists(kDefaultInterface))
        return kDefaultInterface;
    if (!interface_name_.empty() && network_interface_exists(interface_name_.c_str()))
        return interface_name_;

    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0)
        return std::string();
    std::string found;
    for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next)
    {
        if (!ifa->ifa_name || strcmp(ifa->ifa_name, "lo") == 0 ||
            strcmp(ifa->ifa_name, "wlan0") == 0 || !validInterfaceName(ifa->ifa_name))
            continue;
        const char *name = ifa->ifa_name;
        if (strncmp(name, "usb", 3) == 0 || strncmp(name, "wwan", 4) == 0 ||
            strncmp(name, "enx", 3) == 0 ||
            (strncmp(name, "eth", 3) == 0 && strcmp(name, "eth0") != 0))
        {
            found = name;
            break;
        }
    }
    freeifaddrs(ifaddr);
    return found;
}

/*
 * @brief 轮询 Modem 的 CEREG/CGREG/CREG 状态，等待网络注册完成。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool CellularManager::waitRegistration(int fd)
{
    // 轮询三种网络注册状态，确认 Modem 已入网后再激活 ECM 数据面。
    static const char *const queries[] = {"AT+CEREG?\r\n", "AT+CGREG?\r\n", "AT+CREG?\r\n"};
    static const char *const prefixes[] = {"+CEREG:", "+CGREG:", "+CREG:"};
    for (unsigned int elapsed = 0; elapsed < kRegistrationWaitSec && running(); ++elapsed)
    {
        const size_t index = elapsed % 3U;
        std::string response;
        if (readAtResponse(fd, queries[index], response, 1000) &&
            registrationReady(response, prefixes[index]))
        {
            fprintf(stderr, "[4g] cellular registration ready after %u seconds\n", elapsed);
            return true;
        }
        sleep(1);
    }
    fprintf(stderr, "[4g] cellular registration not ready after %u seconds; try ECM activation anyway\n",
            kRegistrationWaitSec);
    return false;
}

/*
 * @brief 打开 AT 串口，配置 USB ECM 模式、APN 并激活 Modem 数据面。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool CellularManager::configureModem()
{
    // 通过 AT 串口读取并切换 USB ECM 模式，设置 APN，等待注册并激活数据面。
    int fd = openAtPort();
    if (fd < 0)
        return false;

    const std::string iccid = queryIccid(fd);
    if (!iccid.empty())
    {
        publishIccid(iccid);
        fprintf(stderr, "[4g] SIM ICCID: %s\n", iccid.c_str());
    }

    std::string response;
    char usbmodeCommand[64];
    snprintf(usbmodeCommand, sizeof(usbmodeCommand), "AT+GTUSBMODE=%d\r\n", kEcmMode);
    int currentMode = -1;
    const bool modeQueryOk = readAtResponse(fd, "AT+GTUSBMODE?\r\n", response, 2000) &&
                             parseUsbMode(response, &currentMode);
    if (!modeQueryOk)
    {
        fprintf(stderr, "[4g] cannot determine current USB mode; skip mode switch\n");
        close(fd);
        return false;
    }
    if (currentMode != kEcmMode)
    {
        // 只有当前模式不是 ECM 时才切换并重启 Modem；重启后重新打开串口。
        fprintf(stderr, "[4g] USB mode=%d, switching to ECM mode: %s", currentMode, usbmodeCommand);
        if (!readAtResponse(fd, usbmodeCommand, response, 3000))
        {
            close(fd);
            return false;
        }
        (void)readAtResponse(fd, "AT+CFUN=1,1\r\n", response, 1000);
        close(fd);
        sleep(8);
        fd = openAtPort();
        if (fd < 0)
            return false;
    }
    else
    {
        fprintf(stderr, "[4g] USB mode=%d is already ECM; skip mode switch\n", currentMode);
    }

    const std::string saved_apn = savedApn();
    const std::string current_apn = queryApn(fd);
    if (!current_apn.empty())
        publishApn(current_apn);
    const char *configured_apn = getenv("CELLULAR_APN");
    const char *apn = !saved_apn.empty() ? saved_apn.c_str() :
                      configured_apn && validApn(configured_apn) ? configured_apn : kDefaultApn;
    if (!saved_apn.empty() && saved_apn != current_apn &&
        readAtResponse(fd, "AT+GTRNDIS?\r\n", response, 2000) &&
        dataPlaneActive(response) && !readAtResponse(fd, "AT+GTRNDIS=0,1\r\n", response, 5000))
    {
        close(fd);
        return false;
    }
    char cgdcont[256];
    const int written = snprintf(cgdcont, sizeof(cgdcont), "AT+CGDCONT=1,\"IP\",\"%s\"\r\n", apn);
    if (written <= 0 || (size_t)written >= sizeof(cgdcont) ||
        !readAtResponse(fd, cgdcont, response, 3000))
    {
        fprintf(stderr, "[4g] failed to set IPv4 PDP/APN=%s\n", apn);
        close(fd);
        return false;
    }
    publishApn(apn);

    // 注册查询失败不立即退出，部分 Modem 仍可继续完成 ECM 激活，因此此处允许进入激活重试。
    (void)waitRegistration(fd);
    std::string statusResponse;
    bool active = false;
    for (unsigned int attempt = 1; attempt <= 3 && running(); ++attempt)
    {
        // AT+GTRNDIS=1,1 请求打开数据面，再用查询命令确认实际状态，而不是只依赖命令返回值。
        response.clear();
        const bool commandOk = readAtResponse(fd, "AT+GTRNDIS=1,1\r\n", response, 5000);
        if (!commandOk && response.find("ERROR") != std::string::npos)
            fprintf(stderr, "[4g] ECM activation attempt %u returned ERROR; checking state\n", attempt);
        statusResponse.clear();
        (void)readAtResponse(fd, "AT+GTRNDIS?\r\n", statusResponse, 5000);
        active = dataPlaneActive(statusResponse);
        if (active)
            break;
        if (attempt < 3)
            sleep(2);
    }
    if (!active)
    {
        fprintf(stderr, "[4g] ECM data-plane activation failed\n");
        close(fd);
        return false;
    }
    parseIpv4Response(statusResponse, &modem_ipv4_, &modem_dns1_, &modem_dns2_);
    fprintf(stderr, "[4g] ECM active, modem IPv4=%s DNS=%s,%s\n",
            modem_ipv4_.empty() ? "none" : modem_ipv4_.c_str(),
            modem_dns1_.empty() ? "none" : modem_dns1_.c_str(),
            modem_dns2_.empty() ? "none" : modem_dns2_.c_str());
    close(fd);
    return true;
}

/*
 * @brief 等待 ECM 激活后 Linux 创建对应网卡。
 * @return 条件表达式 !interface_name_.empty() 的布尔结果。
 */
bool CellularManager::waitForInterface()
{
    // ECM 激活后等待 Linux 创建对应网卡；接口出现前每秒重新枚举一次。
    for (unsigned int elapsed = 0; elapsed < kInterfaceWaitSec && running() && interface_name_.empty(); ++elapsed)
    {
        interface_name_ = findInterface();
        if (interface_name_.empty())
            sleep(1);
    }
    return !interface_name_.empty();
}

/*
 * @brief 记录网卡 operstate 和 carrier 状态，辅助诊断链路问题。
 */
void CellularManager::logLinkState() const
{
    // 从 sysfs 读取 operstate 和 carrier，记录网卡逻辑状态与物理链路状态。
    char path[IFNAMSIZ + sizeof("/sys/class/net//operstate")];
    char operstate[32] = "unknown";
    int written = snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", interface_name_.c_str());
    if (written > 0 && (size_t)written < sizeof(path))
    {
        FILE *file = fopen(path, "r");
        if (file)
        {
            if (fgets(operstate, sizeof(operstate), file))
                operstate[strcspn(operstate, "\r\n")] = '\0';
            fclose(file);
        }
    }

    int carrier = -1;
    written = snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", interface_name_.c_str());
    if (written > 0 && (size_t)written < sizeof(path))
    {
        FILE *file = fopen(path, "r");
        if (file)
        {
            (void)fscanf(file, "%d", &carrier);
            fclose(file);
        }
    }
    fprintf(stderr, "[4g] %s link: operstate=%s carrier=%d\n",
            interface_name_.c_str(), operstate, carrier);
}

/**
 * @brief 通过 ip link 或 ifconfig 将 ECM 网卡置为 UP，兼容不同版本的用户态工具。
 * @param name 对象名称或网络接口名；调用方保证字符串有效。
 */
void bringInterfaceUp(const std::string &name)
{
    // 通过 ip link 或 ifconfig 将 ECM 网卡置为 UP，兼容不同版本的用户态工具。
    char command[256];
    const int written = snprintf(command, sizeof(command),
                                 "ip link set %s up >/dev/null 2>&1 || ifconfig %s up >/dev/null 2>&1",
                                 name.c_str(), name.c_str());
    if (written <= 0 || (size_t)written >= sizeof(command))
        return;
    const int status = system(command);
    if (status != 0)
        fprintf(stderr, "[4g] failed to bring %s up\n", name.c_str());
    else
        fprintf(stderr, "[4g] %s is up\n", name.c_str());
}

/*
 * @brief 停止旧 udhcpc 进程并重新启动 DHCP 客户端。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool CellularManager::restartDhcp()
{
    // 清理旧 udhcpc 进程后重新启动 DHCP，尝试为 ECM 网卡获取 IPv4 地址。
    char stopCommand[256];
    char startCommand[128];
    snprintf(stopCommand, sizeof(stopCommand),
             "for pid in $(ps | grep '[u]dhcpc -i %s' | awk '{print $1}'); do kill $pid 2>/dev/null; done",
             interface_name_.c_str());
    snprintf(startCommand, sizeof(startCommand), "udhcpc -i %s -b", interface_name_.c_str());
    fprintf(stderr, "[4g] stop stale DHCP client on %s\n", interface_name_.c_str());
    const int stopStatus = system(stopCommand);
    if (stopStatus == -1 || !WIFEXITED(stopStatus) || WEXITSTATUS(stopStatus) != 0)
        fprintf(stderr, "[4g] stale DHCP cleanup returned status=%d\n", stopStatus);
    usleep(kDhcpStopSettleMs * 1000U);
    fprintf(stderr, "[4g] start DHCP on %s\n", interface_name_.c_str());
    const int startStatus = system(startCommand);
    if (startStatus == -1 || !WIFEXITED(startStatus) || WEXITSTATUS(startStatus) != 0)
    {
        fprintf(stderr, "[4g] failed to start DHCP on %s, status=%d\n",
                interface_name_.c_str(), startStatus);
        return false;
    }
    fprintf(stderr, "[4g] DHCP start command completed\n");
    return true;
}

/*
 * @brief DHCP 失败时使用 Modem 返回的 IPv4 地址配置网卡和默认路由。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool CellularManager::configureIpv4Fallback()
{
    // DHCP 失败时使用 Modem AT 响应中的 IPv4 配置网卡，并添加较高 metric 的默认路由。
    if (modem_ipv4_.empty())
        return false;
    char command[512];
    int written = snprintf(command, sizeof(command),
                           "ip addr replace %s/32 dev %s >/dev/null 2>&1 || ifconfig %s %s netmask 255.255.255.255 >/dev/null 2>&1",
                           modem_ipv4_.c_str(), interface_name_.c_str(),
                           interface_name_.c_str(), modem_ipv4_.c_str());
    if (written <= 0 || (size_t)written >= sizeof(command) || system(command) != 0)
        return false;
    written = snprintf(command, sizeof(command),
                       "ip route replace default dev %s metric 700 >/dev/null 2>&1",
                       interface_name_.c_str());
    if (written > 0 && (size_t)written < sizeof(command))
        (void)system(command);
    fprintf(stderr, "[4g] configured modem-reported IPv4 %s on %s\n",
            modem_ipv4_.c_str(), interface_name_.c_str());
    return network_interface_has_ipv4(interface_name_.c_str());
}

/*
 * @brief 执行蜂窝网络启动流程；成功时 interfaceName() 应能取得可用网卡。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool CellularManager::start()
{
    // 蜂窝网络启动总流程：复用已有 IPv4，或完成串口等待、Modem 配置、网卡启动、DHCP 与地址兜底。
    interface_name_ = findInterface();
    modem_ipv4_.clear();
    modem_dns1_.clear();
    modem_dns2_.clear();
    unlink("/tmp/4g_apn");
    const bool saved_apn = !savedApn().empty();
    const bool hasIpv4 = !interface_name_.empty() && network_interface_has_ipv4(interface_name_.c_str());
    fprintf(stderr, "[4g] startup: %s exists=%s ipv4=%s\n",
            interface_name_.empty() ? kDefaultInterface : interface_name_.c_str(),
            interface_name_.empty() ? "no" : "yes", hasIpv4 ? "yes" : "no");
    if (hasIpv4 && !saved_apn)
    {
        const int fd = openAtPort();
        if (fd >= 0)
        {
            const std::string iccid = queryIccid(fd);
            if (!iccid.empty())
            {
                publishIccid(iccid);
                fprintf(stderr, "[4g] SIM ICCID: %s\n", iccid.c_str());
            }
            const std::string apn = queryApn(fd);
            if (!apn.empty())
                publishApn(apn);
            close(fd);
        }
        fprintf(stderr, "[4g] %s already has IPv4; ECM startup skipped\n", interface_name_.c_str());
        return true;
    }

    // 等待 Modem 创建 AT 设备节点；设备节点出现后再额外等待一段时间让串口驱动稳定。
    bool serialReady = false;
    for (unsigned int elapsed = 0; elapsed < kTtyWaitSec && running(); ++elapsed)
    {
        if (access(kAtDevice, F_OK) == 0)
        {
            serialReady = true;
            fprintf(stderr, "[4g] %s created after %u seconds\n", kAtDevice, elapsed);
            break;
        }
        sleep(1);
    }
    if (!serialReady && access(kAtDevice, F_OK) == 0)
        serialReady = true;
    if (!serialReady)
    {
        fprintf(stderr, "[4g] %s did not appear within %u seconds\n", kAtDevice, kTtyWaitSec);
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kAtSettleMs));
    if (!configureModem())
        return false;
    // ECM 模式切换后等待 USB 网络枚举，再查找并启用新网卡。
    std::this_thread::sleep_for(std::chrono::milliseconds(kEcmSettleMs));
    if (interface_name_.empty())
        (void)waitForInterface();
    if (interface_name_.empty())
    {
        fprintf(stderr, "[4g] ECM network interface did not appear\n");
        return false;
    }
    bringInterfaceUp(interface_name_);
    logLinkState();
    if (!saved_apn && network_interface_has_ipv4(interface_name_.c_str()))
    {
        fprintf(stderr, "[4g] %s IPv4 is ready\n", interface_name_.c_str());
        return true;
    }
    if (restartDhcp())
    {
        // DHCP 采用轮询确认地址，避免只根据 udhcpc 启动命令返回值误判网络已就绪。
        for (unsigned int elapsed = 0; elapsed < kIpv4WaitSec && running(); ++elapsed)
        {
            if (network_interface_has_ipv4(interface_name_.c_str()))
            {
                fprintf(stderr, "[4g] %s IPv4 acquired by DHCP after %u seconds\n",
                        interface_name_.c_str(), elapsed);
                return true;
            }
            sleep(1);
        }
    }
    if (configureIpv4Fallback())
    {
        fprintf(stderr, "[4g] %s IPv4 acquired from modem AT response\n", interface_name_.c_str());
        return true;
    }
    logLinkState();
    fprintf(stderr, "[4g] %s has no IPv4 after DHCP/AT fallback; keep application running\n",
            interface_name_.c_str());
    return false;
}

int CellularManager::queryDialState(int fd)
{
    std::string response;
    (void)readAtResponse(fd, "AT+GTRNDIS?\r\n", response, 2000);
    const auto pos = response.find("+GTRNDIS:");
    int state = -1;
    if (pos != std::string::npos && sscanf(response.c_str() + pos, "+GTRNDIS: %d", &state) == 1 &&
        (state == 0 || state == 1))
        return state;
    return -1;
}
