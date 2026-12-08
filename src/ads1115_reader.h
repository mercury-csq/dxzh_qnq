/**
 * @file ads1115_reader.h
 * @brief ADS1115 单次采样、I2C 寄存器访问与电池输入电压换算。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ADS1115_READER_H
#define ADS1115_READER_H

#include <cstdint>
#include <string>

/** @brief 拥有 Linux I2C 描述符的 ADS1115 采样器。 */
class Ads1115Reader
{
public:
    // 保存 Linux I2C 设备节点路径和 ADS1115 从设备地址，设备会在 openDevice() 中实际打开。
    /**
     * @brief 保存 Linux I2C 设备节点路径和 ADS1115 从设备地址，设备会在 openDevice() 中实际打开。
     * @param device Linux 设备节点路径。
     * @param address ADS1115 的 7 位 I2C 从地址。
     */
    Ads1115Reader(const std::string &device, uint8_t address);
    // 析构时自动关闭 I2C 文件描述符。
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~Ads1115Reader();

    // 打开 I2C 设备并选择 ADS1115 从地址；重复调用会复用已经打开的设备。
    /**
     * @brief 打开 I2C 设备并选择 ADS1115 从地址；重复调用会复用已经打开的设备。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool openDevice();
    // 关闭当前 I2C 设备，重复调用也是安全的。
    /**
     * @brief 关闭当前 I2C 设备，重复调用也是安全的。
     */
    void closeDevice();
    // 返回 I2C 设备文件描述符是否有效。
    /**
     * @brief 返回 I2C 设备文件描述符是否有效。
     * @return 条件表达式 fd_ >= 0 的布尔结果。
     */
    bool isOpen() const;

    // 读取 AIN0 相对于 GND 的电压，并按 200k/20k 分压比例换算为分压前输入电压。
    // 调用前需要先成功执行 openDevice()，voltage 不能为 nullptr。
    /**
     * @brief 读取 AIN0 相对于 GND 的电压，并按 200k/20k 分压比例换算为分压前输入电压。
     * @param voltage 输出分压前输入电压（V），不能为 nullptr。
     * @return 采样和换算成功时返回 true；参数无效、I2C 错误或转换超时返回 false，errno 保留错误类别。
     */
    bool readInputVoltage(double *voltage);

private:
    // 按 ADS1115 的高字节在前格式写入指定寄存器。
    /**
     * @brief 按 ADS1115 的高字节在前格式写入指定寄存器。
     * @param reg 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
     * @param value 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
     * @return 条件表达式 ioctl(fd_, I2C_RDWR, &transfer) == 1 的布尔结果。
     */
    bool writeRegister(uint8_t reg, uint16_t value);
    // 读取指定寄存器的两个字节并转换为主机端 uint16_t。
    /**
     * @brief 读取指定寄存器的两个字节并转换为主机端 uint16_t。
     * @param reg 设备地址、寄存器、状态值或输出结果；单位和位布局由所属设备接口定义。
     * @param value 输出按主机序表示的 16 位寄存器值，不能为 nullptr。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool readRegister(uint8_t reg, uint16_t *value);

    /// Linux I2C 设备节点路径，例如 /dev/i2c-2。
    std::string device_;
    /// ADS1115 在 I2C 总线上的 7 位从设备地址。
    uint8_t address_;
    /// 已打开的 I2C 设备文件描述符，-1 表示当前未打开。
    int fd_;
};

#endif
