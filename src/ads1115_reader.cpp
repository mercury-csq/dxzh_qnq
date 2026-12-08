/**
 * @file ads1115_reader.cpp
 * @brief ADS1115 单次采样、I2C 寄存器访问与电池输入电压换算。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "ads1115_reader.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace
{
    const uint8_t ADS1115_REG_CONVERSION = 0x00;    ///< 转换寄存器地址
    const uint8_t ADS1115_REG_CONFIG = 0x01;        ///< 配置寄存器地址

    /// Single-shot, AIN0-GND, +/-2.048 V, 128 SPS, comparator disabled.
    const uint16_t ADS1115_CONFIG_AIN0_SINGLE = 0xC583;         ///< 配置寄存器的值，用于读取AIN0相对于GND的电压
    const uint16_t ADS1115_CONFIG_READY = 0x8000;               ///< 配置寄存器的位掩码，用于检查转换是否完成
    const int ADS1115_CONVERSION_TIMEOUT_MS = 30;               ///< 转换超时时间，单位为毫秒
    const double ADS1115_FULL_SCALE_VOLTS = 2.048;              ///< ADC的满量程电压，单位为伏特
    const double ADS1115_COUNTS_PER_FULL_SCALE = 32768.0;       ///< ADC的满量程计数值，用于将原始ADC值转换为电压
    const double INPUT_DIVIDER_RATIO = 11.0;                    ///< 输入电压分压器的比例，用于将ADC电压转换为实际输入电压
}

/*
 * @brief 保存 Linux I2C 设备节点路径和 ADS1115 从设备地址，设备会在 openDevice() 中实际打开。
 */
Ads1115Reader::Ads1115Reader(const std::string &device, uint8_t address)
    : device_(device), address_(address), fd_(-1)
{
    // 仅保存 I2C 设备路径和从设备地址，真正打开设备延迟到 openDevice()。
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
Ads1115Reader::~Ads1115Reader()
{
    // 对象销毁时关闭 I2C 文件描述符，避免设备节点句柄泄漏。
    closeDevice();
}

/*
 * @brief 打开 I2C 设备并选择 ADS1115 从地址；重复调用会复用已经打开的设备。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool Ads1115Reader::openDevice()
{
    // 打开 Linux I2C 设备并通过 ioctl 选择 ADS1115 从设备地址。
    // 已经打开时直接复用当前 fd，避免重复初始化总线。
    if (fd_ >= 0)
        return true;

    // 打开I2C设备文件
    fd_ = open(device_.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0)
        return false;

    // I2C_SLAVE 将后续普通 I2C 操作指向指定地址；失败时立即关闭 fd 并恢复 errno。
    if (ioctl(fd_, I2C_SLAVE, address_) < 0)
    {
        const int saved_errno = errno;
        closeDevice();
        errno = saved_errno;
        return false;
    }
    return true;
}

/*
 * @brief 关闭当前 I2C 设备，重复调用也是安全的。
 */
void Ads1115Reader::closeDevice()
{
    // 关闭当前 I2C 设备；重复调用是安全的。
    if (fd_ >= 0)
    {
        close(fd_);
        fd_ = -1;
    }
}

/*
 * @brief 返回 I2C 设备文件描述符是否有效。
 * @return 条件表达式 fd_ >= 0 的布尔结果。
 */
bool Ads1115Reader::isOpen() const
{
    // 根据文件描述符状态判断 I2C 设备是否已经打开。
    return fd_ >= 0;
}

/*
 * @brief 按 ADS1115 的高字节在前格式写入指定寄存器。
 * @return 条件表达式 ioctl(fd_, I2C_RDWR, &transfer) == 1 的布尔结果。
 */
bool Ads1115Reader::writeRegister(uint8_t reg, uint16_t value)
{
    // 按 ADS1115 的大端寄存器格式写入“寄存器地址 + 高字节 + 低字节”。
    // I2C_RDWR 返回完成的消息数量，必须为 1 才视为写入成功。
    uint8_t data[3] = {
        reg,
        static_cast<uint8_t>(value >> 8),
        static_cast<uint8_t>(value)};
    struct i2c_msg message;
    message.addr = address_;
    message.flags = 0;
    message.len = sizeof(data);
    message.buf = data;

    struct i2c_rdwr_ioctl_data transfer;
    transfer.msgs = &message;
    transfer.nmsgs = 1;
    return ioctl(fd_, I2C_RDWR, &transfer) == 1;
}

/*
 * @brief 读取指定寄存器的两个字节并转换为主机端 uint16_t。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool Ads1115Reader::readRegister(uint8_t reg, uint16_t *value)
{
    // 使用一次组合 I2C 事务先写寄存器地址，再读取两个字节，避免中间被其他事务打断。
    if (!value)
    {
        errno = EINVAL;
        return false;
    }

    uint8_t data[2] = {0, 0};
    struct i2c_msg messages[2];
    messages[0].addr = address_;
    messages[0].flags = 0;
    messages[0].len = 1;
    messages[0].buf = &reg;
    messages[1].addr = address_;
    messages[1].flags = I2C_M_RD;
    messages[1].len = sizeof(data);
    messages[1].buf = data;

    struct i2c_rdwr_ioctl_data transfer;
    transfer.msgs = messages;
    transfer.nmsgs = 2;
    if (ioctl(fd_, I2C_RDWR, &transfer) != 2)
        return false;

    // ADS1115 寄存器按高字节在前返回，转换为主机端 uint16_t 后交给调用方。
    *value = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    return true;
}

/*
 * @brief 读取 AIN0 相对于 GND 的电压，并按 200k/20k 分压比例换算为分压前输入电压。
 * @return 采样和换算成功时返回 true；参数无效、I2C 错误或转换超时返回 false，errno 保留错误类别。
 */
bool Ads1115Reader::readInputVoltage(double *voltage)
{
    // 对 AIN0 发起一次单次采样，等待转换完成后读取原始 ADC 值并换算为分压前输入电压。
    if (!voltage || fd_ < 0)
    {
        errno = EINVAL;
        return false;
    }

    if (!writeRegister(ADS1115_REG_CONFIG, ADS1115_CONFIG_AIN0_SINGLE))
        return false;

    // 配置寄存器最高位为 ready 标志；每 1 ms 轮询一次，超过硬件转换保护时间则超时返回。
    uint16_t config = 0;
    bool conversion_ready = false;
    for (int elapsed_ms = 0; elapsed_ms < ADS1115_CONVERSION_TIMEOUT_MS; ++elapsed_ms)
    {
        usleep(1000);
        if (!readRegister(ADS1115_REG_CONFIG, &config))
            return false;
        if ((config & ADS1115_CONFIG_READY) != 0)
        {
            conversion_ready = true;
            break;
        }
    }
    if (!conversion_ready)
    {
        errno = ETIMEDOUT;
        return false;
    }

    uint16_t conversion = 0;
    if (!readRegister(ADS1115_REG_CONVERSION, &conversion))
        return false;

    // 转换寄存器是有符号 16 位结果；当前输入范围只保留正电压，再乘以分压器比例还原实际输入。
    const int16_t raw = static_cast<int16_t>(conversion);
    const double adc_voltage = raw > 0
                                   ? raw * ADS1115_FULL_SCALE_VOLTS / ADS1115_COUNTS_PER_FULL_SCALE
                                   : 0.0;
    *voltage = adc_voltage * INPUT_DIVIDER_RATIO;
    return true;
}
