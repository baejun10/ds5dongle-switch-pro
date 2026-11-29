# r18 主机无响应测试固件

针对用户反馈：最新版接入 Switch / Switch 2 后疑似识别，但按键无响应。
本版尚未在用户的主机和接收器上验证，不能把软件测试通过等同于故障已解决。

## 修正

- 对照 PicoSwitch2 的真实主机抓包规范，将 Pro2 功能配置回复的蓝牙状态字 `10 78` 改为 USB 要求的 `00 F8`；补充 `18/01` 参数查询与 `18/03` 回显。
- 对照 GP2040-CE，补充 Pro 配对请求 `01` 的 `81 / 03` ACK，以及报告模式设置的模式回显。

- Pro 的 SPI 读取原先最多允许 29 字节，现在允许回复容量内的 44 字节；更大的合法读取不再被错误 NACK。
- Pro2 的初始化 USB / 启用 HID 请求改为启动输入，不再把初始化数据中的零当成停止输入。
- Pro2 Bulk 回复作为完整传输交给 USB 驱动。原先强行按 64 字节拆分，High-Speed 的 512 字节端点会把第一片视为短包，提前结束读取；Full-Speed 由驱动按 64 字节自动分包。

协议对照（均为项目原始资料）：
[PicoSwitch2 实体主机验证记录](https://github.com/notsosaelin/PicoSwitch2/blob/v1.3.0/STATUS.md)、
[PicoSwitch2 USB 抓包规范](https://github.com/notsosaelin/PicoSwitch2/blob/v1.3.0/docs/switch2/usb-spec.md)、
[GP2040-CE SwitchProDriver](https://github.com/OpenStickCommunity/GP2040-CE/blob/main/src/drivers/switchpro/SwitchProDriver.cpp)、
[PicoSwitch2 v1.3.0](https://github.com/notsosaelin/PicoSwitch2/blob/v1.3.0/src/switch_pro2/switch_pro2.c)。
其中 High-Speed 修正不解释默认 Full-Speed 下的全部故障。

## 不需要串口的现场记录

固件在收到 Pro / Pro2 协议命令后，于本次启动约第 8 秒和第 30 秒各尝试保存一次现场。
每次上电最多两次闪存写入，保存模式、USB 配置状态、蓝牙连接状态、输入报告模式、输入提交/回复/传感器计数、最近八条命令摘要和最近按键数据。命令摘要按新到旧排列，三字节分别为报告 ID、第二字节、第四字节；`EE / 请求类型 / 请求编号` 表示 Pro2 EP0 厂商请求。
不保存地址、配对密钥或完整通信内容。这是有限诊断快照，不是完整 USB 抓包。

1. 更新本版固件和本地配置工具，先在电脑选好模式并保存。NS1 用纯 Pro（3），NS2 可分别测试纯 Pro（3）和 Pro2（6）。
2. 接入主机，连接 DualSense，持续按键、移动摇杆，等待至少 35 秒。
3. 拔下接收器，回插电脑。保持刚才的任系模式，打开本版工具并连接。
4. 在「连接诊断」点「导出诊断」。JSON 的 `previousHostSession` 即上一次保存的现场；当前电脑数据仍在 `diagnostic`。

读到配置工具的 Feature 请求后，本次启动停止自动保存，避免回电脑查看时覆盖主机现场。
未收到协议命令、主机始终不配置设备、测试不足 8 秒或闪存保存失败时，可能没有新记录，或仍显示旧记录。
快照不含实时时钟，不能仅凭它判断是哪次测试；建议每测一种模式就导出一次，按主机名保存文件。
协议计数也可能来自电脑 SDL 等驱动，不能单凭它证明主机身份。
当前版本只在模式 3 / 4 / 6 提供此报告；请先导出再切换模式。

Release 附带固件、离线配置工具和校验值，manifest 标明对应源码提交；不会自动刷写接收器。
